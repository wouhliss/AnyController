/*
 * Bluetooth transport (see bluetooth.h).
 */

#include "../../include/transport/bluetooth.h"
#include "../../include/controller.h"
#include "../../include/vpad.h"

#include "../bluetooth/hci_usb.h"
#include "../bluetooth/host.h"
#include "../bluetooth/log.h"
#include "../bluetooth/ps5_power.h"
#include "../bluetooth/suspend.h"
#include "../bluetooth/util.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef BT_STATE_DIR
#define BT_STATE_DIR   "/data/anycontroller"
#endif
#define LOG_PATH       BT_STATE_DIR "/bluetooth.log"
#define DB_PATH        BT_STATE_DIR "/pads.db"
#define PAIR_FLAG      BT_STATE_DIR "/pair"

#define PAIR_SECONDS   60
#define OPEN_TRIES     5
#define OPEN_RETRY_MS  3000
#define FLAG_CHECK_MS  1000
/* A pad found at the very end of the window still gets this long to finish
 * pairing before an unused chip is closed. */
#define LATE_PAD_MS    30000
/* A virtual DualSense that refuses input for this long is gone: disconnected
 * from the PS5's own menu. */
#define VPAD_GONE_MS   1000

typedef enum {
    BT_CLOSED,      /* chip not in use */
    BT_OPENING,     /* next try due at next_try_ms */
    BT_OPEN,
} BtState;

static BtHooks   hooks;
static BtState   state;
static host_t   *host;
static Vpad     *pads[HOST_MAX_PADS];
static long      refused_since[HOST_MAX_PADS];   /* 0: input is accepted */
static bool      want_pairing;      /* open a window once the chip is open */
static bool      reopening;         /* after rest mode: back off, don't pair */
static int       tries;
static long      next_try_ms;
static long      next_flag_ms;
static long      next_power_ms;
static long      pairing_seen_ms;   /* last time a pairing window was open */
static suspend_t rest;

/* ---- pads ---------------------------------------------------------------- */

static void to_normalized(const pad_state *st, NormalizedInput *out)
{
    uint32_t b = st->buttons;

    memset(out, 0, sizeof(*out));
    out->cross      = !!(b & PAD_CROSS);
    out->circle     = !!(b & PAD_CIRCLE);
    out->square     = !!(b & PAD_SQUARE);
    out->triangle   = !!(b & PAD_TRIANGLE);
    out->l1         = !!(b & PAD_L1);
    out->r1         = !!(b & PAD_R1);
    out->l3         = !!(b & PAD_L3);
    out->r3         = !!(b & PAD_R3);
    out->dpad_up    = !!(b & PAD_UP);
    out->dpad_down  = !!(b & PAD_DOWN);
    out->dpad_left  = !!(b & PAD_LEFT);
    out->dpad_right = !!(b & PAD_RIGHT);
    out->options    = !!(b & PAD_OPTIONS);
    out->create     = !!(b & PAD_CREATE);
    out->ps_button  = !!(b & PAD_PS);
    out->touchpad   = !!(b & PAD_TOUCHPAD);

    out->left_stick_x  = st->lx;
    out->left_stick_y  = st->ly;
    out->right_stick_x = st->rx;
    out->right_stick_y = st->ry;

    /* Pads with digital triggers may only set the button bit. */
    out->l2_analog = (b & PAD_L2) && !st->l2 ? 255 : st->l2;
    out->r2_analog = (b & PAD_R2) && !st->r2 ? 255 : st->r2;

    out->battery_level = st->battery_pct;
    out->charging      = st->charging;
}

static void on_connect(void *ud, int slot, const pad_info *info)
{
    (void)ud;
    refused_since[slot] = 0;
    pads[slot] = vpad_create(VPAD_DEFAULT_USER);
    if (!pads[slot]) {
        log_line("slot %d: no virtual DualSense available", slot);
        hooks.notify("%s connected over Bluetooth, but no DualSense slot is free", info->profile);
        return;
    }
    log_line("slot %d: %s (%04x:%04x) -> vpad handle=%d", slot, info->profile,
             info->vid, info->pid, (int)pads[slot]->handle);
    hooks.notify("%s connected over Bluetooth as DualSense", info->profile);
}

static void on_state(void *ud, int slot, const pad_state *st)
{
    NormalizedInput input;

    (void)ud;
    if (!pads[slot])
        return;
    to_normalized(st, &input);
    if (vpad_submit_input(pads[slot], &input) == 0) {
        refused_since[slot] = 0;
    } else if (!refused_since[slot]) {
        refused_since[slot] = now_ms();
        log_line("slot %d: the virtual DualSense refused input (errno %d)", slot, errno);
    }
}

/* The PS5 took a virtual DualSense away: switch its controller off too, as a
 * real one would be. */
static void follow_removed_pads(long now)
{
    for (int i = 0; i < HOST_MAX_PADS; i++) {
        if (!pads[i] || !refused_since[i] || now - refused_since[i] < VPAD_GONE_MS)
            continue;
        log_line("slot %d: disconnected by the console, switching the controller off", i);
        vpad_destroy(pads[i]);
        pads[i] = NULL;
        host_power_off(host, i);
    }
}

