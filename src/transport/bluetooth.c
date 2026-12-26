/*
 * Bluetooth transport (see bluetooth.h).
 */

#include "../../include/transport/bluetooth.h"
#include "../../include/controller.h"
#include "../../include/pad_convert.h"
#include "../../include/vpad.h"

#include "../bluetooth/hci_usb.h"
#include "../bluetooth/host.h"
#include "../bluetooth/log.h"
#include "../bluetooth/util.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STATE_DIR      "/data/anycontroller"
#define LOG_PATH       STATE_DIR "/bluetooth.log"
#define DB_PATH        STATE_DIR "/pads.db"
#define OFF_FLAG       STATE_DIR "/no_bluetooth"

#define OPEN_TRIES     5
#define OPEN_RETRY_MS  3000
#define OPEN_LATER_MS  300000   /* after OPEN_TRIES failures */

/* Looking for pads in pairing mode. A search takes air time from every pad
 * that is connected, and makes this process read events the system may need,
 * so it runs in short bursts: longer ones for a while after starting or losing
 * a pad, when someone is likely to be pairing. */
#define SEARCH_KEEN_MS       180000
#define SEARCH_KEEN_BURST    5200
#define SEARCH_BURST         2600
#define SEARCH_EVERY_MS      13000
/* With pads connected, only once they have all been put down, and not for
 * ever: a game in progress is never disturbed. */
#define UNTOUCHED_MS         10000
#define UNTOUCHED_MAX_MS     300000

/* A virtual DualSense that refuses input for this long is gone: disconnected
 * from the PS5's own menu. */
#define VPAD_GONE_MS   1000

typedef enum {
    BT_OFF,         /* disabled, or the console is not awake */
    BT_OPENING,     /* next try due at next_try_ms */
    BT_OPEN,
} BtState;

static BtHooks   hooks;
static BtState   state;
static host_t   *host;
static bool      disabled;
static int       tries;
static bool      failure_notified;
static long      next_try_ms;
static long      next_search_ms;
static long      keen_until_ms;

static struct {
    Vpad *vpad;
    long  refused_since;    /* 0: input is accepted */
    long  touched_ms;       /* last time a control was away from rest */
} pads[HOST_MAX_PADS];

/* ---- pads ---------------------------------------------------------------- */

static bool off_center(uint8_t v)
{
    return v < 128 - 40 || v > 128 + 40;
}

static bool in_use(const pad_state *st)
{
    return st->buttons || st->l2 > 30 || st->r2 > 30 ||
           off_center(st->lx) || off_center(st->ly) ||
           off_center(st->rx) || off_center(st->ry);
}

static void on_connect(void *ud, int slot, const pad_info *info)
{
    (void)ud;
    pads[slot].refused_since = 0;
    pads[slot].touched_ms = now_ms();
    pads[slot].vpad = vpad_create(VPAD_DEFAULT_USER);
    if (!pads[slot].vpad) {
        log_line("slot %d: no virtual DualSense available", slot);
        hooks.notify("%s connected, but no DualSense slot is free", info->profile);
        return;
    }
    log_line("slot %d: %s (%04x:%04x) -> vpad handle=%d", slot, info->profile,
             info->vid, info->pid, (int)pads[slot].vpad->handle);
    hooks.notify("%s connected as DualSense (Bluetooth)", info->profile);
}

static void on_state(void *ud, int slot, const pad_state *st)
{
    NormalizedInput input;

    (void)ud;
    if (in_use(st))
        pads[slot].touched_ms = now_ms();
    if (!pads[slot].vpad)
        return;
    pad_to_normalized(st, &input);
    if (vpad_submit_input(pads[slot].vpad, &input) == 0) {
        pads[slot].refused_since = 0;
    } else if (!pads[slot].refused_since) {
        pads[slot].refused_since = now_ms();
        log_line("slot %d: the virtual DualSense refused input (errno %d)", slot, errno);
    }
}

static void on_disconnect(void *ud, int slot)
{
    (void)ud;
    keen_until_ms = now_ms() + SEARCH_KEEN_MS;
    if (!pads[slot].vpad)
        return;
    vpad_destroy(pads[slot].vpad);
    pads[slot].vpad = NULL;
    hooks.notify("Bluetooth controller disconnected");
}

static void on_idle(void *ud)
{
    (void)ud;
    if (hooks.idle)
        hooks.idle();
}

static void on_system_pad_freed(void *ud)
{
    (void)ud;
    hooks.notify("The DualSense was stuck and should be free now. Press its PS button again");
}

/* The PS5 took a virtual DualSense away: switch its controller off too, as a
 * real one would be. */
