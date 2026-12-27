#include "profiles.h"
#include "crc32.h"
#include "log.h"
#include "util.h"

#include <string.h>

/* Trigger travel past which L2/R2 also count as pressed buttons. */
#define TRIGGER_PRESS 0x20

/* ---- shared helpers ------------------------------------------------------ */

/* A hat switch: 0 north, clockwise to 7 north-west; anything else is centred. */
static uint32_t hat_buttons(unsigned hat)
{
    static const uint32_t dirs[8] = {
        PAD_UP, PAD_UP | PAD_RIGHT, PAD_RIGHT, PAD_DOWN | PAD_RIGHT,
        PAD_DOWN, PAD_DOWN | PAD_LEFT, PAD_LEFT, PAD_UP | PAD_LEFT,
    };
    return hat < 8 ? dirs[hat] : 0;
}

static uint32_t trigger_buttons(uint8_t l2, uint8_t r2)
{
    return (l2 > TRIGGER_PRESS ? PAD_L2 : 0) | (r2 > TRIGGER_PRESS ? PAD_R2 : 0);
}

/* The three button bytes DualShock 4 and DualSense share:
 *   b0: hat (low nibble), square, cross, circle, triangle
 *   b1: L1, R1, L2, R2, share/create, options, L3, R3
 *   b2: PS, touchpad click, (DualSense) mute */
static uint32_t sony_buttons(const uint8_t *b)
{
    static const uint32_t b0[4] = { PAD_SQUARE, PAD_CROSS, PAD_CIRCLE, PAD_TRIANGLE };
    static const uint32_t b1[8] = { PAD_L1, PAD_R1, PAD_L2, PAD_R2,
                                    PAD_CREATE, PAD_OPTIONS, PAD_L3, PAD_R3 };
    uint32_t out = hat_buttons(b[0] & 0x0F);
    int i;

    for (i = 0; i < 4; i++) if (b[0] & (0x10 << i)) out |= b0[i];
    for (i = 0; i < 8; i++) if (b[1] & (1 << i)) out |= b1[i];
    if (b[2] & 0x01) out |= PAD_PS;
    if (b[2] & 0x02) out |= PAD_TOUCHPAD;
    return out;
}

/* A touch point: contact byte (bit 7 set = no finger), then 12-bit x and y
 * packed in three bytes. */
static void sony_touch(const uint8_t *p, pad_state *st, int i)
{
    st->touch[i].down = !(p[0] & 0x80);
    st->touch[i].x = (uint16_t)(p[1] | (p[2] & 0x0F) << 8);
    st->touch[i].y = (uint16_t)(p[2] >> 4 | p[3] << 4);
}

static void read_motion(const uint8_t *gyro, const uint8_t *accel, pad_state *st)
{
    int i;

    for (i = 0; i < 3; i++) {
        st->gyro[i] = les16(gyro + 2 * i);
        st->accel[i] = les16(accel + 2 * i);
    }
    st->has_motion = 1;
}

static void sony_basic(const uint8_t *sticks, const uint8_t *buttons,
                       uint8_t l2, uint8_t r2, pad_state *st)
{
    st->lx = sticks[0];
    st->ly = sticks[1];
    st->rx = sticks[2];
    st->ry = sticks[3];
    st->l2 = l2;
    st->r2 = r2;
    st->buttons = sony_buttons(buttons) | trigger_buttons(l2, r2);
}

/* ---- DualShock 4 ----------------------------------------------------------
 *
 * Over Bluetooth it starts with the short report 0x01 and moves to the full
 * report 0x11 once it receives an output report 0x11.
 *
 *   0x01: [1..4] sticks  [5..7] buttons  [8] L2  [9] R2
 *   0x11: [1..2] flags   [3..6] sticks   [7..9] buttons  [10] L2  [11] R2
 *         [15..20] gyro  [21..26] accel  [32] battery (low nibble level,
 *         bit 4 cable)   [35] touch report count, [36] first touch report:
 *         timestamp, then two 4-byte points
 */

static const uint16_t ds4_ids[][2] = {
    { 0x054C, 0x05C4 },     /* DualShock 4 v1 */
    { 0x054C, 0x09CC },     /* DualShock 4 v2 */
    { 0x0F0D, 0x00F6 },     /* Hori Onyx */
    { 0x1532, 0x1009 },     /* Razer Raiju Ultimate */
    { 0x1532, 0x100A },     /* Razer Raiju Tournament */
    { 0x2E95, 0x7725 },     /* SCUF Vantage 2 */
    { 0x0F0D, 0x0123 },     /* HORI Wireless Controller Light (Bluetooth only) */
};

static int ds4_parse(void *ctx, const uint8_t *r, int n, pad_state *st)
{
    (void)ctx;
    if (r[0] == 0x01 && n >= 10) {
        sony_basic(r + 1, r + 5, r[8], r[9], st);
        return PARSE_OK;
    }
    if (r[0] != 0x11 || n < 36) return PARSE_NONE;

    sony_basic(r + 3, r + 7, r[10], r[11], st);
    read_motion(r + 15, r + 21, st);

    {
        unsigned level = r[32] & 0x0F, cable = (r[32] >> 4) & 1;
        unsigned full = cable ? 11 : 8;     /* cable reports up to 11 */
        if (level > full) level = full;
        st->battery_pct = (uint8_t)(level * 100 / full);
        st->charging = (uint8_t)(cable && level < full);
        st->has_battery = 1;
    }
    if (n >= 45 && r[35] > 0) {
        sony_touch(r + 37, st, 0);
        sony_touch(r + 41, st, 1);
        st->has_touch = 1;
    }
    return PARSE_FULL;
}

/* Output report 0x11: 73 bytes after the id, then the CRC.
 *   [1] 0xC0 | report interval  [2] 0x20  [3] 0xF3 (rumble, light bar)
 *   [4] 0x04  [6] weak motor  [7] strong motor  [8..10] light bar RGB */
static int ds4_output(void *ctx, const pad_output *o, uint8_t *b, int max)
{
    const int len = 1 + 73 + 4;

    (void)ctx;
    if (max < len) return 0;
    memset(b, 0, (size_t)len);
    b[0] = 0x11;
    b[1] = 0xC0 | 0x08;                 /* 0x08: 125 Hz input reports */
    b[2] = 0x20;
    b[3] = 0xF3;
    b[4] = 0x04;
    b[6] = o->weak;
    b[7] = o->strong;
    b[8] = o->r;
    b[9] = o->g;
    b[10] = o->b;
    crc32_seal_output(b, len);
    return len;
}

/* Waking a Sony pad up is just sending it an output report. */
static int ds4_init(void *ctx, int step, const pad_output *o, uint8_t *b, int max)
{
    return step == 0 ? ds4_output(ctx, o, b, max) : 0;
}

/* ---- DualSense --------------------------------------------------------------
 *
 * Same idea: short report 0x01 until an output report 0x31 arrives.
 *
 *   0x01: [1..4] sticks  [5..8] buttons  [9] L2  [10] R2
 *   0x31: [2..5] sticks  [6] L2  [7] R2  [9..12] buttons
 *         [17..22] gyro  [23..28] accel  [34..41] two touch points
 *         [54] battery: low nibble level 0..10, high nibble 1 charging,
 *         2 full
 */

