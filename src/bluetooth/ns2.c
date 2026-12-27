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
 *                 they are then started as the console would, and asked for
 *                 the second. If that fails too, the first is read over and
 *                 over.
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
#define T_NS2_DEAF      300         /* between commands, if none is ever answered */
#define T_NS2_POLL     1500         /* reading it has to show it alive within this long */
#define T_NS2_REREAD    100
#define NS2_MTU         185

enum {
    N_START, N_MTU, N_CHARS, N_DESCS, N_GATE, N_REPLY_ON, N_RATE, N_INPUT_ON, N_COMMANDS, N_DONE,
    /* For pads that send no input: */
    N_CHECK_SWITCH, N_CHECK_READ, N_OWN_RATE, N_OWN_ON, N_POLL
};

/* Start-up commands, in order. */
enum {
    C_CAL_USER_1, C_CAL_FACTORY_1, C_CAL_USER_2, C_CAL_FACTORY_2,
    C_PAIR_HOST, C_PAIR_KEY, C_PAIR_CHECK, C_PAIR_DONE,
    C_FEATURES_SET, C_FEATURES_ON, C_LEDS, C_LEDS_STEADY,
    C_CONSOLE,              /* from here on only for pads silent after the ones above */
    C_FIRMWARE = C_CONSOLE, C_07_01, C_16_01, C_11_03, C_0A_08, C_11_01, C_REPORT, C_FEATURES_ON_2,
    C_COUNT
};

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

void ns2_begin(link_t *l, uint16_t pid, int sync)
{
    l->le_s.ns2 = 1;
    l->le_s.ns2_sync = sync;
    l->le_s.ns2_light = -1;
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
    case C_FEATURES_SET: case C_FEATURES_ON:
        d[0] = l->pid == PID_PRO ? 0x27 : 0x37; /* what the Switch 2 itself asks for */
        command(h, l, 0x0C, i == C_FEATURES_SET ? 0x02 : 0x04, d, 4);
        return 1;
    case C_LEDS:
        send_lights(h, l);
        return 1;
    case C_LEDS_STEADY:                         /* they go on blinking otherwise */
        command(h, l, 0x09, 0x08, d, 4);
        return 1;
    /* What the console sends besides, as observed; mostly of unknown use. */
    case C_FIRMWARE:
        command(h, l, 0x10, 0x01, NULL, 0);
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
        static const uint8_t v[20] = { 0x01, 0x59, 0x09, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x35, 0x00, 0x46 };
        command(h, l, 0x0A, 0x08, v, 20);
        return 1;
    }
    case C_11_01:
        command(h, l, 0x11, 0x01, NULL, 0);
        return 1;
    case C_REPORT:
        d[0] = own_report(l);
        command(h, l, 0x03, 0x0A, d, 4);
        return 1;
    case C_FEATURES_ON_2:
        d[0] = l->pid == PID_PRO ? 0x27 : 0x37;
        command(h, l, 0x0C, 0x04, d, 4);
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

/* The characteristics that are turned on, as indices of the arrays of le_link. */
enum { S_INPUT, S_OWN, S_REPLY, S_COUNT };

static uint16_t value_of(const le_link *e, int s)
{
    return s == S_INPUT ? e->ns2_input : s == S_OWN ? e->ns2_own : e->ns2_reply;
}

static void turn_on(host_t *h, link_t *l, int s)
{
    le_link *e = &l->le_s;

    /* 1: notifications, 2: indications, whichever it has. */
    write_handle(h, l, e->ns2_switch[s], (e->ns2_props[s] & 0x30) == 0x20 ? 2 : 1);
}

static void read_handle(host_t *h, link_t *l, uint16_t handle)
{
    uint8_t q[3] = { 0x0A };

    put16(q + 1, handle);
    le_att_send(h, l, q, 3);
}

static void next_command(host_t *h, link_t *l, long now);

