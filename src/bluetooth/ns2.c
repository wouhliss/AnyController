/* AnyController: Nintendo Switch 2 controllers (Joy-Con 2, Pro Controller 2).
 *
 * Bluetooth LE, but nothing in it is standard: no HID over GATT, and any try
 * at standard pairing makes them hang up. They have
 *
 *   an advert     Nintendo's manufacturer data, with the product and the
 *                 address of the host they belong to (none: pairing mode)
 *   a command and a reply characteristic
 *                 cmd 0x91 0x01 sub 0x00 len 0 0 data, answered in kind
 *   their own pairing, through those commands: after it they call this
 *                 console's address when a button is pressed. The link is
 *                 not encrypted.
 *   two input characteristics
 *                 report 0x05, 63 bytes, the same for every model, and the
 *                 model's own (0x07, 0x08 or 0x09), which the console uses.
 *                 Some controllers accept to send the first and never do:
 *                 they are then asked for the second.
 *
 * Protocol: ndeadly's switch2_controller_research. Order and choice of the
 * start-up commands: joy2con and joycon2-dongle (both GPL-3.0-or-later), which
 * were made on real controllers.
 *
 * The reports are read in profiles.c.
 */
#include "host_int.h"
#include "log.h"
#include "util.h"

#include <string.h>

#define CID_ATT        0x0004
#define NINTENDO       0x0553       /* company id in the advert */
#define VID_NINTENDO   0x057E
#define PID_PRO        0x2069

#define T_NS2_ATT      1500         /* before a request is repeated */
#define T_NS2_CMD      1000
#define NS2_TRIES         4
#define T_NS2_MUTE     1500         /* ready but no input: another way is tried */

enum {
    N_START, N_MTU, N_CHARS, N_GATE, N_REPLY_ON, N_COMMANDS, N_RATE, N_INPUT_ON, N_DONE,
    /* For pads that send no input: */
    N_OWN_RATE, N_OWN_ON, N_CHECK
};

/* Commands, in order. */
enum {
    C_FIRMWARE, C_LONG,
    C_CAL_USER_1, C_CAL_FACTORY_1, C_CAL_USER_2, C_CAL_FACTORY_2,
    C_PAIR_HOST, C_PAIR_KEY, C_PAIR_CHECK, C_PAIR_DONE,
    C_FEATURES_SET, C_FEATURES_ON,
    /* Second way, for pads silent after those: what other projects send. */
    C_AGAIN, C_03_0D = C_AGAIN, C_07_01, C_16_01, C_FEATURES_SET_2, C_11_03, C_0A_08, C_11_01,
    C_FEATURES_ON_2, C_COMMON, C_01_0C, C_01_01,
    /* Third way: the model's own report. */
    C_OWN,
    C_COUNT
};

/* Packet sizes offered, one for each try. The working projects use 247 to 512.
 * With 60, a report is cut to what fits in one USB packet of 64 bytes. */
#define NS2_WAYS 3
static const uint16_t mtu_of[NS2_WAYS] = { 512, 60, 247 };

static const uint32_t cal_addr[4] = { 0x1FC040, 0x0130A8, 0x1FC060, 0x0130E8 };

/* Characteristics, least significant byte first as they are sent, and the
 * handles every model has had so far. */
static const uint8_t uuid_input[16]   = { 0xd2, 0x7f, 0xdf, 0x09, 0x8f, 0x11, 0x8f, 0x82,
                                          0xad, 0x49, 0xfe, 0x89, 0xbe, 0xe9, 0x7d, 0xab };
static const uint8_t uuid_command[16] = { 0x05, 0xf0, 0xe5, 0x4f, 0xa5, 0x1e, 0x44, 0xaf,
                                          0x6c, 0x4e, 0xb7, 0x8e, 0xc9, 0x4a, 0x9d, 0x64 };
static const uint8_t uuid_reply[16]   = { 0x6a, 0x83, 0x11, 0xb1, 0x15, 0x53, 0x0a, 0xa2,
                                          0x36, 0x4d, 0xd8, 0xd9, 0x61, 0xa9, 0x65, 0xc7 };