static const uint16_t ds5_ids[][2] = {
    { 0x054C, 0x0CE6 },     /* DualSense */
    { 0x054C, 0x0DF2 },     /* DualSense Edge */
};

static int ds5_parse(void *ctx, const uint8_t *r, int n, pad_state *st)
{
    (void)ctx;
    if (r[0] == 0x01 && n >= 11) {
        sony_basic(r + 1, r + 5, r[9], r[10], st);
        return PARSE_OK;
    }
    if (r[0] != 0x31 || n < 55) return PARSE_NONE;

    sony_basic(r + 2, r + 9, r[6], r[7], st);
    read_motion(r + 17, r + 23, st);
    sony_touch(r + 34, st, 0);
    sony_touch(r + 38, st, 1);
    st->has_touch = 1;

    {
        unsigned level = r[54] & 0x0F, status = r[54] >> 4;
        unsigned pct = level * 10 + 5;
        st->battery_pct = (uint8_t)(pct > 100 ? 100 : pct);
        st->charging = (uint8_t)(status == 1);
        st->has_battery = 1;
    }
    return PARSE_FULL;
}

/* Output report 0x31: 73 bytes after the id, then the CRC.
 *   [1] 0x02 (tag)  [2] valid flags 0: rumble  [3] valid flags 1: lights
 *   [4] weak motor  [5] strong motor  [40] valid flags 2
 *   [43] light bar setup  [44] LED brightness  [45] player LEDs
 *   [46..48] light bar RGB */
static int ds5_output(void *ctx, const pad_output *o, uint8_t *b, int max)
{
    static const uint8_t player_leds[5] = { 0x00, 0x04, 0x0A, 0x15, 0x1B };
    const int len = 1 + 73 + 4;

    (void)ctx;
    if (max < len) return 0;
    memset(b, 0, (size_t)len);
    b[0] = 0x31;
    b[1] = 0x02;
    b[2] = 0x03;
    b[3] = 0x54;
    b[4] = o->weak;
    b[5] = o->strong;
    b[40] = 0x03;
    b[43] = 0x02;
    b[44] = 0x02;
    b[45] = 0x20 | player_leds[o->player < 5 ? o->player : 4];  /* 0x20: no fade-in */
    b[46] = o->r;
    b[47] = o->g;
    b[48] = o->b;
    crc32_seal_output(b, len);
    return len;
}

static int ds5_init(void *ctx, int step, const pad_output *o, uint8_t *b, int max)
{
    return step == 0 ? ds5_output(ctx, o, b, max) : 0;
}

/* ---- Xbox One / Series ------------------------------------------------------
 *
 * The same reports over Bluetooth Classic (older firmware) and Bluetooth LE
 * (HID over GATT, current firmware), as documented publicly:
 *
 *   0x01: [1..8] sticks, 16-bit each  [9..12] triggers, 10-bit each
 *         [13] hat, 1 north .. 8 north-west, 0 centred
 *         16 bytes (first Xbox One S firmware):
 *           [14] A B X Y LB RB View Menu  [15] L3 R3
 *         17 bytes and more:
 *           [14] A B - X Y - LB RB  [15] - - View Menu Xbox L3 R3
 *           [16] bit 0: Share on Series controllers, View on older ones
 *   0x02: [1] bit 0 Xbox button (first firmware)
 *   0x04: [1] battery: bits 0-1 level, bits 2-3 power mode, bit 4 charging
 *
 * View is the "select" of Xbox games: it becomes the touchpad click, which
 * plays that part in PlayStation games. Share becomes Create.
 */

static const uint16_t xbox_ids[][2] = {
    { 0x045E, 0x02E0 },     /* Xbox One S (Bluetooth Classic) */
    { 0x045E, 0x02FD },     /* Xbox One S (Bluetooth Classic) */
    { 0x045E, 0x0B00 },     /* Elite Series 2 (Bluetooth Classic) */
    { 0x045E, 0x0B05 },     /* Elite Series 2 (Bluetooth Classic) */
    { 0x045E, 0x0B0A },     /* Adaptive Controller (Bluetooth Classic) */
    { 0x045E, 0x0B13 },     /* Xbox Series X|S (Bluetooth LE) */
    { 0x045E, 0x0B20 },     /* Xbox One S, current firmware (Bluetooth LE) */
    { 0x045E, 0x0B21 },     /* Adaptive Controller (Bluetooth LE) */
    { 0x045E, 0x0B22 },     /* Elite Series 2 (Bluetooth LE) */
};

typedef struct {
    int has_share;
} xbox_ctx;

static void xbox_setup(void *ctx, uint16_t vid, uint16_t pid)
{
    xbox_ctx *c = ctx;

    c->has_share = vid == 0x045E && (pid == 0x0B12 || pid == 0x0B13);
}

static int xbox_parse(void *ctx, const uint8_t *r, int n, pad_state *st)
{
    const xbox_ctx *c = ctx;
    uint32_t b = 0;
    unsigned hat;

    if (r[0] == 0x02 && n >= 2) {
        st->buttons = (st->buttons & ~(uint32_t)PAD_PS) | (r[1] & 1 ? PAD_PS : 0);
        return PARSE_OK;
    }
    if (r[0] == 0x04 && n >= 2) {
        st->battery_pct = (uint8_t)((r[1] & 3) * 100 / 3);
        st->charging = (uint8_t)((r[1] >> 4) & 1);
        st->has_battery = 1;
        return PARSE_OK;
    }
    if (r[0] != 0x01 || n < 16) return PARSE_NONE;

    st->lx = (uint8_t)(le16(r + 1) >> 8);
    st->ly = (uint8_t)(le16(r + 3) >> 8);
    st->rx = (uint8_t)(le16(r + 5) >> 8);
    st->ry = (uint8_t)(le16(r + 7) >> 8);
    st->l2 = (uint8_t)((le16(r + 9) & 0x3FF) >> 2);
    st->r2 = (uint8_t)((le16(r + 11) & 0x3FF) >> 2);

    hat = r[13];
    b |= hat >= 1 && hat <= 8 ? hat_buttons(hat - 1) : 0;

    if (n > 16) {
        if (r[14] & 0x01) b |= PAD_CROSS;
        if (r[14] & 0x02) b |= PAD_CIRCLE;
        if (r[14] & 0x08) b |= PAD_SQUARE;
        if (r[14] & 0x10) b |= PAD_TRIANGLE;
        if (r[14] & 0x40) b |= PAD_L1;
        if (r[14] & 0x80) b |= PAD_R1;
        if (r[15] & 0x04) b |= PAD_TOUCHPAD;    /* View */
        if (r[15] & 0x08) b |= PAD_OPTIONS;     /* Menu */
        if (r[15] & 0x10) b |= PAD_PS;          /* Xbox */
        if (r[15] & 0x20) b |= PAD_L3;
        if (r[15] & 0x40) b |= PAD_R3;
        if (r[16] & 0x01) b |= c && c->has_share ? PAD_CREATE : PAD_TOUCHPAD;
    } else {
        if (r[14] & 0x01) b |= PAD_CROSS;
        if (r[14] & 0x02) b |= PAD_CIRCLE;
        if (r[14] & 0x04) b |= PAD_SQUARE;
        if (r[14] & 0x08) b |= PAD_TRIANGLE;
        if (r[14] & 0x10) b |= PAD_L1;
        if (r[14] & 0x20) b |= PAD_R1;
        if (r[14] & 0x40) b |= PAD_TOUCHPAD;    /* View */
        if (r[14] & 0x80) b |= PAD_OPTIONS;     /* Menu */
        if (r[15] & 0x01) b |= PAD_L3;
        if (r[15] & 0x02) b |= PAD_R3;
        b |= st->buttons & PAD_PS;              /* comes in report 0x02 */
    }
    st->buttons = b | trigger_buttons(st->l2, st->r2);
    return PARSE_OK;
}