static void go(host_t *h, link_t *l, int state)
{
    le_link *e = &l->le_s;
    uint8_t q[7];

    e->ns2_state = state;
    switch (state) {
    case N_MTU:
        q[0] = 0x02;
        put16(q + 1, NS2_MTU);
        le_att_send(h, l, q, 3);
        break;
    case N_CHARS:                       /* read by type: characteristic declarations */
        q[0] = 0x08;
        put16(q + 1, e->cursor);
        put16(q + 3, 0xFFFF);
        put16(q + 5, 0x2803);
        le_att_send(h, l, q, 7);
        break;
    case N_DESCS:                       /* find information: what follows a value */
        q[0] = 0x04;
        put16(q + 1, e->cursor);
        put16(q + 3, value_of(e, e->ns2_desc) + 6);
        le_att_send(h, l, q, 5);
        break;
    case N_GATE:
        write_handle(h, l, H_GATE, 1);
        break;
    case N_REPLY_ON:
        turn_on(h, l, S_REPLY);
        break;
    case N_RATE:                        /* a descriptor the console writes before the next one */
        if (e->ns2_rate[S_INPUT]) write_handle(h, l, e->ns2_rate[S_INPUT], 0x85);
        else go(h, l, N_INPUT_ON);
        break;
    case N_INPUT_ON:
        turn_on(h, l, S_INPUT);
        break;
    case N_COMMANDS:
        next_command(h, l, now_ms());
        break;
    case N_CHECK_SWITCH:
        read_handle(h, l, e->ns2_switch[S_INPUT]);
        break;
    case N_CHECK_READ:
        read_handle(h, l, e->ns2_input);
        break;
    case N_OWN_RATE:
        if (e->ns2_rate[S_OWN]) write_handle(h, l, e->ns2_rate[S_OWN], 0x85);
        else go(h, l, N_OWN_ON);
        break;
    case N_OWN_ON:
        turn_on(h, l, S_OWN);
        break;
    case N_POLL:
        read_handle(h, l, e->ns2_poll);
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
    l->le_s.ns2_t = now_ms();
    go(h, l, N_DONE);
    link_ready(h, l);
}

static void next_command(host_t *h, link_t *l, long now)
{
    le_link *e = &l->le_s;
    int end = e->ns2_console ? C_COUNT : C_CONSOLE;

    if (e->ns2_console && l->announced) {       /* it was only slow */
        go(h, l, N_DONE);
        return;
    }
    e->ns2_tries = 0;
    e->ns2_t = now;
    while (e->ns2_cmd < end && !start_command(h, l, e->ns2_cmd)) e->ns2_cmd++;
    if (e->ns2_cmd < end) e->ns2_sent++;
    else if (e->ns2_console) go(h, l, N_OWN_RATE);
    else finished(h, l);
}

static void chars_found(host_t *h, link_t *l)
{
    le_link *e = &l->le_s;
    int s;

    if (!e->ns2_input || !e->ns2_command || !e->ns2_reply)
        log_show("%s: not every channel found, using the usual ones", pad_label(l));
    if (!e->ns2_input) e->ns2_input = H_INPUT;
    if (!e->ns2_command) e->ns2_command = H_COMMAND;
    if (!e->ns2_reply) e->ns2_reply = H_REPLY;
    if (!e->ns2_own) e->ns2_own = H_OWN;
    for (s = 0; s < S_COUNT; s++) e->ns2_switch[s] = (uint16_t)(value_of(e, s) + 1);
    e->ns2_desc = 0;
    e->cursor = (uint16_t)(value_of(e, 0) + 1);
    go(h, l, N_DESCS);
}

/* The descriptors that follow a characteristic's value: where it is turned on
 * is one of them, and not always the first. */
static void descs_found(host_t *h, link_t *l, const uint8_t *d, int n, int err)
{
    static const uint8_t rate[16] = { 0xcb, 0x6e, 0x48, 0x80, 0xdf, 0x95, 0x57, 0x95,
                                      0xee, 0x4d, 0x24, 0x5a, 0x10, 0x55, 0x9d, 0x67 };
    le_link *e = &l->le_s;
    int s = e->ns2_desc, size = !err && n >= 2 && d[1] == 2 ? 18 : 4, over = err || n < 2 + size, i;

    for (i = 2; !over && i + size <= n; i += size) {
        uint16_t handle = (uint16_t)le16(d + i);
        e->cursor = (uint16_t)(handle + 1);
        if (size == 18) {
            if (memcmp(d + i + 2, rate, 16) == 0) e->ns2_rate[s] = handle;
        } else if (le16(d + i + 2) == 0x2902) {
            e->ns2_switch[s] = handle;
        } else if (le16(d + i + 2) == 0x2803 || le16(d + i + 2) == 0x2800) {
            over = 1;                           /* the next characteristic or service */
        }
    }
    if (!over && e->cursor <= value_of(e, s) + 6) {
        go(h, l, N_DESCS);
        return;
    }
    if (++e->ns2_desc < S_COUNT) {
        e->cursor = (uint16_t)(value_of(e, e->ns2_desc) + 1);
        go(h, l, N_DESCS);
        return;
    }
    log_show("%s: input %#x switch %#x, own %#x switch %#x, replies %#x switch %#x, MTU %u", pad_label(l),
             e->ns2_input, e->ns2_switch[S_INPUT], e->ns2_own, e->ns2_switch[S_OWN],
             e->ns2_reply, e->ns2_switch[S_REPLY], e->mtu);
    go(h, l, N_GATE);
}

/* Reads a report that came as `d`, from the characteristic `handle`. */
static void report(host_t *h, link_t *l, uint16_t handle, const uint8_t *d, int n)
{
    uint8_t rep[80];

    if (n > (int)sizeof rep - 1) n = (int)sizeof rep - 1;
    rep[0] = handle == l->le_s.ns2_input ? 0x05 : own_report(l);
    memcpy(rep + 1, d, (size_t)n);
    link_input(h, l, rep, n + 1);
}

/* The value of the input characteristic, asked for because it is not sent. It
 * is used only if it is alive: a counter that moves, and a stick that is not
 * at zero, where none ever rests. */
static void polled(host_t *h, link_t *l, const uint8_t *d, int n)
{
    static const uint8_t zero[3];
    le_link *e = &l->le_s;
    int stick = e->ns2_poll == e->ns2_input ? (l->pid == 0x2066 ? 13 : 10) : 5;

    e->ns2_read_len = n;
    if (n >= NS2_CONTROLS && memcmp(d + stick, zero, 3) != 0) {
        if (!e->ns2_alive && d[0] != e->ns2_count && e->ns2_polls > 0) {
            e->ns2_alive = 1;
            log_show("%s: sends no input, so it is read from it instead", pad_label(l));
        }
        e->ns2_count = d[0];
        if (e->ns2_alive) report(h, l, e->ns2_poll, d, n);
    }
    e->ns2_polls++;
    if (l->used && !l->disconnecting) go(h, l, N_POLL);
}

/* The answer to our pending request. */
void ns2_response(host_t *h, link_t *l, const uint8_t *d, int n)
{
    le_link *e = &l->le_s;
    int err = d[0] == 0x01 && n >= 5 && d[1] == e->req[0];
    int i;

    if (!err && d[0] != e->req[0] + 1) return;
    e->req_len = 0;
    /* The end of a list is an error too. */
    if (err && e->ns2_state != N_CHARS && e->ns2_state != N_DESCS)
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
            if (memcmp(uuid, uuid_command, 16) == 0) {
                e->ns2_command = value;
            } else if (memcmp(uuid, uuid_input, 16) == 0) {
                e->ns2_input = value;
                e->ns2_props[S_INPUT] = d[i + 2];
            } else if (memcmp(uuid, uuid_own[own_report(l) - 0x07], 16) == 0) {
                e->ns2_own = value;
                e->ns2_props[S_OWN] = d[i + 2];
            } else if (memcmp(uuid, uuid_reply, 16) == 0) {
                e->ns2_reply = value;
                e->ns2_props[S_REPLY] = d[i + 2];
            }
        }
        if (e->ns2_input && e->ns2_command && e->ns2_reply) chars_found(h, l);
        else go(h, l, N_CHARS);
        break;
    case N_DESCS:
        descs_found(h, l, d, n, err);
        break;
    case N_GATE:                                /* fine if refused, like the next ones */
        go(h, l, N_REPLY_ON);
        break;
    case N_REPLY_ON:
        go(h, l, N_RATE);
        break;
    case N_RATE:
        go(h, l, N_INPUT_ON);
        break;
    case N_INPUT_ON:
        e->ns2_cmd = 0;
        go(h, l, N_COMMANDS);
        break;
    case N_CHECK_SWITCH:
        e->ns2_switch_is = err ? -(int)d[4] : n >= 2 ? d[1] : 0;
        go(h, l, N_CHECK_READ);
        break;
    case N_CHECK_READ:
        e->ns2_read_len = err ? -(int)d[4] : n - 1;
        log_show("%s: its switch reads %d, its input %d bytes. Starting it as the Switch 2 does", pad_label(l),
                 e->ns2_switch_is, e->ns2_read_len);
        e->ns2_console = 1;
        e->ns2_cmd = C_CONSOLE;
        go(h, l, N_COMMANDS);
        break;
    case N_OWN_RATE:
        go(h, l, N_OWN_ON);
        break;
    case N_OWN_ON:
        e->ns2_t = now_ms();
        go(h, l, N_DONE);
        break;
    case N_POLL:
        if (err) e->ns2_read_len = -(int)d[4];  /* ns2_step() goes on to the next way */
        else polled(h, l, d + 1, n - 1);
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
    if (e->ns2_state != N_COMMANDS || n < 8 || d[0] != e->ns2_wait[0] || d[3] != e->ns2_wait[1]) return;

    if (i == C_FIRMWARE && d[1] == 0x01 && n >= 11)
        log_show("%s: its firmware is %u.%u.%u", pad_label(l), d[8], d[9], d[10]);
    if (i <= C_CAL_FACTORY_2) {                 /* length, 3 unused, address, data */
        int user = i == C_CAL_USER_1 || i == C_CAL_USER_2;
        const uint8_t *cal = d + 16;
        if (n < 16 + 9) {
            log_line("le pad %s: short calibration", addr_str(l->addr));
        } else if (le16(d + 12) != (cal_addr[i] & 0xFFFF)) {
            return;                             /* a late answer to another read */
        } else if (!user) {
            ns2_calibration(l->pctx.bytes, i > C_CAL_FACTORY_1, cal, 0);
        } else if (n >= 16 + 11 && cal[0] == 0xB2 && cal[1] == 0xA1) {
            ns2_calibration(l->pctx.bytes, i > C_CAL_FACTORY_1, cal + 2, 1);
        }
    } else if (d[1] != 0x01) {
        log_show("%s: command %#04x/%#04x refused", pad_label(l), d[0], d[3]);
    } else if (i == C_PAIR_DONE) {
        log_show("%s: paired with this PS5", pad_label(l));
    }
    e->ns2_cmd++;
    next_command(h, l, now_ms());
}