static const uint8_t uuid_own[3][16] = {
    /* Joy-Con 2 (L) */                 { 0x2a, 0xa3, 0x41, 0xb2, 0x1c, 0xa8, 0x16, 0xa7,
                                          0x32, 0x4d, 0x54, 0x73, 0xb5, 0xbb, 0x1b, 0xcc },
    /* Joy-Con 2 (R) */                 { 0x42, 0xf4, 0x2b, 0x14, 0x67, 0x8b, 0x0c, 0xb2,
                                          0xca, 0x4c, 0xfc, 0x2f, 0x1e, 0xe0, 0xa9, 0xd5 },
    /* Pro Controller 2 */              { 0xf8, 0xc0, 0xfc, 0x5f, 0x75, 0x32, 0x58, 0x82,
                                          0x19, 0x46, 0x3e, 0xec, 0x6c, 0x86, 0x92, 0x74 },
};
#define H_GATE     0x0005           /* the console writes 1 here first */
#define H_INPUT    0x000A
#define H_OWN      0x000E
#define H_VIBRATION 0x0012
#define H_COMMAND  0x0014
#define H_REPLY    0x001A

/* ---- the advert ------------------------------------------------------------- */

/* Whether this advert is a Switch 2 controller's, for us or in pairing mode.
 * Returns 0: not one; 1: one that belongs to another host; 2: ours or free. */
int ns2_advert(const host_t *h, const uint8_t *d, int n, uint16_t *pid, int *sync)
{
    static const uint8_t none[6];
    int i;

    for (i = 0; i + 1 < n && d[i] && i + 1 + d[i] <= n; i += 1 + d[i]) {
        const uint8_t *v = d + i + 2;
        if (d[i + 1] != 0xFF || d[i] < 1 + 18 || le16(v) != NINTENDO || le16(v + 5) != VID_NINTENDO) continue;
        *pid = (uint16_t)le16(v + 7);
        if (!profile_find(VID_NINTENDO, *pid)) return 0;
        *sync = memcmp(v + 12, none, 6) == 0;
        return *sync || memcmp(v + 12, h->bdaddr, 6) == 0 ? 2 : 1;
    }
    return 0;
}

int ns2_known(const db_rec *d)
{
    return d->le && d->vid == VID_NINTENDO && (d->pid == 0x2066 || d->pid == 0x2067 || d->pid == PID_PRO);
}

/* Which of the packet sizes a pad is on. */
static uint8_t *try_of(host_t *h, const uint8_t *addr)
{
    int i, k = -1;

    for (i = 0; i < HOST_MAX_PADS; i++) {
        if (memcmp(h->ns2_tries[i].addr, addr, 6) == 0) return &h->ns2_tries[i].n;
        if (k < 0 && !h->ns2_tries[i].used) k = i;
    }
    if (k < 0) k = 0;
    memcpy(h->ns2_tries[k].addr, addr, 6);
    h->ns2_tries[k].used = 1;
    h->ns2_tries[k].n = 0;
    return &h->ns2_tries[k].n;
}

static void next_try(host_t *h, const uint8_t *addr)
{
    uint8_t *n = try_of(h, addr);

    if (*n + 1 < NS2_WAYS) (*n)++;
}

void ns2_begin(host_t *h, link_t *l, uint16_t pid, int sync)
{
    l->le_s.ns2_sync = sync;
    l->le_s.ns2_light = -1;
    l->le_s.ns2_try = *try_of(h, l->addr);
    l->pairing = sync;
    l->vid = VID_NINTENDO;
    l->pid = pid;
    l->ids_known = 1;
    l->prof = profile_find(VID_NINTENDO, pid);
    if (l->prof->setup) l->prof->setup(l->pctx.bytes, l->vid, l->pid);
}

/* ---- sending ----------------------------------------------------------------- */