static void follow_removed_pads(long now)
{
    for (int i = 0; i < HOST_MAX_PADS; i++) {
        if (!pads[i].vpad || !pads[i].refused_since || now - pads[i].refused_since < VPAD_GONE_MS)
            continue;
        log_line("slot %d: disconnected by the console, switching the controller off", i);
        vpad_destroy(pads[i].vpad);
        pads[i].vpad = NULL;
        host_power_off(host, i);
    }
}

static void remove_pads(void)
{
    for (int i = 0; i < HOST_MAX_PADS; i++) {
        vpad_destroy(pads[i].vpad);
        pads[i].vpad = NULL;
    }
}

/* ---- looking for pads ---------------------------------------------------- */

static void search(long now)
{
    bool connected = false;
    long touched = 0;

    if (now < next_search_ms || !vpad_available())
        return;

    for (int i = 0; i < HOST_MAX_PADS; i++) {
        if (!host_connected(host, i))
            continue;
        connected = true;
        if (pads[i].touched_ms > touched)
            touched = pads[i].touched_ms;
    }
    if (connected && (now - touched < UNTOUCHED_MS || now - touched > UNTOUCHED_MAX_MS))
        return;

    if (host_search(host, !connected && now < keen_until_ms ? SEARCH_KEEN_BURST : SEARCH_BURST))
        next_search_ms = now + SEARCH_EVERY_MS;
    else
        next_search_ms = now + 500;     /* busy with a pad, or standing aside */
}

/* ---- the chip ------------------------------------------------------------ */

static void close_chip(void)
{
    /* Virtual pads first: they outlive the process if it is cut off while
     * waiting for the chip. Again after, for one that connected meanwhile. */
    remove_pads();
    host_close(host);
    remove_pads();
    host = NULL;
    state = BT_OFF;
}

static void begin_open(long delay_ms)
{
    tries = 0;
    next_try_ms = now_ms() + delay_ms;
    state = BT_OPENING;
}

static void try_open(void)
{
    host_events ev = { on_connect, on_state, on_disconnect, NULL, on_idle, on_system_pad_freed };
    hci_t hci;

    tries++;
    if (hci_usb_open(&hci)) {
        host = host_open(hci, DB_PATH, &ev);
        if (host) {
            state = BT_OPEN;
            next_search_ms = 0;
            keen_until_ms = now_ms() + SEARCH_KEEN_MS;
            log_line("Bluetooth open after %d tries", tries);
            if (hci.ops->missing_reads && hci.ops->missing_reads(hci.ctx) > 0)
                hooks.notify("Another payload is using Bluetooth. Stop it if pairing fails");
            return;
        }
        hci.ops->close(hci.ctx);
    }
    if (tries < OPEN_TRIES) {
        next_try_ms = now_ms() + OPEN_RETRY_MS;
        return;
    }
    log_line("Bluetooth does not answer after %d tries, trying again later", tries);
    if (!failure_notified) {
        failure_notified = true;
        hooks.notify("Bluetooth does not answer. USB controllers still work");
    }
    begin_open(OPEN_LATER_MS);
}

/* ---- public -------------------------------------------------------------- */

void bt_init(const BtHooks *h)
{
    hooks = *h;
    mkdir(STATE_DIR, 0755);
    log_open(LOG_PATH);
    log_line("=== AnyController %d.%d.%d ===", ANYCONTROLLER_VERSION_MAJOR,
             ANYCONTROLLER_VERSION_MINOR, ANYCONTROLLER_VERSION_PATCH);
    /* Pairings last for one run, as in AnyPad PS5: keys left over from an
     * earlier run are what its author found pads failing to reconnect on. */
    unlink(DB_PATH);
    disabled = access(OFF_FLAG, F_OK) == 0;
    if (disabled)
        log_line("%s exists: Bluetooth is not used", OFF_FLAG);
    else
        begin_open(0);
}

void bt_sleep(void)
{
    if (disabled)
        return;
    log_line("rest mode: closing Bluetooth");
    close_chip();
}

void bt_wake(void)
{
    if (disabled)
        return;
    log_line("the console is awake again");
    begin_open(0);
}

bool bt_poll(int wait_ms)
{
    if (state == BT_OPENING && now_ms() >= next_try_ms)
        try_open();
    if (state != BT_OPEN)
        return false;

    search(now_ms());
    host_poll(host, wait_ms);
    follow_removed_pads(now_ms());

    if (host_transport_lost(host)) {
        log_line("the Bluetooth chip stopped answering, opening it again");
        close_chip();
        begin_open(OPEN_RETRY_MS);
    }
    return true;
}

void bt_shutdown(void)
{
    close_chip();
    unlink(DB_PATH);
    log_line("stopped");
    log_close();
}
