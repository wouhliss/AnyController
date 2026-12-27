/*
 * Bluetooth transport (see bluetooth.h).
 */

#include "../../include/transport/bluetooth.h"
#include "../../include/console_log.h"
#include "../../include/controller.h"
#include "../../include/pad_convert.h"
#include "../../include/players.h"
#include "../../include/vpad.h"

#include "../bluetooth/hci_usb.h"
#include "../bluetooth/host.h"
#include "../bluetooth/log.h"
#include "../bluetooth/util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <net/if.h>
#include <net/bpf.h>
#include <unistd.h>

#define STATE_DIR      "/data/anycontroller"
#define PS5_LOG_PATH   STATE_DIR "/ps5.log"    /* test versions only */
#define LOG_PATH       STATE_DIR "/bluetooth.log"
#define DB_PATH        STATE_DIR "/pads.db"
#define OFF_FLAG       STATE_DIR "/no_bluetooth"
#define PLAYERS_BUSY   STATE_DIR "/players_busy"

#define OPEN_TRIES     5
#define OPEN_RETRY_MS  3000
#define OPEN_LATER_MS  300000   /* after OPEN_TRIES failures */

/* Looking for pads in pairing mode. A search takes air time from every pad
 * that is connected, and makes this process read events the system may need,
 * so it runs in short bursts: longer ones for a while after starting or losing
 * a pad, when someone is likely to be pairing. */
#define SEARCH_KEEN_MS       180000
#define SEARCH_KEEN_BURST    2600
#define SEARCH_BURST         1300    /* next to connected controllers, the PS5's too */
#define SEARCH_KEEN_EVERY_MS 13000
#define SEARCH_EVERY_MS      30000
/* With pads connected, it goes on for a minute after the last one, for the
 * others of a group, while nobody touches those. After that only once they have
 * all been put down for longer, and not for ever: a game in progress is never
 * disturbed. */
#define GROUP_MS             60000
#define GROUP_EVERY_MS       8000
#define GROUP_UNTOUCHED_MS   3000
#define UNTOUCHED_MS         10000
#define UNTOUCHED_MAX_MS     300000

/* Joy-Cons: SL and SR held this long split a pair, L + ZL and R + ZR held on
 * the two halves join it again. */
#define SPLIT_MS       1000
#define JOIN_MS        2000
/* A Joy-Con by itself waits for its other half. SL and SR held this long, as on
 * the Switch, and it is used alone. */
#define ALONE_MS       300
/* - and + held this long: the PS5 asks again who is playing. */
#define REPICK_MS      2000

/* Which player a controller is. The PS5 does not say who picked a virtual
 * DualSense, so it is worked out from what follows a button of that very
 * controller, and from nothing else: other controllers sign users in and bring
 * them to the front too.
 * - PS brings its user to the front;
 * - Cross in the user picker signs a user in, or brings one to the front;
 * - if neither happens, Cross picked the user who was in front already. */
#define PLAYERS_EVERY_MS  500
#define PS_MS             2500      /* from PS to its user in front */
#define SIGN_IN_MS        15000     /* from Cross to a new user signed in */
#define PICKED_MS         4000      /* from Cross to its user in front, if that is a change */

/* Better than all of that is the PS5's own log, where it says to whom it gives
 * a controller. Once it has, nothing is worked out any more. A controller that
 * had a user and is left without one for this long was switched off from the
 * PS5's menu, or its user signed out. */
#define ORPHAN_MS         1500
#define PS5_LOG_EVERY_MS  50

/* Circle in the user picker switches a DualSense off, so it does the same
 * here: the PS5 gets this long to see the button first. */
#define CANCEL_MS         200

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