/* Output report 0x03, as sent over Bluetooth: all four motors
 * enabled, trigger motors, main motors (0..100), on for 2.55 s, no delay,
 * repeated 235 times: in effect until the next report. */
static int xbox_output(void *ctx, const pad_output *o, uint8_t *b, int max)
{
    (void)ctx;
    if (max < 9) return 0;
    b[0] = 0x03;
    b[1] = 0x0F;
    b[2] = 0;
    b[3] = 0;
    b[4] = (uint8_t)(o->strong * 100 / 255);
    b[5] = (uint8_t)(o->weak * 100 / 255);
    b[6] = 0xFF;
    b[7] = 0x00;
    b[8] = 0xEB;
    return 9;
}

/* ---- Nintendo Switch Pro Controller and compatibles -------------------------
 *
 * Starts in a simple HID mode (report 0x3F) and moves to the standard full
 * report 0x30 when asked with subcommands in output report 0x01:
 *
 *   0x01: [1] packet counter (low nibble)  [2..9] rumble data
 *         [10] subcommand id  [11..] subcommand arguments
 *
 *   0x30: [1] timer  [2] battery (high nibble) and connection
 *         [3] right buttons: Y X B A SR SL R ZR
 *         [4] shared: - + RS LS Home Capture
 *         [5] left buttons: down up right left SR SL L ZL
 *         [6..8] left stick, [9..11] right stick: two 12-bit values each
 *         [13..48] three IMU samples: accel xyz, gyro xyz, 16-bit each
 *
 *   0x3F: [1] B A Y X L R ZL ZR  [2] - + LS RS Home Capture  [3] hat
 *         [4..11] sticks, 16-bit each
 *
 * Buttons are placed by position, as on the PlayStation: B (bottom) is
 * cross, A (right) circle, Y (left) square, X (top) triangle.
 */

static const uint16_t switch_ids[][2] = {
    { 0x057E, 0x2009 },     /* Switch Pro Controller, and pads emulating it */
    { 0x057E, 0x2017 },     /* SNES Online */
    { 0x057E, 0x2019 },     /* N64 Online */
    { 0x057E, 0x201A },     /* Mega Drive Online */
    { 0x057E, 0x201E },     /* Mega Drive Online (second id) */
};

/* Sticks that do not rest at 2048 (clones, worn pads) drift in the console's
 * menus. The first SWITCH_CAL_N reports after connecting are taken as the
 * resting position, if the sticks were still (little spread) and not far from
 * the middle; then that offset is subtracted. Otherwise the middle is kept. */
#define SWITCH_CAL_N      16
#define SWITCH_CAL_SPREAD 120       /* raw units the samples may move and still count as still */
#define SWITCH_CAL_MAX    1000      /* ... and how far from 2048 the rest position may be */

typedef struct {
    uint16_t pid;                   /* AnyController: which of the ids above */
    uint8_t counter;
    uint8_t cal_n, cal_done;
    int16_t off[4];                 /* resting offset of lx, ly, rx, ry */
    int32_t sum[4];
    int16_t lo[4], hi[4];
} switch_ctx;

/* Stick travel from centre the raw values usually reach; factory
 * calibration (SPI flash) is not read yet. */
#define SWITCH_STICK_RANGE 1600

static uint8_t switch_axis(int v, int invert)
{
    int s = (v - 2048) * 127 / SWITCH_STICK_RANGE;

    if (invert) s = -s;
    s += 128;
    return (uint8_t)(s < 0 ? 0 : s > 255 ? 255 : s);
}

static void switch_sticks(switch_ctx *c, const uint8_t *l, const uint8_t *r, pad_state *st)
{
    int raw[4], i;

    raw[0] = l[0] | (l[1] & 0x0F) << 8;
    raw[1] = l[1] >> 4 | l[2] << 4;
    raw[2] = r[0] | (r[1] & 0x0F) << 8;
    raw[3] = r[1] >> 4 | r[2] << 4;

    if (!c->cal_done) {
        for (i = 0; i < 4; i++) {
            if (c->cal_n == 0) c->lo[i] = c->hi[i] = (int16_t)raw[i];
            if (raw[i] < c->lo[i]) c->lo[i] = (int16_t)raw[i];
            if (raw[i] > c->hi[i]) c->hi[i] = (int16_t)raw[i];
            c->sum[i] += raw[i];
        }
        if (++c->cal_n >= SWITCH_CAL_N) {
            for (i = 0; i < 4; i++) {
                int avg = c->sum[i] / SWITCH_CAL_N;
                int still = c->hi[i] - c->lo[i] <= SWITCH_CAL_SPREAD;
                int near = avg - 2048 <= SWITCH_CAL_MAX && 2048 - avg <= SWITCH_CAL_MAX;
                c->off[i] = (int16_t)(still && near ? avg - 2048 : 0);
            }
            c->cal_done = 1;
            log_line("switch pad: stick rest offsets %d %d %d %d", c->off[0], c->off[1], c->off[2], c->off[3]);
        }
    }
    st->lx = switch_axis(raw[0] - c->off[0], 0);
    st->ly = switch_axis(raw[1] - c->off[1], 1);    /* up is positive */
    st->rx = switch_axis(raw[2] - c->off[2], 0);
    st->ry = switch_axis(raw[3] - c->off[3], 1);
}

/* ---- the Nintendo Switch Online pads (AnyController) --------------------------
 *
 * Same full report, but each reuses the Pro Controller's button bits its own
 * way (as Linux's hid-nintendo lists them), and most have no sticks: what they
 * send there means nothing and is not used. */

static void switch_setup(void *ctx, uint16_t vid, uint16_t pid)
{
    (void)vid;
    ((switch_ctx *)ctx)->pid = pid;
}

static uint32_t switch_dpad(uint8_t left)
{
    uint32_t b = 0;

    if (left & 0x01) b |= PAD_DOWN;
    if (left & 0x02) b |= PAD_UP;
    if (left & 0x04) b |= PAD_RIGHT;
    if (left & 0x08) b |= PAD_LEFT;
    return b;
}

/* Pads with no Home button: - and + together are PS. */
static uint32_t select_start_is_ps(uint32_t b)
{
    const uint32_t both = PAD_CREATE | PAD_OPTIONS;

    return (b & both) == both ? (b & ~both) | PAD_PS : b;
}