static int command(host_t *h, link_t *l, uint8_t cmd, uint8_t sub, const uint8_t *data, int n)
{
    uint8_t q[3 + 8 + 32];

    if (n > 32) return 0;
    memset(q, 0, sizeof q);
    q[0] = 0x52;                        /* write command */
    put16(q + 1, l->le_s.ns2_command);
    q[3] = cmd;
    q[4] = 0x91;
    q[5] = 0x01;                        /* over Bluetooth */
    q[6] = sub;
    q[8] = (uint8_t)n;
    if (n) memcpy(q + 11, data, (size_t)n);
    l->le_s.ns2_wait[0] = cmd;
    l->le_s.ns2_wait[1] = sub;
    return l2_send(h, l, CID_ATT, q, 11 + n);
}

/* The model's own report. */
static uint8_t own_report(const link_t *l)
{
    return l->pid == 0x2067 ? 0x07 : l->pid == 0x2066 ? 0x08 : 0x09;
}

/* Player lights. No player yet: all four. */
static int send_lights(host_t *h, link_t *l)
{
    uint8_t d[8] = { 0 };
    int player = l->out.player;

    d[0] = player >= 1 && player <= 4 ? (uint8_t)(1u << (player - 1)) : 0x0F;
    if (!command(h, l, 0x09, 0x07, d, 8)) return 0;
    l->le_s.ns2_light = player;
    return 1;
}

/* Sends start-up command `i`, or returns 0 if this pad has no need of it. */
static int start_command(host_t *h, link_t *l, int i)
{
    uint8_t d[20];

    memset(d, 0, sizeof d);
    switch (i) {
    case C_FIRMWARE:
        command(h, l, 0x10, 0x01, NULL, 0);
        return 1;
    case C_LONG:                                /* does an answer as long as a report arrive? */
        if (mtu_of[l->le_s.ns2_try] < 100) return 0;
        d[0] = 0x40;
        d[1] = 0x7E;
        put32(d + 4, 0x13000);                  /* its serial number and colours */
        command(h, l, 0x02, 0x04, d, 8);
        return 1;
    case C_CAL_USER_2: case C_CAL_FACTORY_2:
        if (l->pid != PID_PRO) return 0;        /* a Joy-Con has one stick */
        /* fall through */
    case C_CAL_USER_1: case C_CAL_FACTORY_1:
        d[0] = i == C_CAL_USER_1 || i == C_CAL_USER_2 ? 11 : 9;
        d[1] = 0x7E;
        put32(d + 4, cal_addr[i - C_CAL_USER_1]);
        command(h, l, 0x02, 0x04, d, 8);
        return 1;
    case C_PAIR_HOST:
        if (!l->le_s.ns2_sync) return 0;        /* it already belongs to this console */
        d[1] = 2;                               /* it takes two addresses */
        memcpy(d + 2, h->bdaddr, 6);
        memcpy(d + 8, h->bdaddr, 6);
        d[8]--;                                 /* as the console's second one is */
        command(h, l, 0x15, 0x01, d, 14);
        return 1;
    case C_PAIR_KEY: case C_PAIR_CHECK:
        /* The key and the challenge are ours to choose. Neither is used
         * again: the link is not encrypted. */
        if (!l->le_s.ns2_sync) return 0;
        le_random(d + 1, 16);
        command(h, l, 0x15, i == C_PAIR_KEY ? 0x04 : 0x02, d, 17);
        return 1;
    case C_PAIR_DONE:
        if (!l->le_s.ns2_sync) return 0;
        command(h, l, 0x15, 0x03, d, 1);
        return 1;
    case C_FEATURES_SET: case C_FEATURES_ON: case C_FEATURES_SET_2: case C_FEATURES_ON_2:
        d[0] = l->pid == PID_PRO ? 0x27 : 0x37; /* what the Switch 2 itself asks for */
        command(h, l, 0x0C, i == C_FEATURES_SET || i == C_FEATURES_SET_2 ? 0x02 : 0x04, d, 4);
        return 1;
    case C_03_0D:
        memset(d, 0xFF, 8);
        d[0] = 0x01;
        d[1] = 0x00;
        command(h, l, 0x03, 0x0D, d, 8);
        return 1;
    case C_07_01:
        command(h, l, 0x07, 0x01, NULL, 0);
        return 1;
    case C_16_01:
        command(h, l, 0x16, 0x01, NULL, 0);
        return 1;
    case C_11_03:
        command(h, l, 0x11, 0x03, NULL, 0);
        return 1;
    case C_0A_08: {
        static const uint8_t v[20] = { 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x35, 0x00, 0x46 };
        command(h, l, 0x0A, 0x08, v, 20);
        return 1;
    }
    case C_11_01:
        command(h, l, 0x11, 0x01, NULL, 0);
        return 1;
    case C_COMMON: case C_OWN:                  /* which report */
        d[0] = i == C_COMMON ? 0x05 : own_report(l);
        command(h, l, 0x03, 0x0A, d, 4);
        return 1;
    case C_01_0C:
        command(h, l, 0x01, 0x0C, NULL, 0);
        return 1;
    case C_01_01:
        command(h, l, 0x01, 0x01, d, 4);
        return 1;
    default:
        return 0;
    }
}