typedef struct {
    bool      used;             /* a controller is connected in this slot */
    char      name[32];
    Vpad     *vpad;             /* NULL for the half of a pair that has none */
    long      refused_since;    /* 0: input is accepted */
    long      connected_ms;
    long      touched_ms;       /* last time a control was away from rest */
    pad_state state;

    /* Joy-Cons. A left and a right one are played as one controller, on the
     * virtual pad of the half that connected first. */
    int       side;             /* JOYCON_LEFT, JOYCON_RIGHT, 0: not one */
    int       partner;          /* slot of the other half, -1: used alone */
    bool      alone;            /* split on purpose: not joined by itself */
    bool      waiting;          /* for its other half: not a controller yet */
    bool      typed;            /* its first report has been looked at */
    long      gesture_since;
    int32_t   user;             /* PS5 user who plays with it, 0: not known yet */
    int       light;            /* player its lights show */
    long      repick_since;     /* - and + are held, -1: done */
    bool      sure;             /* user is known, not supposed */
    long      orphan_ms;        /* the PS5 took its user away, 0: no */
    bool      gone;             /* the PS5 disconnected it */
    long      ps_ms;            /* last pressed, 0: never */
    long      picked_ms, cross_ms;  /* Cross: first and last time since the picker, 0: not yet */
    long      cancel_ms;        /* Circle in the picker, 0: no */
    uint32_t  held;             /* buttons of the last input */
} Pad;

static Pad pads[HOST_MAX_PADS];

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

static void give_vpad(int slot)
{
    Pad *p = &pads[slot];

    p->refused_since = 0;
    p->user = 0;                /* a new one belongs to nobody: the PS5 asks */
    p->sure = false;
    p->ps_ms = p->picked_ms = p->cross_ms = p->cancel_ms = p->orphan_ms = 0;
    p->gone = false;
    p->vpad = vpad_create(VPAD_DEFAULT_USER);
    if (!p->vpad) {
        log_line("slot %d: the PS5 refused a virtual DualSense (errno %d)", slot, errno);
        hooks.notify("%s connected, but no DualSense slot is free", p->name);
        return;
    }
    log_line("slot %d: virtual DualSense %d created for %s", slot, (int)p->vpad->handle, p->name);
    hooks.notify("%s connected as DualSense (Bluetooth)", p->name);
}

/* Virtual pads that are gone: the PS5's log still speaks of them for a moment. */
static uint32_t old_vpads[8];

static bool was_ours(uint32_t device)
{
    for (size_t i = 0; i < sizeof(old_vpads) / sizeof(old_vpads[0]); i++)
        if (old_vpads[i] == device)
            return true;
    return false;
}

static void take_vpad(int slot)
{
    static unsigned next;

    if (pads[slot].vpad)
        old_vpads[next++ % (sizeof(old_vpads) / sizeof(old_vpads[0]))] = (uint32_t)pads[slot].vpad->handle;
    vpad_destroy(pads[slot].vpad);
    pads[slot].vpad = NULL;
}

static void join(int a, int b)
{
    int owner = pads[a].vpad ? a : b, other = owner == a ? b : a;

    take_vpad(other);
    pads[a].partner = b;
    pads[b].partner = a;
    pads[a].alone = pads[b].alone = false;
    pads[a].waiting = pads[b].waiting = false;
    pads[a].gesture_since = pads[b].gesture_since = 0;
    log_line("slots %d and %d: Joy-Cons joined", a, b);
    if (!pads[owner].vpad)
        give_vpad(owner);
    hooks.notify("Joy-Con pair ready as one controller");
}

/* Ends a pair. The virtual pad stays with the half that is kept. */
static void part(int slot, int keep)
{
    int other = pads[slot].partner, gone = keep == slot ? other : slot;

    if (!pads[keep].vpad) {
        pads[keep].vpad = pads[gone].vpad;
        pads[keep].refused_since = pads[gone].refused_since;
        pads[keep].user = pads[gone].user;
        pads[keep].sure = pads[gone].sure;
        pads[keep].orphan_ms = pads[gone].orphan_ms;
        pads[keep].gone = pads[gone].gone;
        pads[keep].ps_ms = pads[gone].ps_ms;
        pads[keep].picked_ms = pads[gone].picked_ms;
        pads[keep].cross_ms = pads[gone].cross_ms;
        pads[gone].vpad = NULL;
    }
    pads[slot].partner = pads[other].partner = -1;
}