static uint32_t snes_buttons(const uint8_t *r)
{
    uint32_t b = switch_dpad(r[5]);

    if (r[3] & 0x04) b |= PAD_CROSS;                /* B */
    if (r[3] & 0x08) b |= PAD_CIRCLE;               /* A */
    if (r[3] & 0x01) b |= PAD_SQUARE;               /* Y */
    if (r[3] & 0x02) b |= PAD_TRIANGLE;             /* X */
    if (r[5] & 0x40) b |= PAD_L1;
    if (r[3] & 0x40) b |= PAD_R1;
    if (r[5] & 0x80) b |= PAD_L2;
    if (r[3] & 0x80) b |= PAD_R2;
    if (r[4] & 0x01) b |= PAD_CREATE;               /* Select */
    if (r[4] & 0x02) b |= PAD_OPTIONS;              /* Start */
    return select_start_is_ps(b);
}

static uint32_t nes_buttons(const uint8_t *r)
{
    uint32_t b = switch_dpad(r[5]);

    if (r[3] & 0x08) b |= PAD_CROSS;                /* A */
    if (r[3] & 0x04) b |= PAD_SQUARE;               /* B, on its left */
    if (r[5] & 0x40) b |= PAD_L1;
    if (r[3] & 0x40) b |= PAD_R1;
    if (r[4] & 0x01) b |= PAD_CREATE;
    if (r[4] & 0x02) b |= PAD_OPTIONS;
    return select_start_is_ps(b);
}

static uint32_t megadrive_buttons(const uint8_t *r)
{
    uint32_t b = switch_dpad(r[5]);

    if (r[3] & 0x08) b |= PAD_SQUARE;               /* A */
    if (r[3] & 0x04) b |= PAD_CROSS;                /* B */
    if (r[3] & 0x40) b |= PAD_CIRCLE;               /* C */
    if (r[3] & 0x02) b |= PAD_L1;                   /* X */
    if (r[3] & 0x01) b |= PAD_TRIANGLE;             /* Y */
    if (r[5] & 0x40) b |= PAD_R1;                   /* Z */
    if (r[3] & 0x80) b |= PAD_CREATE;               /* Mode */
    if (r[4] & 0x02) b |= PAD_OPTIONS;              /* Start */
    if (r[4] & 0x10) b |= PAD_PS;
    if (r[4] & 0x20) b |= PAD_TOUCHPAD;
    return b;
}

/* The C buttons are the right stick, as games made for one expect. */
static uint32_t n64_buttons(const uint8_t *r, pad_state *st)
{
    uint32_t b = switch_dpad(r[5]);

    if (r[3] & 0x08) b |= PAD_CROSS;                /* A */
    if (r[3] & 0x04) b |= PAD_CIRCLE;               /* B */
    if (r[5] & 0x80) b |= PAD_L2;                   /* Z */
    if (r[4] & 0x08) b |= PAD_R2;                   /* ZR */
    if (r[5] & 0x40) b |= PAD_L1;
    if (r[3] & 0x40) b |= PAD_R1;
    if (r[4] & 0x02) b |= PAD_OPTIONS;              /* Start */
    if (r[4] & 0x10) b |= PAD_PS;
    if (r[4] & 0x20) b |= PAD_TOUCHPAD;
    st->rx = st->ry = 128;
    if (r[3] & 0x02) st->rx = 0;                    /* C left */
    if (r[4] & 0x01) st->rx = 255;                  /* C right */
    if (r[3] & 0x01) st->ry = 0;                    /* C up */
    if (r[3] & 0x80) st->ry = 255;                  /* C down */
    return b;
}

static void switch_battery(const uint8_t *r, pad_state *st)
{
    st->battery_pct = (uint8_t)((r[2] >> 5) * 25);  /* 0 empty .. 4 full */
    st->charging = (uint8_t)((r[2] >> 4) & 1);
    st->has_battery = 1;
}

/* Returns 0 if this pad is not one of them. */
static int online_parse(switch_ctx *c, const uint8_t *r, pad_state *st)
{
    uint32_t b;

    if (c->pid == 0x2019) {
        switch_sticks(c, r + 6, r + 6, st);
        b = n64_buttons(r, st);
    } else if (c->pid == 0x2017 || c->pid == 0x201A || c->pid == 0x201E) {
        b = c->pid == 0x2017 ? snes_buttons(r) : megadrive_buttons(r);
        st->lx = st->ly = st->rx = st->ry = 128;
    } else {
        return 0;
    }
    st->l2 = b & PAD_L2 ? 255 : 0;
    st->r2 = b & PAD_R2 ? 255 : 0;
    st->buttons = b;
    switch_battery(r, st);
    return 1;
}

static int switch_parse(void *ctx, const uint8_t *r, int n, pad_state *st)
{
    uint32_t b = 0;

    if (r[0] == 0x3F && n >= 12) {
        if (r[1] & 0x01) b |= PAD_CROSS;            /* B */
        if (r[1] & 0x02) b |= PAD_CIRCLE;           /* A */
        if (r[1] & 0x04) b |= PAD_SQUARE;           /* Y */
        if (r[1] & 0x08) b |= PAD_TRIANGLE;         /* X */
        if (r[1] & 0x10) b |= PAD_L1;
        if (r[1] & 0x20) b |= PAD_R1;
        if (r[1] & 0x40) b |= PAD_L2;
        if (r[1] & 0x80) b |= PAD_R2;
        if (r[2] & 0x01) b |= PAD_CREATE;
        if (r[2] & 0x02) b |= PAD_OPTIONS;
        if (r[2] & 0x04) b |= PAD_L3;
        if (r[2] & 0x08) b |= PAD_R3;
        if (r[2] & 0x10) b |= PAD_PS;
        if (r[2] & 0x20) b |= PAD_TOUCHPAD;         /* Capture */
        b |= hat_buttons(r[3]);
        st->lx = (uint8_t)(le16(r + 4) >> 8);
        st->ly = (uint8_t)(le16(r + 6) >> 8);
        st->rx = (uint8_t)(le16(r + 8) >> 8);
        st->ry = (uint8_t)(le16(r + 10) >> 8);
        st->l2 = b & PAD_L2 ? 255 : 0;
        st->r2 = b & PAD_R2 ? 255 : 0;
        st->buttons = b;
        return PARSE_OK;
    }
    if (r[0] != 0x30 || n < 12) return PARSE_NONE;
    if (online_parse(ctx, r, st)) return PARSE_FULL;

    if (r[3] & 0x01) b |= PAD_SQUARE;               /* Y */
    if (r[3] & 0x02) b |= PAD_TRIANGLE;             /* X */
    if (r[3] & 0x04) b |= PAD_CROSS;                /* B */
    if (r[3] & 0x08) b |= PAD_CIRCLE;               /* A */
    if (r[3] & 0x40) b |= PAD_R1;
    if (r[3] & 0x80) b |= PAD_R2;
    if (r[4] & 0x01) b |= PAD_CREATE;               /* - */
    if (r[4] & 0x02) b |= PAD_OPTIONS;              /* + */
    if (r[4] & 0x04) b |= PAD_R3;
    if (r[4] & 0x08) b |= PAD_L3;
    if (r[4] & 0x10) b |= PAD_PS;                   /* Home */
    if (r[4] & 0x20) b |= PAD_TOUCHPAD;             /* Capture */
    if (r[5] & 0x01) b |= PAD_DOWN;
    if (r[5] & 0x02) b |= PAD_UP;
    if (r[5] & 0x04) b |= PAD_RIGHT;
    if (r[5] & 0x08) b |= PAD_LEFT;
    if (r[5] & 0x40) b |= PAD_L1;
    if (r[5] & 0x80) b |= PAD_L2;
    switch_sticks(ctx, r + 6, r + 9, st);
    st->l2 = b & PAD_L2 ? 255 : 0;                  /* ZL/ZR are digital */
    st->r2 = b & PAD_R2 ? 255 : 0;
    st->buttons = b;

    {
        unsigned level = r[2] >> 5;                 /* 0 empty .. 4 full */
        st->battery_pct = (uint8_t)(level * 25);
        st->charging = (uint8_t)((r[2] >> 4) & 1);
        st->has_battery = 1;
    }
    if (n >= 25) {
        /* First IMU sample: accel then gyro, 16-bit each. */
        int i;
        for (i = 0; i < 3; i++) {
            st->accel[i] = les16(r + 13 + 2 * i);
            st->gyro[i] = les16(r + 19 + 2 * i);
        }
        st->has_motion = 1;
    }
    return PARSE_FULL;
}