static void write_handle(host_t *h, link_t *l, uint16_t handle, uint8_t value)
{
    uint8_t q[5] = { 0x12, 0, 0, value, 0x00 };

    put16(q + 1, handle);
    le_att_send(h, l, q, 5);
}

/* ---- start-up ------------------------------------------------------------------ */

static void next_command(host_t *h, link_t *l, long now);

static void go(host_t *h, link_t *l, int state)
{
    le_link *e = &l->le_s;
    uint8_t q[7];

    e->ns2_state = state;
    switch (state) {
    case N_MTU:
        q[0] = 0x02;
        put16(q + 1, mtu_of[e->ns2_try]);
        le_att_send(h, l, q, 3);
        break;
    case N_CHARS:                       /* read by type: characteristic declarations */
        q[0] = 0x08;
        put16(q + 1, e->cursor);
        put16(q + 3, 0xFFFF);
        put16(q + 5, 0x2803);
        le_att_send(h, l, q, 7);
        break;
    case N_GATE:
        write_handle(h, l, H_GATE, 1);
        break;
    /* Each value is followed by the descriptor that turns it on, then for the
     * input by one that seems to be its rate. Asked for its descriptors, a
     * Joy-Con 2 leaves some out: these places are right, a search is not. */
    case N_REPLY_ON:
        write_handle(h, l, (uint16_t)(e->ns2_reply + 1), 1);
        break;
    case N_COMMANDS:
        next_command(h, l, now_ms());
        break;
    case N_RATE:
        write_handle(h, l, (uint16_t)(e->ns2_input + 2), 0x85);
        break;
    case N_INPUT_ON:
        write_handle(h, l, (uint16_t)(e->ns2_input + 1), 1);
        break;
    case N_OWN_RATE:
        write_handle(h, l, (uint16_t)(e->ns2_own + 2), 0x85);
        break;
    case N_OWN_ON:
        write_handle(h, l, (uint16_t)(e->ns2_own + 1), 1);
        break;
    case N_CHECK:
        q[0] = 0x0A;                    /* read */
        put16(q + 1, (uint16_t)(e->ns2_input + 1));
        le_att_send(h, l, q, 3);
        break;
    default:
        break;
    }
}

static void finished(host_t *h, link_t *l)
{
    db_rec *r = db_put(h, l->addr);     /* so that it is looked for when it goes away */

    r->le = 1;
    r->addr_type = l->le_s.addr_type;
    r->vid = l->vid;
    r->pid = l->pid;
    db_save(h);
    go(h, l, N_DONE);
    link_ready(h, l);
}

static void next_command(host_t *h, link_t *l, long now)
{
    static const int end[3] = { C_AGAIN, C_OWN, C_COUNT };
    le_link *e = &l->le_s;

    e->ns2_tries = 0;
    e->ns2_t = now;
    if (!l->announced)                          /* otherwise it was only slow */
        while (e->ns2_cmd < end[e->ns2_way] && !start_command(h, l, e->ns2_cmd)) e->ns2_cmd++;
    else
        e->ns2_cmd = end[e->ns2_way];
    if (e->ns2_cmd < end[e->ns2_way]) e->ns2_sent++;
    else go(h, l, l->announced ? N_DONE : e->ns2_way == 2 ? N_OWN_RATE : N_RATE);
}