/* Its first report says whether it is a Joy-Con, and which. */
static void place(int slot)
{
    Pad *p = &pads[slot];

    p->typed = true;
    p->side = p->state.joycon;
    if (p->side) {
        snprintf(p->name + strlen(p->name), sizeof(p->name) - strlen(p->name), " (%c)",
                 p->side == JOYCON_LEFT ? 'L' : 'R');
        for (int i = 0; i < HOST_MAX_PADS; i++) {
            const Pad *q = &pads[i];
            if (i != slot && q->used && q->side && q->side != p->side && q->partner < 0 && !q->alone) {
                join(i, slot);
                return;
            }
        }
        p->waiting = true;
        log_line("slot %d: %s waits for its other half", slot, p->name);
        hooks.notify("%s connected. Now pair the %s one, or hold SL + SR to use it alone", p->name,
                     p->side == JOYCON_LEFT ? "right" : "left");
        return;
    } else if (strcmp(p->name, "Joy-Con") == 0) {
        snprintf(p->name, sizeof(p->name), "NES Controller");   /* same ids */
    }
    give_vpad(slot);
}

/* Held long enough? Fires once per hold. */
static bool gesture(Pad *p, bool held, long hold_ms, long now)
{
    if (!held) {
        p->gesture_since = 0;
        return false;
    }
    if (!p->gesture_since)
        p->gesture_since = now;
    if (p->gesture_since < 0 || now - p->gesture_since < hold_ms)
        return false;
    p->gesture_since = -1;
    return true;
}

static bool both_shoulders(const Pad *p)
{
    uint32_t want = p->side == JOYCON_LEFT ? PAD_L1 | PAD_L2 : PAD_R1 | PAD_R2;
    return (p->state.half_buttons & want) == want;
}

static void joycon_gestures(int slot, long now)
{
    Pad *p = &pads[slot];

    if (p->partner >= 0) {
        if (gesture(p, p->state.half_rail, SPLIT_MS, now)) {
            int other = p->partner;
            int keep = p->vpad ? slot : other;
            part(slot, keep);
            p->alone = pads[other].alone = true;
            log_line("slots %d and %d: Joy-Cons split", slot, other);
            give_vpad(keep == slot ? other : slot);
        }
        return;
    }
    if (p->waiting) {
        if (gesture(p, p->state.half_rail, ALONE_MS, now)) {
            p->waiting = false;
            p->alone = true;
            give_vpad(slot);
        }
        return;
    }
    for (int i = 0; i < HOST_MAX_PADS; i++) {
        Pad *q = &pads[i];
        if (i == slot || !q->used || !q->side || q->side == p->side || q->partner >= 0 || q->waiting)
            continue;
        if (!both_shoulders(q))
            continue;
        if (gesture(p, both_shoulders(p), JOIN_MS, now))
            join(slot, i);
        return;
    }
    p->gesture_since = 0;
}

/* The two halves, held upright, as one controller. */
static void merge(const Pad *a, const Pad *b, pad_state *out)
{
    const pad_state *l = &(a->side == JOYCON_LEFT ? a : b)->state;
    const pad_state *r = &(a->side == JOYCON_LEFT ? b : a)->state;

    pad_state_reset(out);
    out->buttons = l->half_buttons | r->half_buttons;
    out->lx = l->half_x;
    out->ly = l->half_y;
    out->rx = r->half_x;
    out->ry = r->half_y;
    out->l2 = out->buttons & PAD_L2 ? 255 : 0;
    out->r2 = out->buttons & PAD_R2 ? 255 : 0;
    out->battery_pct = l->battery_pct < r->battery_pct ? l->battery_pct : r->battery_pct;
}

static void on_connect(void *ud, int slot, const pad_info *info)
{
    Pad *p = &pads[slot];

    (void)ud;
    memset(p, 0, sizeof(*p));
    p->used = true;
    p->partner = -1;
    p->connected_ms = p->touched_ms = now_ms();
    snprintf(p->name, sizeof(p->name), "%s", info->profile);
    log_line("slot %d: %s (%04x:%04x)", slot, info->profile, info->vid, info->pid);
}

/* Set once the PS5 has said who its players are. Without that, a controller
 * never gets a user, and Circle must stay an ordinary button. */
static bool players_known;