/* An output report 0x01 carrying one subcommand, rumble neutral. */
static int switch_subcmd(switch_ctx *c, uint8_t id, const uint8_t *arg, int alen,
                         uint8_t *b, int max)
{
    static const uint8_t neutral[8] = { 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40 };

    if (max < 11 + alen) return 0;
    b[0] = 0x01;
    b[1] = c->counter++ & 0x0F;
    memcpy(b + 2, neutral, 8);
    b[10] = id;
    memcpy(b + 11, arg, (size_t)alen);
    return 11 + alen;
}

/* AnyController: no player yet (0) is shown with all four. */
static uint8_t switch_lights(int player)
{
    return player >= 1 && player <= 4 ? (uint8_t)(1u << (player - 1)) : 0x0F;
}

static int switch_init(void *ctx, int step, const pad_output *o, uint8_t *b, int max)
{
    static const uint8_t full_mode[1] = { 0x30 };
    static const uint8_t on[1] = { 0x01 };
    uint8_t leds[1];
    switch_ctx *c = ctx;

    switch (step) {
    case 0: return switch_subcmd(c, 0x03, full_mode, 1, b, max);   /* report mode */
    case 1: return switch_subcmd(c, 0x40, on, 1, b, max);          /* IMU on */
    case 2: return switch_subcmd(c, 0x48, on, 1, b, max);          /* vibration on */
    case 3:
        leds[0] = switch_lights(o->player);
        return switch_subcmd(c, 0x30, leds, 1, b, max);            /* player LEDs */
    default:
        return 0;
    }
}

/* ---- a single Joy-Con, held sideways ----------------------------------------
 *
 * The same subcommands and full report 0x30 as the Pro Controller, but only
 * its own side is filled in: the left one sends r[5] (down up right left SR
 * SL L ZL) and the stick at [6..8]; the right one r[3] (Y X B A SR SL R ZR)
 * and the stick at [9..11]. Held sideways with the rail up, its buttons and
 * stick turn a quarter: the left one anticlockwise, the right one clockwise
 * (as the Switch, Linux's hid-nintendo notes and Bluepad32 use them). */

static const uint16_t joycon_ids[][2] = {
    { 0x057E, 0x2006 },     /* Joy-Con (L), and the NES Online (L) */
    { 0x057E, 0x2007 },     /* Joy-Con (R), and the NES Online (R) */
};

typedef struct {
    switch_ctx sw;                  /* first: switch_init uses it */
    int right;
    int type;                       /* AnyController: what it says it is, 0 until it does */
} joycon_ctx;

static void joycon_setup(void *ctx, uint16_t vid, uint16_t pid)
{
    joycon_ctx *c = ctx;

    (void)vid;
    c->sw.pid = pid;
    c->right = pid == 0x2007;
}

#define JC_TYPE_NES_L 0x09
#define JC_TYPE_NES_R 0x0A

/* AnyController: its buttons as half of a pair, held upright. */
static void joycon_half(const joycon_ctx *c, const uint8_t *r, pad_state *st)
{
    uint32_t b = 0;
    uint8_t own = c->right ? r[3] : r[5];

    if (!c->right) {
        b = switch_dpad(r[5]);
        if (own & 0x40) b |= PAD_L1;
        if (own & 0x80) b |= PAD_L2;        /* ZL */
        if (r[4] & 0x01) b |= PAD_CREATE;   /* - */
        if (r[4] & 0x08) b |= PAD_L3;
        if (r[4] & 0x20) b |= PAD_TOUCHPAD; /* Capture */
    } else {
        if (own & 0x01) b |= PAD_SQUARE;    /* Y */
        if (own & 0x02) b |= PAD_TRIANGLE;  /* X */
        if (own & 0x04) b |= PAD_CROSS;     /* B */
        if (own & 0x08) b |= PAD_CIRCLE;    /* A */
        if (own & 0x40) b |= PAD_R1;
        if (own & 0x80) b |= PAD_R2;        /* ZR */
        if (r[4] & 0x02) b |= PAD_OPTIONS;  /* + */
        if (r[4] & 0x04) b |= PAD_R3;
        if (r[4] & 0x10) b |= PAD_PS;       /* Home */
    }
    st->joycon = c->right ? JOYCON_RIGHT : JOYCON_LEFT;
    st->half_buttons = b;
    st->half_rail = (own & 0x30) == 0x30;
}