static void chars_found(host_t *h, link_t *l)
{
    le_link *e = &l->le_s;

    if (!e->ns2_input || !e->ns2_command || !e->ns2_reply)
        log_show("%s: not every channel found, using the usual ones", pad_label(l));
    if (!e->ns2_input) e->ns2_input = H_INPUT;
    if (!e->ns2_command) e->ns2_command = H_COMMAND;
    if (!e->ns2_reply) e->ns2_reply = H_REPLY;
    if (!e->ns2_own) e->ns2_own = H_OWN;
    log_line("%s: handles %#x %#x %#x %#x, MTU %u asked, %u offered, longest list %d bytes", pad_label(l),
             e->ns2_input, e->ns2_own, e->ns2_command, e->ns2_reply, mtu_of[e->ns2_try], e->mtu, e->ns2_long);
    go(h, l, N_GATE);
}

/* The answer to our pending request. */
void ns2_response(host_t *h, link_t *l, const uint8_t *d, int n)
{
    le_link *e = &l->le_s;
    int err = d[0] == 0x01 && n >= 5 && d[1] == e->req[0];
    int i;

    if (!err && d[0] != e->req[0] + 1) return;
    e->req_len = 0;
    if (n > e->ns2_long) e->ns2_long = n;
    /* The end of the list is an error too. */
    if (err && e->ns2_state != N_CHARS)
        log_show("%s: request %#04x refused in step %d (error %#04x)", pad_label(l), d[1], e->ns2_state, d[4]);

    switch (e->ns2_state) {
    case N_MTU:
        if (!err && n >= 3) e->mtu = (uint16_t)le16(d + 1);
        e->cursor = 1;
        go(h, l, N_CHARS);
        break;
    case N_CHARS:
        if (err || n < 2 || d[1] < 7) {         /* the end of the list */
            chars_found(h, l);
            break;
        }
        for (i = 2; i + d[1] <= n; i += d[1]) {
            uint16_t value = (uint16_t)le16(d + i + 3);
            const uint8_t *uuid = d + i + 5;
            e->cursor = (uint16_t)(le16(d + i) + 1);
            if (d[1] != 21) continue;           /* a 16-bit uuid */
            if (memcmp(uuid, uuid_command, 16) == 0) e->ns2_command = value;
            else if (memcmp(uuid, uuid_input, 16) == 0) e->ns2_input = value;
            else if (memcmp(uuid, uuid_own[own_report(l) - 0x07], 16) == 0) e->ns2_own = value;
            else if (memcmp(uuid, uuid_reply, 16) == 0) e->ns2_reply = value;
        }
        if (e->ns2_input && e->ns2_command && e->ns2_reply) chars_found(h, l);
        else go(h, l, N_CHARS);
        break;
    case N_GATE:                                /* fine if refused, like the rates */
        go(h, l, N_REPLY_ON);
        break;
    case N_REPLY_ON:
        e->ns2_cmd = 0;
        go(h, l, N_COMMANDS);
        break;
    case N_RATE:
        go(h, l, N_INPUT_ON);
        break;
    case N_OWN_RATE:
        go(h, l, N_OWN_ON);
        break;
    case N_CHECK:
        e->ns2_switch_is = err ? -(int)d[4] : n >= 2 ? d[1] : 0;
        /* fall through */
    case N_INPUT_ON:
    case N_OWN_ON:
        e->ns2_t = now_ms();
        if (l->ready) go(h, l, N_DONE);
        else finished(h, l);
        break;
    default:
        break;
    }
}