static void note_buttons(Pad *p, uint32_t buttons, long now)
{
    uint32_t pressed = buttons & ~p->held;

    p->held = buttons;
    if (pressed & PAD_PS)
        p->ps_ms = now;
    if (pressed & PAD_CROSS) {
        p->cross_ms = now;
        if (!p->picked_ms)
            p->picked_ms = now;
    }
    if ((pressed & PAD_CIRCLE) && players_known && !p->user && !p->picked_ms && !p->cancel_ms)
        p->cancel_ms = now;
}

/* The PS5 keeps a virtual DualSense with the user it was given to. A new one
 * makes it ask again. */
static void repick(int slot, uint32_t buttons, long now)
{
    Pad *p = &pads[slot];
    const uint32_t both = PAD_CREATE | PAD_OPTIONS;

    if ((buttons & both) != both) {
        p->repick_since = 0;
    } else if (!p->repick_since) {
        p->repick_since = now;
    } else if (p->repick_since > 0 && now - p->repick_since >= REPICK_MS) {
        log_line("slot %d: asking again who is playing", slot);
        take_vpad(slot);
        give_vpad(slot);
        p->repick_since = -1;
    }
}

static void on_state(void *ud, int slot, const pad_state *st)
{
    Pad *p = &pads[slot], *owner = p;
    NormalizedInput input;
    uint32_t buttons;
    long now = now_ms();

    (void)ud;
    if (!p->used)
        return;
    p->state = *st;
    if (in_use(st))
        p->touched_ms = now;
    if (!p->typed)
        place(slot);
    if (p->side)
        joycon_gestures(slot, now);

    if (p->partner >= 0) {
        pad_state both;
        merge(p, &pads[p->partner], &both);
        pad_to_normalized(&both, &input);
        if (!p->vpad)
            owner = &pads[p->partner];
        buttons = both.buttons;
    } else {
        pad_to_normalized(st, &input);
        buttons = st->buttons;
    }
    if (!owner->vpad)
        return;
    note_buttons(owner, buttons, now);
    repick((int)(owner - pads), buttons, now);
    if (!owner->vpad)
        return;
    if (vpad_submit_input(owner->vpad, &input) == 0) {
        owner->refused_since = 0;
    } else if (!owner->refused_since) {
        owner->refused_since = now;
        log_line("slot %d: the virtual DualSense refused input (errno %d)", slot, errno);
    }
}

static void on_disconnect(void *ud, int slot)
{
    Pad *p = &pads[slot];
    bool had_vpad;

    (void)ud;
    keen_until_ms = now_ms() + SEARCH_KEEN_MS;
    if (!p->used)
        return;
    if (p->partner >= 0) {          /* the other half plays on by itself */
        part(slot, p->partner);
        hooks.notify("%s disconnected", p->name);
    }
    had_vpad = p->vpad != NULL;
    take_vpad(slot);
    if (had_vpad)
        hooks.notify("%s disconnected", p->name);
    p->used = false;
}

static void on_idle(void *ud)
{
    (void)ud;
    if (hooks.idle)
        hooks.idle();
}

static void on_system(void *ud, host_system_news what)
{
    static long full_said_ms;

    (void)ud;
    switch (what) {
    case SYSTEM_CALL_LEFT:
        break;                      /* nothing to say if it connects at once */
    case SYSTEM_CALL_AGAIN:
        hooks.notify("Press the PS button on the DualSense once more: the PS5 is ready for it now");
        break;
    case SYSTEM_REFUSED:
        hooks.notify("The PS5 did not take that DualSense. Press its PS button to try again");
        break;
    case SYSTEM_FULL:
        if (!full_said_ms || now_ms() - full_said_ms > 5000)
            hooks.notify("The PS5 already has 4 controllers, the most it takes. Turn one off first");
        full_said_ms = now_ms();
        break;
    case SYSTEM_PAIRING:
        hooks.notify("The PS5 is searching for controllers: AnyController waits for a minute");
        break;
    case SYSTEM_LEAVING:
        break;
    }
}

/* Switches a controller off, both halves of a pair. */
static void switch_off(int slot)
{
    int other = pads[slot].partner;

    if (other >= 0) {
        part(slot, slot);
        pads[other].used = false;
        host_power_off(host, other);
    }
    take_vpad(slot);
    pads[slot].used = false;
    host_power_off(host, slot);
}