static int joycon_parse(void *ctx, const uint8_t *r, int n, pad_state *st)
{
    joycon_ctx *c = ctx;
    pad_state t;
    uint32_t b = 0;
    uint8_t x, y_up;

    /* AnyController: the NES Online pads share the Joy-Cons' ids. The answer to
     * the device information question (see joycon_init) tells them apart. */
    if (r[0] == 0x21 && n >= 18 && r[14] == 0x02) c->type = r[17];
    if (r[0] != 0x30 || n < 12) return PARSE_NONE;
    if (c->type == JC_TYPE_NES_L || c->type == JC_TYPE_NES_R) {
        st->buttons = nes_buttons(r);
        st->lx = st->ly = st->rx = st->ry = 128;
        st->l2 = st->r2 = 0;
        st->joycon = 0;
        switch_battery(r, st);
        return PARSE_FULL;
    }
    joycon_half(c, r, st);
    memset(&t, 0, sizeof t);
    if (!c->right) {
        switch_sticks(&c->sw, r + 6, r + 6, &t);
        x = t.lx; y_up = t.ly;
        st->half_x = t.lx;
        st->half_y = t.ly;
        st->lx = y_up;                      /* stick down (on the pad) is right, held sideways */
        st->ly = (uint8_t)(255 - x);        /* stick right is up */
        if (r[5] & 0x08) b |= PAD_CROSS;    /* left arrow: bottom */
        if (r[5] & 0x01) b |= PAD_CIRCLE;   /* down: right */
        if (r[5] & 0x02) b |= PAD_SQUARE;   /* up: left */
        if (r[5] & 0x04) b |= PAD_TRIANGLE; /* right: top */
        if (r[5] & 0x20) b |= PAD_L1;       /* SL */
        if (r[5] & 0x10) b |= PAD_R1;       /* SR */
        if (r[5] & 0x40) b |= PAD_L2;       /* L */
        if (r[5] & 0x80) b |= PAD_R2;       /* ZL */
        if (r[4] & 0x01) b |= PAD_CREATE;   /* - */
        if (r[4] & 0x20) b |= PAD_OPTIONS;  /* Capture: the only other one */
        b = select_start_is_ps(b);          /* AnyController: it has no Home button */
        if (r[4] & 0x08) b |= PAD_L3;       /* stick press */
    } else {
        switch_sticks(&c->sw, r + 9, r + 9, &t);
        x = t.rx; y_up = t.ry;
        st->half_x = t.rx;
        st->half_y = t.ry;
        st->lx = (uint8_t)(255 - y_up);     /* stick up (on the pad) is right, held sideways */
        st->ly = x;                         /* stick left is up */
        if (r[3] & 0x08) b |= PAD_CROSS;    /* A: bottom */
        if (r[3] & 0x02) b |= PAD_CIRCLE;   /* X: right */
        if (r[3] & 0x04) b |= PAD_SQUARE;   /* B: left */
        if (r[3] & 0x01) b |= PAD_TRIANGLE; /* Y: top */
        if (r[3] & 0x20) b |= PAD_L1;       /* SL */
        if (r[3] & 0x10) b |= PAD_R1;       /* SR */
        if (r[3] & 0x40) b |= PAD_L2;       /* R */
        if (r[3] & 0x80) b |= PAD_R2;       /* ZR */
        if (r[4] & 0x02) b |= PAD_OPTIONS;  /* + */
        if (r[4] & 0x10) b |= PAD_PS;       /* Home */
        if (r[4] & 0x04) b |= PAD_L3;       /* stick press */
    }
    st->rx = st->ry = 128;
    st->l2 = b & PAD_L2 ? 255 : 0;
    st->r2 = b & PAD_R2 ? 255 : 0;
    st->buttons = b;
    {
        unsigned level = r[2] >> 5;
        st->battery_pct = (uint8_t)(level * 25);
        st->charging = (uint8_t)((r[2] >> 4) & 1);
        st->has_battery = 1;
    }
    return PARSE_FULL;
}

static int joycon_init(void *ctx, int step, const pad_output *o, uint8_t *b, int max)
{
    static const uint8_t none[1] = { 0 };
    switch_ctx *c = &((joycon_ctx *)ctx)->sw;

    /* AnyController: device information first, see joycon_parse(). */
    return step == 0 ? switch_subcmd(c, 0x02, none, 0, b, max) : switch_init(c, step - 1, o, b, max);
}

/* ---- Nintendo Switch 2 controllers (AnyController) ----------------------------
 *
 * Report 0x05, after the report id: [4..6] the same three button bytes as the
 * Switch 1 report 0x30 has at [3..5], plus C as 0x40 of the middle one,
 * [7] GR GL, [10..12] left stick, [13..15] right stick, [31..32] battery in mV.
 *
 * They are turned into that Switch 1 report, sticks calibrated, and read by the
 * parsers above, so the two generations behave the same, pairs included. How
 * they are connected and started: ns2.c. */

static const uint16_t ns2_joycon_ids[][2] = {
    { 0x057E, 0x2067 },     /* Joy-Con 2 (L) */
    { 0x057E, 0x2066 },     /* Joy-Con 2 (R) */
};
static const uint16_t ns2_pro_ids[][2] = {
    { 0x057E, 0x2069 },     /* Switch 2 Pro Controller */
};

typedef struct {
    joycon_ctx jc;                  /* first: joycon_parse and switch_parse use it */
    int joycon;
    uint8_t level;                  /* battery, 0 .. 4: only whole reports have it */
    struct { int16_t mid[2], up[2], down[2]; uint8_t set; } cal[2];
} ns2_ctx;
_Static_assert(sizeof(ns2_ctx) <= PROFILE_CTX_MAX, "PROFILE_CTX_MAX is too small");

static void ns2_setup(void *ctx, uint16_t vid, uint16_t pid)
{
    ns2_ctx *c = ctx;
    int s, a;

    (void)vid;
    c->joycon = pid != 0x2069;
    c->level = 4;
    c->jc.right = pid == 0x2066;
    c->jc.sw.pid = pid;
    for (s = 0; s < 2; s++)
        for (a = 0; a < 2; a++) {
            c->cal[s].mid[a] = 2048;
            c->cal[s].up[a] = c->cal[s].down[a] = 1500;
        }
}

static void ns2_pair12(const uint8_t *d, int v[2])
{
    v[0] = d[0] | (d[1] & 0x0F) << 8;
    v[1] = d[1] >> 4 | d[2] << 4;
}

void ns2_calibration(void *ctx, int stick, const uint8_t d[9], int user)
{
    ns2_ctx *c = ctx;
    int mid[2], up[2], down[2], a;

    if (c->cal[stick].set > user) return;       /* the user's came first */
    ns2_pair12(d, mid);
    ns2_pair12(d + 3, up);
    ns2_pair12(d + 6, down);
    for (a = 0; a < 2; a++)                     /* blank or garbage */
        if (mid[a] < 1000 || mid[a] > 3100 || up[a] < 500 || up[a] > 2500 || down[a] < 500 || down[a] > 2500) {
            log_line("switch 2 pad: no usable %s calibration for stick %d", user ? "user" : "factory", stick + 1);
            return;
        }
    for (a = 0; a < 2; a++) {
        c->cal[stick].mid[a] = (int16_t)mid[a];
        c->cal[stick].up[a] = (int16_t)up[a];
        c->cal[stick].down[a] = (int16_t)down[a];
    }
    c->cal[stick].set = (uint8_t)(user + 1);
}

/* One stick, calibrated and in the units switch_sticks() expects. */
static void ns2_stick(const ns2_ctx *c, int stick, const uint8_t *from, uint8_t *to)
{
    int v[2], a;

    ns2_pair12(from, v);
    for (a = 0; a < 2; a++) {
        int off = v[a] - c->cal[stick].mid[a];
        v[a] = 2048 + off * SWITCH_STICK_RANGE / (off >= 0 ? c->cal[stick].up[a] : c->cal[stick].down[a]);
        v[a] = v[a] < 0 ? 0 : v[a] > 4095 ? 4095 : v[a];
    }
    to[0] = (uint8_t)v[0];
    to[1] = (uint8_t)(v[0] >> 8 | (v[1] & 0x0F) << 4);
    to[2] = (uint8_t)(v[1] >> 4);
}