static void on_reply(host_t *h, link_t *l, const uint8_t *d, int n)
{
    le_link *e = &l->le_s;
    int i = e->ns2_cmd;

    e->ns2_answers++;
    if (n > e->ns2_long) e->ns2_long = n;
    if (e->ns2_state != N_COMMANDS || n < 8 || d[0] != e->ns2_wait[0] || d[3] != e->ns2_wait[1]) return;

    if (d[1] != 0x01) {
        log_line("%s: command %#04x/%#04x refused", pad_label(l), d[0], d[3]);
    } else if (i == C_FIRMWARE && n >= 11) {
        log_line("%s: its firmware is %u.%u.%u", pad_label(l), d[8], d[9], d[10]);
    } else if (i >= C_CAL_USER_1 && i <= C_CAL_FACTORY_2) {     /* length, 3 unused, address, data */
        int which = i - C_CAL_USER_1, user = !(which & 1);
        const uint8_t *cal = d + 16;
        if (n < 16 + 9) {
            log_line("%s: short calibration", pad_label(l));
        } else if (le16(d + 12) != (cal_addr[which] & 0xFFFF)) {
            return;                             /* a late answer to another read */
        } else if (!user) {
            ns2_calibration(l->pctx.bytes, which > 1, cal, 0);
        } else if (n >= 16 + 11 && cal[0] == 0xB2 && cal[1] == 0xA1) {
            ns2_calibration(l->pctx.bytes, which > 1, cal + 2, 1);
        }
    } else if (i == C_PAIR_DONE) {
        log_show("%s: paired with this PS5", pad_label(l));
    }
    e->ns2_cmd++;
    next_command(h, l, now_ms());
}

void ns2_notification(host_t *h, link_t *l, uint16_t handle, const uint8_t *d, int n)
{
    le_link *e = &l->le_s;
    uint8_t rep[80];

    if (handle == e->ns2_reply) {
        on_reply(h, l, d, n);
    } else if ((handle == e->ns2_input || handle == e->ns2_own) && n > 0) {
        if (!e->ns2_reports++)
            log_show("%s: INPUT ARRIVES (%d bytes, try %d, way %d)", pad_label(l), n, e->ns2_try + 1, e->ns2_way + 1);
        if (!l->ready) return;                  /* its calibration may not be known */
        if (n > (int)sizeof rep - 1) n = (int)sizeof rep - 1;
        rep[0] = handle == e->ns2_input ? 0x05 : own_report(l);
        memcpy(rep + 1, d, (size_t)n);
        link_input(h, l, rep, n + 1);
    } else if (!e->ns2_odd) {
        e->ns2_odd = handle;
        log_show("%s: %d bytes from handle %#x, not expected", pad_label(l), n, handle);
    }
}

/* A report is longer than an LE or a USB packet may be, and then comes in
 * pieces. Any of them can go to the system's driver, which reads the same
 * pipe, and the report would be lost with it. The first piece has all the
 * controls: it is read alone, and the others are let go. */
int ns2_first_piece(host_t *h, link_t *l)
{
    le_link *e = &l->le_s;
    const uint8_t *f = l->rx;           /* length, channel, then the notification */
    uint16_t handle;

    if (!e->ns2 || !e->ns2_input || l->rx_len < 4 + 3 + NS2_CONTROLS || le16(f + 2) != CID_ATT ||
        f[4] != 0x1B) return 0;
    handle = (uint16_t)le16(f + 5);
    if (handle != e->ns2_input && handle != e->ns2_own) return 0;
    e->ns2_early++;
    ns2_notification(h, l, handle, f + 7, l->rx_len - 7);
    l->rx_need = 0;
    return 1;
}