/* The PS5 disconnected a virtual DualSense, or its user picker was left with
 * Circle: the controller is switched off too, as a DualSense would be. */
static void follow_removed_pads(long now)
{
    for (int i = 0; i < HOST_MAX_PADS; i++) {
        Pad *p = &pads[i];

        if (!p->used || !p->vpad)
            continue;
        if (p->cancel_ms && now - p->cancel_ms >= CANCEL_MS) {
            log_line("slot %d: no user picked, switching the controller off", i);
            hooks.notify("%s switched off: no user was picked. Press a button on it to try again",
                         p->partner >= 0 ? "Joy-Con pair" : p->name);
            switch_off(i);
        } else if (p->gone || (p->orphan_ms && now - p->orphan_ms >= ORPHAN_MS)) {
            log_line("slot %d: %s, switching the controller off", i,
                     p->gone ? "disconnected by the PS5" : "left without a user by the PS5");
            hooks.notify("%s switched off", p->partner >= 0 ? "Joy-Con pair" : p->name);
            switch_off(i);
        } else if (p->refused_since && now - p->refused_since >= VPAD_GONE_MS) {
            log_line("slot %d: disconnected by the console, switching the controller off", i);
            switch_off(i);
        }
    }
}

static void remove_pads(void)
{
    for (int i = 0; i < HOST_MAX_PADS; i++) {
        take_vpad(i);
        pads[i].used = false;
    }
}

/* ---- players ------------------------------------------------------------- */

static void set_user(int slot, int32_t user, bool sure, const char *why)
{
    pads[slot].sure = sure;
    if (pads[slot].user == user)
        return;
    pads[slot].user = user;
    log_line("slot %d: user %#x (%s)", slot, (unsigned)user, why);
}

static bool told_by_ps5;        /* its log names the owners */

/* Controllers of the PS5's own that are connected, as far as it is known. */
static int others(void)
{
    int n = console_log_controllers();

    for (int i = 0; i < HOST_MAX_PADS; i++)
        n -= pads[i].used && pads[i].vpad;
    return n > 0 ? n : 0;
}

static void read_console_log(long now)
{
    static const char *source;
    static bool told;
    static long next_ms;
    uint32_t devices[HOST_MAX_PADS];
    int slots[HOST_MAX_PADS], n = 0;
    ConsoleNews news;

    if (now < next_ms)
        return;
    next_ms = now + PS5_LOG_EVERY_MS;
    for (int i = 0; i < HOST_MAX_PADS; i++)
        if (pads[i].used && pads[i].vpad) {
            devices[n] = (uint32_t)pads[i].vpad->handle;
            slots[n++] = i;
        }
    while (console_log_next(devices, n, &news)) {
        if (news.event == CONSOLE_UNKNOWN) {
            log_show("the PS5 got no answer from a controller that connected to it");
            hooks.notify("The PS5 could not read that controller. If this happens again, turn the console off "
                         "completely, then on");
        } else if (was_ours(news.device)) {
            continue;
        } else if (news.event == CONSOLE_ADDED) {
            host_system_has_pad(host);
        } else if (news.event == CONSOLE_LEAVING) {
            host_system_leaves_pad(host);
        }
        for (int i = 0; i < n; i++) {
            Pad *p = &pads[slots[i]];

            if (devices[i] != news.device)
                continue;
            if (news.event == CONSOLE_GONE) {
                p->gone = true;
                continue;
            }
            told_by_ps5 = true;
            if (news.user) {
                p->orphan_ms = 0;
                set_user(slots[i], news.user, true, "says the PS5");
            } else if (p->user && !p->orphan_ms) {
                p->orphan_ms = now;
            }
        }
    }
    host_system_count(host, others(), console_log_controllers() >= CONSOLE_MAX);
    if (!console_log_source())
        told_by_ps5 = false;        /* back to working it out */
    if (!told || source != console_log_source()) {
        told = true;
        source = console_log_source();
        if (source)
            log_line("the PS5's log: %s", source);
        else
            log_line("the PS5's log cannot be read: turning off from its menu goes unnoticed");
    }
}