/* A model's own report (0x07 left, 0x08 right, 0x09 Pro), rewritten as the
 * common one: [1] power, [2..4] buttons, [5..7] stick, Pro [8..10] right one. */
static void ns2_from_own(ns2_ctx *c, const uint8_t *rep, uint8_t *d)
{
    static const uint8_t face[8] = { 0x04, 0x08, 0x01, 0x02, 0x40, 0x80, 0, 0 };    /* B A Y X R ZR */
    static const uint8_t arrows[8] = { 0x01, 0x04, 0x08, 0x02, 0x40, 0x80, 0, 0 };  /* down right left up L ZL */
    const uint8_t *o = rep + 1;
    int left = rep[0] == 0x07, pro = rep[0] == 0x09, i;
    uint8_t rb = left ? 0 : o[2], lb = left ? o[2] : pro ? o[3] : 0;

    memset(d, 0, 16);
    for (i = 0; i < 8; i++) {
        if (rb & 1 << i) d[4] |= face[i];
        if (lb & 1 << i) d[6] |= arrows[i];
    }
    if (rb & 0x40) d[5] |= 0x02;                            /* + */
    if (rb & 0x80) d[5] |= 0x04;                            /* right stick */
    if (lb & 0x40) d[5] |= 0x01;                            /* - */
    if (lb & 0x80) d[5] |= 0x08;                            /* left stick */
    if (pro) {
        if (o[4] & 0x01) d[5] |= 0x10;                      /* Home */
        if (o[4] & 0x02) d[5] |= 0x20;                      /* Capture */
        if (o[4] & 0x10) d[5] |= 0x40;                      /* C */
        memcpy(d + 10, o + 5, 6);
    } else {
        uint8_t rail = (uint8_t)((o[3] & 0x40 ? 0x10 : 0) | (o[3] & 0x80 ? 0x20 : 0));     /* SR SL */
        if (left) {
            if (o[3] & 0x01) d[5] |= 0x20;
            d[6] |= rail;
        } else {
            if (o[3] & 0x01) d[5] |= 0x10;
            if (o[3] & 0x10) d[5] |= 0x40;
            d[4] |= rail;
        }
        memcpy(d + (left ? 10 : 13), o + 5, 3);
    }
    c->level = (uint8_t)(((o[1] >> 2 & 0x0F) + 1) / 2);     /* 0 .. 9 */
    if (c->level > 4) c->level = 4;
}

static int ns2_parse(void *ctx, const uint8_t *rep, int n, pad_state *st)
{
    ns2_ctx *c = ctx;
    const uint8_t *d = rep + 1;
    uint8_t r[12] = { 0x30 }, common[16];
    int mv, got;

    if (n < 1 + NS2_CONTROLS) return PARSE_NONE;
    if (rep[0] >= 0x07 && rep[0] <= 0x09) {
        ns2_from_own(c, rep, common);
        d = common;
    } else if (rep[0] != 0x05) {
        return PARSE_NONE;
    } else if (n >= 1 + 33) {
        mv = d[31] | d[32] << 8;
        c->level = mv >= 4000 ? 4 : mv >= 3850 ? 3 : mv >= 3700 ? 2 : mv >= 3500 ? 1 : 0;
    }
    r[2] = (uint8_t)(c->level << 5);
    r[3] = d[4];
    r[4] = d[5] & 0x3F;
    r[5] = d[6];
    /* A Joy-Con has its own stick on its own side, calibrated as its first. */
    ns2_stick(c, 0, d + 10, r + 6);
    ns2_stick(c, c->joycon ? 0 : 1, d + 13, r + 9);

    got = c->joycon ? joycon_parse(ctx, r, sizeof r, st) : switch_parse(ctx, r, sizeof r, st);
    if (got != PARSE_NONE && (d[5] & 0x40)) {   /* C: what a right Joy-Con lacks */
        if (c->joycon) {
            st->buttons |= PAD_CREATE;
            st->half_buttons |= PAD_TOUCHPAD;
        } else {
            st->buttons |= PAD_TOUCHPAD;
        }
    }
    return got;
}

/* ---- Nintendo Wii U Pro Controller and Wii Remote ---------------------------
 *
 * As wiibrew and Linux's hid-wiimote describe them. Output reports (on the
 * interrupt channel): 0x11 player LEDs, 0x16 write memory, 0x12 report mode.
 * The Wii U Pro is an "extension": it is woken by writing 0x55 to 0xA400F0
 * and 0x00 to 0xA400FB, then mode 0x34 (2 core button bytes, 19 extension
 * bytes) brings, from the extension bytes:
 *   [0..7] LX RX LY RY, 12 bits each, centre 0x800, about +-1280
 *   [8]  right down L - Home + R 1      [9] ZL B Y A X ZR left up
 *   [10] 1 battery(3) usb charging L3 R3        (buttons low-active)
 * A Wii Remote without extension sends its core buttons only, read held
 * sideways (NES style): [1] left right down up +  [2] 2 1 B A - . . Home.
 * After an unrequested status report (0x20) the pad sends nothing until its
 * mode is set again. */

static const uint16_t wii_ids[][2] = {
    { 0x057E, 0x0306 },     /* Wii Remote */
    { 0x057E, 0x0330 },     /* Wii U Pro Controller (and Wii Remote Plus) */
};

typedef struct {
    int moded;                      /* a full report came: a status report now drops the mode */
} wii_ctx;

static uint8_t wii_axis(const uint8_t *d, int invert)
{
    int v = (d[0] | (d[1] & 0x0F) << 8) - 0x800;
    int s = v * 127 / 1280;

    if (invert) s = -s;
    s += 128;
    return (uint8_t)(s < 0 ? 0 : s > 255 ? 255 : s);
}

/* A Wii U Pro's extension bytes: the bits that are always 1 are, and the
 * sticks are near their range (a Wii Remote alone sends no such thing). */
static int wii_is_pro(const uint8_t *e)
{
    int i;

    if (!(e[8] & 0x01) || !(e[10] & 0x80)) return 0;
    for (i = 0; i < 8; i += 2) {
        int v = e[i] | (e[i + 1] & 0x0F) << 8;
        if (e[i + 1] & 0xF0 || v < 0x200 || v > 0xE00) return 0;
    }
    return 1;
}

static void wii_core_sideways(const uint8_t *c, pad_state *st)
{
    uint32_t b = 0;

    if (c[0] & 0x08) b |= PAD_LEFT;         /* up, on the remote held sideways */
    if (c[0] & 0x04) b |= PAD_RIGHT;        /* down */
    if (c[0] & 0x01) b |= PAD_DOWN;         /* left */
    if (c[0] & 0x02) b |= PAD_UP;           /* right */
    if (c[1] & 0x01) b |= PAD_CROSS;        /* 2 */
    if (c[1] & 0x02) b |= PAD_SQUARE;       /* 1 */
    if (c[1] & 0x08) b |= PAD_CIRCLE;       /* A */
    if (c[1] & 0x04) b |= PAD_R1;           /* B, underneath */
    if (c[1] & 0x10) b |= PAD_CREATE;       /* - */
    if (c[0] & 0x10) b |= PAD_OPTIONS;      /* + */
    if (c[1] & 0x80) b |= PAD_PS;           /* Home */
    st->lx = st->ly = st->rx = st->ry = 128;
    st->l2 = st->r2 = 0;
    st->buttons = b;
}