static void on_disconnect(void *ud, int slot)
{
    (void)ud;
    if (!pads[slot])
        return;
    vpad_destroy(pads[slot]);
    pads[slot] = NULL;
    hooks.notify("Bluetooth controller disconnected");
}

static void on_idle(void *ud)
{
    (void)ud;
    if (hooks.idle)
        hooks.idle();
}

/* ---- the chip ------------------------------------------------------------ */

static void remove_pads(void)
{
    for (int i = 0; i < HOST_MAX_PADS; i++) {
        vpad_destroy(pads[i]);
        pads[i] = NULL;
    }
}

static void close_chip(void)
{
    /* Virtual pads first: they outlive the process if it is cut off while
     * waiting for the chip. Again after, for one that connected meanwhile. */
    remove_pads();
    host_close(host);
    remove_pads();
    host = NULL;
    state = BT_CLOSED;
}

static void begin_open(bool pairing, bool after_rest)
{
    want_pairing = pairing;
    reopening = after_rest;
    tries = 0;
    next_try_ms = 0;
    state = BT_OPENING;
}

static void start_window(void)
{
    want_pairing = false;
    host_pair(host, PAIR_SECONDS);
    pairing_seen_ms = now_ms();
    hooks.notify("Bluetooth: put the controller in pairing mode now (%d s)", PAIR_SECONDS);
}

static void try_open(void)
{
    host_events ev = { on_connect, on_state, on_disconnect, NULL, on_idle };
    hci_t hci;

    tries++;
    if (hci_usb_open(&hci)) {
        host = host_open(hci, DB_PATH, &ev);
        if (host) {
            state = BT_OPEN;
            pairing_seen_ms = now_ms();
            log_line("Bluetooth open after %d tries", tries);
            if (hci.ops->missing_reads && hci.ops->missing_reads(hci.ctx) > 0)
                hooks.notify("Another payload is using Bluetooth. Stop it if pairing fails");
            if (want_pairing)
                start_window();
            return;
        }
        hci.ops->close(hci.ctx);
    }
    if (tries >= OPEN_TRIES) {
        log_line("Bluetooth does not answer, giving up after %d tries", tries);
        hooks.notify("Bluetooth does not answer. USB controllers still work");
        state = BT_CLOSED;
        return;
    }
    next_try_ms = now_ms() + (reopening ? suspend_backoff_ms(tries) : OPEN_RETRY_MS);
}

/* ---- public -------------------------------------------------------------- */

void bt_init(const BtHooks *h)
{
    hooks = *h;
    mkdir(BT_STATE_DIR, 0755);
    log_open(LOG_PATH);
    log_line("=== AnyController %d.%d.%d, Bluetooth ===", ANYCONTROLLER_VERSION_MAJOR,
             ANYCONTROLLER_VERSION_MINOR, ANYCONTROLLER_VERSION_PATCH);
    /* Pairings last for one run, as in AnyPad PS5: keys left over from an
     * earlier run are what its author found pads failing to reconnect on. */
    unlink(DB_PATH);
    unlink(PAIR_FLAG);
    suspend_init(&rest);
    begin_open(true, false);
}

void bt_pair(void)
{
    if (rest.state != SUS_ACTIVE)
        return;
    if (state == BT_OPEN)
        start_window();
    else if (state == BT_OPENING)
        want_pairing = true;
    else
        begin_open(true, false);
}

/* The chip must not be held across rest mode. */
static void check_power(long now)
{
    static bool had_pads;

    if (now < next_power_ms)
        return;
    next_power_ms = now + suspend_poll_ms(&rest);

    switch (suspend_step(&rest, power_state(), now)) {
    case SUS_DO_SUSPEND:
        had_pads = state == BT_OPEN && host_paired_count(host) > 0;
        log_line("rest mode: closing Bluetooth");
        close_chip();
        break;
    case SUS_DO_RESUME:
        log_line("awake again%s", had_pads ? ": opening Bluetooth for the paired pads" : "");
        if (had_pads)
            begin_open(false, true);
        break;
    default:
        break;
    }
}

bool bt_poll(int wait_ms)
{
    long now = now_ms();

    check_power(now);
    if (rest.state != SUS_ACTIVE)
        return false;

    if (now >= next_flag_ms) {
        next_flag_ms = now + FLAG_CHECK_MS;
        if (unlink(PAIR_FLAG) == 0)
            bt_pair();
    }

    if (state == BT_OPENING && now >= next_try_ms)
        try_open();
    if (state != BT_OPEN)
        return false;

    host_poll(host, wait_ms);
    now = now_ms();
    follow_removed_pads(now);

    if (host_transport_lost(host)) {
        bool pairing = host_pairing_left(host) > 0;
        log_line("the Bluetooth chip stopped answering, opening it again");
        close_chip();
        hooks.notify("Bluetooth was lost, trying again");
        begin_open(pairing, false);
        return true;
    }

    /* Nobody paired: let go of the chip rather than sharing it for nothing. */
    if (host_pairing_left(host) > 0 || host_pair_wait_left(host) > 0) {
        pairing_seen_ms = now;
    } else if (host_paired_count(host) == 0 && now - pairing_seen_ms > LATE_PAD_MS) {
        log_line("no pad paired: closing Bluetooth");
        close_chip();
        hooks.notify("No Bluetooth controller was paired. Send AnyController again to retry");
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