/* Connected, asked for its input, and silent: the other ways, in turn. */
static void mute(host_t *h, link_t *l, long now)
{
    le_link *e = &l->le_s;
    unsigned usb[3] = { 0, 0, 0 };

    e->ns2_t = now;
    switch (e->ns2_mutes++) {
    case 0:                             /* started again, with more commands */
        log_show("%s: silent, starting it another way", pad_label(l));
        e->ns2_way = 1;
        e->ns2_cmd = C_AGAIN;
        go(h, l, N_COMMANDS);
        break;
    case 1:                             /* its own report */
        e->ns2_way = 2;
        e->ns2_cmd = C_OWN;
        go(h, l, N_COMMANDS);
        break;
    case 2:                             /* spoken to all the time, as one project does */
        e->ns2_buzz = 1;
        go(h, l, N_CHECK);
        break;
    case 3:
        if (h->hci.ops->acl_counts) h->hci.ops->acl_counts(h->hci.ctx, usb);
        log_show("%s: NO INPUT, try %d: MTU %u, answers %d/%d, longest %d, switch %d, "
                 "chip %u packets, %u cut, %u failed, %u for others",
                 pad_label(l), e->ns2_try + 1, mtu_of[e->ns2_try], e->ns2_answers, e->ns2_sent, e->ns2_long,
                 e->ns2_switch_is, usb[0], usb[1], usb[2], h->acl_others);
        e->ns2_buzz = 0;
        if (e->ns2_try + 1 < NS2_WAYS) {
            next_try(h, l->addr);
            link_disconnect(h, l, "trying another packet size; press a button on it if it goes dark");
        }
        break;
    default:
        break;
    }
}

/* A neutral vibration report, which keeps some models awake. */
static void buzz(host_t *h, link_t *l, long now)
{
    le_link *e = &l->le_s;
    int block, n = l->pid == PID_PRO ? 33 : 17;
    uint8_t q[3 + 33];

    if (now - e->t_req < 15) return;
    e->t_req = now;
    memset(q, 0, sizeof q);
    q[0] = 0x52;
    put16(q + 1, H_VIBRATION);
    for (block = 1; block < n; block += 16) q[3 + block] = (uint8_t)(0x50 | (e->ns2_count & 0x0F));
    e->ns2_count++;
    l2_send(h, l, CID_ATT, q, 3 + n);
}

void ns2_step(host_t *h, link_t *l, long now)
{
    le_link *e = &l->le_s;

    if (e->ns2_state == N_START) {
        e->mtu = 23;
        go(h, l, N_MTU);
    } else if (e->ns2_state == N_COMMANDS) {
        if (now - e->ns2_t < T_NS2_CMD) return;
        if (++e->ns2_tries < (e->ns2_way ? 1 : NS2_TRIES) && e->ns2_cmd != C_LONG) {
            e->ns2_t = now;                     /* it or its answer went astray */
            start_command(h, l, e->ns2_cmd);
            return;
        }
        /* None of them is vital: without its calibration or its pairing the
         * pad still plays. */
        log_show("%s: no answer to command %#04x/%#04x, going on without it",
                 pad_label(l), e->ns2_wait[0], e->ns2_wait[1]);
        e->ns2_cmd++;
        next_command(h, l, now);
    } else if (e->ns2_state == N_DONE) {
        if (e->ns2_buzz && !l->announced) buzz(h, l, now);
        /* Not before its input, or there is none to disturb. */
        if (e->ns2_light != l->out.player && (l->announced || e->ns2_mutes > 2) && send_lights(h, l)) {
            uint8_t steady[4] = { 0 };          /* they go on blinking otherwise */
            command(h, l, 0x09, 0x08, steady, 4);
        }
        if (!l->announced && now - e->ns2_t > T_NS2_MUTE) mute(h, l, now);
    } else if (e->req_len && now - e->t_req > T_NS2_ATT) {
        if (e->req_tries < NS2_TRIES) {
            le_att_send(h, l, e->req, e->req_len);
            return;
        }
        log_show("%s: step %d not answered", pad_label(l), e->ns2_state);
        if (!l->ready) link_disconnect(h, l, "GATT not answered");
        e->req_len = 0;
        e->ns2_t = now;
        e->ns2_state = N_DONE;
    }
}

/* The command the Switch 2 sends its controllers when it goes to sleep. */
int ns2_power_off(host_t *h, link_t *l)
{
    static const uint8_t zero[12];

    return l->le_s.ns2_state == N_DONE && command(h, l, 0x06, 0x02, zero, 12);
}