void ns2_notification(host_t *h, link_t *l, uint16_t handle, const uint8_t *d, int n)
{
    le_link *e = &l->le_s;

    if (handle == e->ns2_reply) {
        on_reply(h, l, d, n);
    } else if ((handle == e->ns2_input || handle == e->ns2_own) && n > 0) {
        e->ns2_reports++;
        if (e->ns2_state == N_POLL) {           /* it sends after all */
            e->req_len = 0;
            go(h, l, N_DONE);
        }
        /* Not before its calibration is known. */
        if (e->ns2_state == N_COMMANDS) e->ns2_last = e->ns2_cmd;
        if (l->ready) report(h, l, handle, d, n);
    } else if (!e->ns2_odd) {
        e->ns2_odd = handle;
        log_show("%s: %d bytes from handle %#x, not expected", pad_label(l), n, handle);
    }
}

/* A report is longer than an LE packet may be, and then comes in pieces. Any
 * of them can go to the system's driver, which reads the same pipe, and the
 * report would be lost with it. The first piece has all the controls: it is
 * read alone, and the others are let go. */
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

    e->ns2_t = now;
    switch (e->ns2_mutes++) {
    case 0:
        log_show("%s: silent (%d answers to %d commands, %d reports, the last at %d)", pad_label(l),
                 e->ns2_answers, e->ns2_sent, e->ns2_reports, e->ns2_last);
        go(h, l, N_CHECK_SWITCH);               /* then as the console does */
        break;
    case 1:
    case 2:
        e->ns2_poll = e->ns2_mutes == 2 ? e->ns2_input : e->ns2_own;
        e->ns2_polls = 0;
        go(h, l, N_POLL);
        break;
    case 3:
        log_show("%s: NO INPUT: answers %d/%d, reports %d (%d in pieces, last %d), switch %d, read %d, other %#x",
                 pad_label(l), e->ns2_answers, e->ns2_sent, e->ns2_reports, e->ns2_early, e->ns2_last,
                 e->ns2_switch_is, e->ns2_read_len, e->ns2_odd);
        break;
    default:
        break;
    }
}