/* Which of our controllers a change comes from: the one that pressed the button
 * for it last, not too long ago. -1: none, so another controller did it. */
static int by_ps(long now)
{
    int slot = -1;

    for (int i = 0; i < HOST_MAX_PADS; i++) {
        const Pad *p = &pads[i];
        if (p->used && p->vpad && p->ps_ms && now - p->ps_ms <= PS_MS &&
            (slot < 0 || p->ps_ms > pads[slot].ps_ms))
            slot = i;
    }
    return slot;
}

static int by_cross(long now, long within)
{
    int slot = -1;
    long latest = 0;

    for (int i = 0; i < HOST_MAX_PADS; i++) {
        const Pad *p = &pads[i];
        /* Once it is supposed to have a user, its Cross is part of a game. */
        long pressed = p->user ? p->picked_ms : p->cross_ms;
        if (p->used && p->vpad && !p->sure && pressed && now - pressed <= within && pressed > latest) {
            slot = i;
            latest = pressed;
        }
    }
    return slot;
}

/* The first question to the PS5 leaves a file behind until it is answered. If
 * the payload did not survive it, this version does not ask again. */
static bool first_question(Players *cur)
{
    char seen[32] = "";
    FILE *f;
    bool ok;

    f = fopen(PLAYERS_BUSY, "r");
    if (f) {
        if (!fgets(seen, sizeof(seen), f))
            seen[0] = '\0';
        fclose(f);
        if (strcmp(seen, ANYCONTROLLER_VERSION) == 0) {
            log_line("player lights are off: asking the PS5 for its players failed before");
            return false;
        }
    }
    f = fopen(PLAYERS_BUSY, "w");
    if (f) {
        fputs(ANYCONTROLLER_VERSION, f);
        fclose(f);
    }
    ok = players_read(cur);
    unlink(PLAYERS_BUSY);
    if (!ok)
        log_line("the PS5 does not say who its players are: no player lights");
    return ok;
}

static void show_players(long now)
{
    static Players last;
    static long next_ms;
    static enum { UNASKED, ANSWERED, REFUSED } answer;
    Players cur;
    int slot;
    int32_t joined = 0;
    bool playing = false;

    if (now < next_ms || answer == REFUSED)
        return;
    next_ms = now + PLAYERS_EVERY_MS;
    /* Not before a controller is in use: pairing never depends on this. */
    for (int i = 0; i < HOST_MAX_PADS; i++)
        playing |= pads[i].used && pads[i].vpad;
    if (!playing)
        return;
    if (answer == UNASKED) {
        answer = first_question(&last) ? ANSWERED : REFUSED;
        players_known = answer == ANSWERED;
        return;
    }
    if (!players_read(&cur))
        return;
    for (int i = 0; i < PLAYERS_MAX; i++)
        if (cur.user[i] && !player_number(&last, cur.user[i]))
            joined = cur.user[i];
    if (told_by_ps5) {
        joined = 0;
        last = cur;
    }
    if (joined && (slot = by_cross(now, SIGN_IN_MS)) >= 0)
        set_user(slot, joined, true, "signed in");
    if (cur.front != last.front && player_number(&cur, cur.front)) {
        if ((slot = by_ps(now)) >= 0)
            set_user(slot, cur.front, true, "came to the front with PS");
        else if (!joined && (slot = by_cross(now, PICKED_MS)) >= 0)
            set_user(slot, cur.front, true, "came to the front with Cross");
    }
    for (int i = 0; i < HOST_MAX_PADS; i++) {
        Pad *p = &pads[i];
        if (!p->used || !p->vpad || told_by_ps5)
            continue;
        if (p->user && !player_number(&cur, p->user))
            set_user(i, 0, false, "signed out");
        else if (!p->user && p->picked_ms && now - p->picked_ms > PICKED_MS && player_number(&cur, cur.front))
            set_user(i, cur.front, false, "in front already");
    }
    last = cur;

    for (int i = 0; i < HOST_MAX_PADS; i++) {
        Pad *p = &pads[i];
        const Pad *owner = p->partner >= 0 && !p->vpad ? &pads[p->partner] : p;
        int player = player_number(&cur, owner->user);

        if (!p->used || !p->typed || p->light == player)
            continue;
        p->light = player;
        host_set_player(host, i, player);
    }
}