static int wii_parse(void *ctx, const uint8_t *r, int n, pad_state *st)
{
    wii_ctx *c = ctx;
    const uint8_t *e;
    uint32_t b = 0;

    if (r[0] == 0x20) return c->moded ? PARSE_REINIT : PARSE_NONE;
    if (r[0] == 0x30 && n >= 3) {
        wii_core_sideways(r + 1, st);
        return PARSE_OK;
    }
    if (r[0] != 0x34 || n < 22) return PARSE_NONE;
    c->moded = 1;
    e = r + 3;
    if (!wii_is_pro(e)) {
        wii_core_sideways(r + 1, st);
        return PARSE_FULL;
    }
    st->lx = wii_axis(e + 0, 0);
    st->rx = wii_axis(e + 2, 0);
    st->ly = wii_axis(e + 4, 1);                /* up is positive */
    st->ry = wii_axis(e + 6, 1);
    if (!(e[8] & 0x80)) b |= PAD_RIGHT;
    if (!(e[8] & 0x40)) b |= PAD_DOWN;
    if (!(e[9] & 0x02)) b |= PAD_LEFT;
    if (!(e[9] & 0x01)) b |= PAD_UP;
    if (!(e[9] & 0x40)) b |= PAD_CROSS;         /* B: bottom */
    if (!(e[9] & 0x10)) b |= PAD_CIRCLE;        /* A: right */
    if (!(e[9] & 0x20)) b |= PAD_SQUARE;        /* Y: left */
    if (!(e[9] & 0x08)) b |= PAD_TRIANGLE;      /* X: top */
    if (!(e[8] & 0x20)) b |= PAD_L1;
    if (!(e[8] & 0x02)) b |= PAD_R1;
    if (!(e[9] & 0x80)) b |= PAD_L2;            /* ZL */
    if (!(e[9] & 0x04)) b |= PAD_R2;            /* ZR */
    if (!(e[8] & 0x10)) b |= PAD_CREATE;        /* - */
    if (!(e[8] & 0x04)) b |= PAD_OPTIONS;       /* + */
    if (!(e[8] & 0x08)) b |= PAD_PS;            /* Home */
    if (!(e[10] & 0x02)) b |= PAD_L3;
    if (!(e[10] & 0x01)) b |= PAD_R3;
    st->l2 = b & PAD_L2 ? 255 : 0;
    st->r2 = b & PAD_R2 ? 255 : 0;
    st->buttons = b;
    {
        unsigned level = (e[10] >> 4) & 0x07;   /* 0 .. 4 */
        st->battery_pct = (uint8_t)(level >= 4 ? 100 : level * 25);
        st->charging = (uint8_t)!(e[10] & 0x04);
        st->has_battery = 1;
    }
    return PARSE_FULL;
}

static int wii_write(uint8_t *b, int max, uint32_t addr, uint8_t value)
{
    if (max < 22) return 0;
    memset(b, 0, 22);
    b[0] = 0x16;
    b[1] = 0x04;                                /* registers, not EEPROM */
    b[2] = (uint8_t)(addr >> 16);
    b[3] = (uint8_t)(addr >> 8);
    b[4] = (uint8_t)addr;
    b[5] = 1;
    b[6] = value;
    return 22;
}

static int wii_init(void *ctx, int step, const pad_output *o, uint8_t *b, int max)
{
    int player = o->player >= 1 && o->player <= 4 ? o->player : 1;

    (void)ctx;
    if (max < 3) return 0;
    switch (step) {
    case 0:
        b[0] = 0x11;
        b[1] = (uint8_t)(0x10 << (player - 1));    /* player LED */
        return 2;
    case 1: return wii_write(b, max, 0xA400F0, 0x55);  /* wake the extension */
    case 2: return wii_write(b, max, 0xA400FB, 0x00);
    case 3:
        b[0] = 0x12;
        b[1] = 0x04;                                /* continuous */
        b[2] = 0x34;                                /* core buttons and 19 extension bytes */
        return 3;
    default:
        return 0;
    }
}

/* ---- the table --------------------------------------------------------- */

#define IDS(t) t, (int)(sizeof t / sizeof t[0])

static const pad_profile k_profiles[] = {
    { "DualShock 4", IDS(ds4_ids),    ds4_parse,    ds4_output,  ds4_init,    1, 0, NULL, 0x05 },
    { "DualSense",   IDS(ds5_ids),    ds5_parse,    ds5_output,  ds5_init,    1, 0, NULL, 0 },
    { "Xbox",        IDS(xbox_ids),   xbox_parse,   xbox_output, NULL,        0, 0, xbox_setup, 0 },
    { "Switch Pro",  IDS(switch_ids), switch_parse, NULL,        switch_init, 1, 0, switch_setup, 0 },
    { "Joy-Con",     IDS(joycon_ids), joycon_parse, NULL,        joycon_init, 1, 0, joycon_setup, 0 },
    { "Joy-Con 2",   IDS(ns2_joycon_ids), ns2_parse, NULL,       NULL,        1, 0, ns2_setup, 0 },
    { "Switch 2 Pro", IDS(ns2_pro_ids), ns2_parse, NULL,         NULL,        1, 0, ns2_setup, 0 },
    { "Wii",         IDS(wii_ids),    wii_parse,    NULL,        wii_init,    1, 0, NULL, 0 },
};

const pad_profile *profile_find(uint16_t vid, uint16_t pid)
{
    size_t p;
    int i;

    for (p = 0; p < sizeof k_profiles / sizeof k_profiles[0]; p++)
        for (i = 0; i < k_profiles[p].nids; i++)
            if (k_profiles[p].ids[i][0] == vid && k_profiles[p].ids[i][1] == pid)
                return &k_profiles[p];
    return NULL;
}

int profile_class_is_gamepad(uint32_t cod)
{
    unsigned major = (cod >> 8) & 0x1F, minor = (cod >> 2) & 0x0F;

    return major == 5 && (minor == 1 || minor == 2);
}

/* AnyController: see profiles.h. */
int profile_lights(const pad_profile *prof, void *ctx, int player, uint8_t *buf, int max)
{
    uint8_t leds[1] = { switch_lights(player) };

    if (prof->parse != switch_parse && prof->parse != joycon_parse) return 0;
    return switch_subcmd(ctx, 0x30, leds, 1, buf, max);
}

/* AnyController: Nintendo pads stay on when their link ends, unless they are
 * told to sleep first (subcommand 0x06, "set HCI state", argument 0). */
int profile_power_off(const pad_profile *prof, void *ctx, uint8_t *buf, int max)
{
    static const uint8_t sleep_mode[1] = { 0x00 };

    /* joycon_ctx starts with the switch_ctx that switch_subcmd needs. */
    if (!prof || (prof->parse != switch_parse && prof->parse != joycon_parse)) return 0;
    return switch_subcmd(ctx, 0x06, sleep_mode, 1, buf, max);
}