void ns2_step(host_t *h, link_t *l, long now)
{
    le_link *e = &l->le_s;

    if (e->ns2_state == N_START) {
        e->mtu = 23;
        go(h, l, N_MTU);
    } else if (e->ns2_state == N_COMMANDS) {
        /* If it has answered none so far, the rest are not waited for. */
        int deaf = !e->ns2_answers && e->ns2_sent > 1;

        if (now - e->ns2_t < (deaf ? T_NS2_DEAF : T_NS2_CMD)) return;
        if (!deaf && ++e->ns2_tries < (e->ns2_console ? 2 : NS2_TRIES)) {
            e->ns2_t = now;                     /* it or its answer went astray */
            start_command(h, l, e->ns2_cmd);
            return;
        }
        /* None of them is vital: without its calibration or its pairing the
         * pad still plays. */
        if (!deaf)
            log_show("%s: no answer to command %#04x/%#04x, going on without it",
                     pad_label(l), e->ns2_wait[0], e->ns2_wait[1]);
        e->ns2_cmd++;
        next_command(h, l, now);
    } else if (e->ns2_state == N_POLL) {
        if (e->ns2_light != l->out.player) send_lights(h, l);
        if (!e->ns2_alive && now - e->ns2_t > T_NS2_POLL) {
            e->req_len = 0;                     /* not a way either */
            go(h, l, N_DONE);
            mute(h, l, now);
        } else if (e->req_len && now - e->t_req > T_NS2_REREAD) {
            le_att_send(h, l, e->req, e->req_len);
        }
    } else if (e->ns2_state == N_DONE) {
        if (e->ns2_light != l->out.player) send_lights(h, l);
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

    return (l->le_s.ns2_state == N_DONE || l->le_s.ns2_state == N_POLL) && command(h, l, 0x06, 0x02, zero, 12);
}