/* ---- looking for pads ---------------------------------------------------- */

static void search(long now)
{
    bool connected = false, half = false;
    long touched = 0, latest = 0;

    if (now < next_search_ms)
        return;

    for (int i = 0; i < HOST_MAX_PADS; i++) {
        const Pad *p = &pads[i];
        if (!p->used)
            continue;
        connected = true;
        if (p->touched_ms > touched)
            touched = p->touched_ms;
        if (p->connected_ms > latest)
            latest = p->connected_ms;
        if (p->side && p->partner < 0 && !p->alone)
            half = true;            /* its other half needs no virtual pad */
    }
    if ((!vpad_available() || console_log_controllers() >= CONSOLE_MAX) && !half)
        return;                     /* no room for another */

    bool group = connected && now - latest < GROUP_MS;
    if (connected && !half && now - touched < (group ? GROUP_UNTOUCHED_MS : UNTOUCHED_MS))
        return;
    if (connected && !group && now - touched > UNTOUCHED_MAX_MS)
        return;

    if (host_search(host, !connected && !others() ? SEARCH_KEEN_BURST : SEARCH_BURST))
        next_search_ms = now + (group ? GROUP_EVERY_MS : now < keen_until_ms ? SEARCH_KEEN_EVERY_MS : SEARCH_EVERY_MS);
    else
        next_search_ms = now + 500;     /* busy with a pad, or standing aside */
}

/* Test versions: whether this kernel lets a process watch the USB traffic without
 * taking part in it (usbpf). That would end all sharing. Nothing is captured. */
static void look_for_usbpf(void)
{
    static const char *const nodes[] = { "/dev/bpf", "/dev/bpf0" };
    char found[96] = "";
    int fd = -1;

    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]) && fd < 0; i++)
        fd = open(nodes[i], O_RDWR);
    if (fd < 0) {
        log_line("usbpf: no /dev/bpf (errno %d)", errno);
        return;
    }
    for (int i = 0; i < 4; i++) {
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "usbus%d", i);
        if (ioctl(fd, BIOCSETIF, &ifr) == 0)
            snprintf(found + strlen(found), sizeof(found) - strlen(found), " usbus%d", i);
    }
    log_line("usbpf: /dev/bpf is there, USB buses to watch:%s", found[0] ? found : " none");
    close(fd);
}

/* ---- the chip ------------------------------------------------------------ */

static void close_chip(void)
{
    /* Virtual pads first: they outlive the process if it is cut off while
     * waiting for the chip. Again after, for one that connected meanwhile. */
    remove_pads();
    host_close(host);
    remove_pads();
    console_log_close();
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
    host_events ev = { on_connect, on_state, on_disconnect, NULL, on_idle, on_system };
    hci_t hci;

    tries++;
    if (hci_usb_open(&hci)) {
        host = host_open(hci, DB_PATH, &ev);
        if (host) {
            state = BT_OPEN;
            next_search_ms = 0;
            keen_until_ms = now_ms() + SEARCH_KEEN_MS;
            log_line("open, searching for controllers");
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
    log_line("=== AnyController %s ===", ANYCONTROLLER_VERSION);
    unlink(STATE_DIR "/onepress.txt");      /* of 0.5.1-beta.6 */
    if (ANYCONTROLLER_TEST) {
        log_screen(hooks.notify);
        console_log_copy(PS5_LOG_PATH);
        look_for_usbpf();
    } else {                    /* what test versions left: it holds user names */
        unlink(PS5_LOG_PATH);
        unlink(PS5_LOG_PATH ".1");
    }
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
    read_console_log(now_ms());
    follow_removed_pads(now_ms());
    show_players(now_ms());

    if (host_transport_lost(host)) {
        log_line("the Bluetooth chip stopped answering, opening it again");
        close_chip();
        begin_open(OPEN_RETRY_MS);
    }
    return true;
}

void bt_emergency(void)
{
    host_emergency();
}

void bt_shutdown(void)
{
    close_chip();
    console_log_copy(NULL);
    log_screen(NULL);
    log_line("stopped");
    log_close();
}
