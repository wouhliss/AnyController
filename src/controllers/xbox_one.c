/*
 * Xbox One / Series driver (see xbox_one.h).
 */

#include "../../include/controllers/xbox_one.h"
#include "../../include/transport/usb.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ps5/klog.h>

#define GREETING_STEPS 3

static int16_t le16(const uint8_t *p)
{
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* Signed 16-bit, Y upwards -> 0..255, Y downwards. */
static uint8_t axis(int16_t v)     { return (uint8_t)(((int)v + 32768) >> 8); }
static uint8_t axis_inv(int16_t v) { return (uint8_t)((32767 - (int)v) >> 8); }

static uint8_t trigger(const uint8_t *p)
{
    unsigned v = p[0] | (p[1] << 8);    /* 0..1023 */
    return v >= 1020 ? 255 : (uint8_t)(v >> 2);
}

/* Power on, authenticate, light the guide button. */
static int greeting(XboxOnePrivate *priv, int step, uint8_t *buf)
{
    static const struct { uint8_t cmd, len, data[3]; } steps[GREETING_STEPS] = {
        { GIP_CMD_POWER, 1, { 0x00 } },
        { GIP_CMD_AUTH,  2, { 0x01, 0x00 } },
        { GIP_CMD_LED,   3, { 0x00, 0x01, 0x14 } },
    };
    buf[0] = steps[step].cmd;
    buf[1] = GIP_OPT_SYSTEM;
    buf[2] = priv->seq++;
    buf[3] = steps[step].len;
    memcpy(&buf[GIP_HEADER_LEN], steps[step].data, steps[step].len);
    return GIP_HEADER_LEN + steps[step].len;
}

static int xbox_one_init(Controller *ctrl)
{
    XboxOnePrivate *priv = calloc(1, sizeof(*priv));
    if (!priv) return -1;
    priv->last.left_stick_x  = priv->last.left_stick_y  = 128;
    priv->last.right_stick_x = priv->last.right_stick_y = 128;
    ctrl->priv = priv;
    return 0;
}

static int xbox_one_setup(Controller *ctrl)
{
    uint8_t buf[16];
    for (int step = 0; step < GREETING_STEPS; step++) {
        int len = greeting(ctrl->priv, step, buf);
        int n = usb_write_report(ctrl->fd, buf, len);
        if (n != len)
            klog_printf("[AnyController] xbox one: start-up message %d -> %d\n", step, n);
        usleep(20000);
    }
    return 0;
}

/* A message that asks for this is waited on until it gets it. */
static void acknowledge(Controller *ctrl, const uint8_t *r)
{
    uint8_t ack[GIP_HEADER_LEN + 9] = {
        GIP_CMD_ACK, GIP_OPT_SYSTEM, r[2], 9, 0x00, r[0], r[1], r[3],
    };
    usb_write_report(ctrl->fd, ack, sizeof(ack));
}

static int xbox_one_parse_input(Controller *ctrl, const uint8_t *r, int len,
                                NormalizedInput *out)
{
    XboxOnePrivate *priv = ctrl->priv;
    NormalizedInput *in = &priv->last;

    if (len < GIP_HEADER_LEN)
        return -1;
    if (r[1] & GIP_OPT_ACK)
        acknowledge(ctrl, r);

    if (r[0] == GIP_CMD_GUIDE && len > GIP_HEADER_LEN) {
        in->ps_button = !!(r[GIP_HEADER_LEN] & 0x03);
        *out = *in;
        return 0;
    }
    if (r[0] != GIP_CMD_INPUT || len < GIP_INPUT_LEN)
        return -1;

    const uint8_t *d = r + GIP_HEADER_LEN;
    uint16_t b = (uint16_t)(d[0] | (d[1] << 8));

    in->cross      = !!(b & GIP_A);
    in->circle     = !!(b & GIP_B);
    in->square     = !!(b & GIP_X);
    in->triangle   = !!(b & GIP_Y);
    in->l1         = !!(b & GIP_LB);
    in->r1         = !!(b & GIP_RB);
    in->l3         = !!(b & GIP_LSTICK);
    in->r3         = !!(b & GIP_RSTICK);
    in->dpad_up    = !!(b & GIP_DPAD_UP);
    in->dpad_down  = !!(b & GIP_DPAD_DOWN);
    in->dpad_left  = !!(b & GIP_DPAD_LEFT);
    in->dpad_right = !!(b & GIP_DPAD_RIGHT);
    in->options    = !!(b & GIP_MENU);
    in->create     = !!(b & GIP_VIEW);

    in->l2_analog = trigger(d + 2);
    in->r2_analog = trigger(d + 4);
    in->left_stick_x  = axis(le16(d + 6));
    in->left_stick_y  = axis_inv(le16(d + 8));
    in->right_stick_x = axis(le16(d + 10));
    in->right_stick_y = axis_inv(le16(d + 12));

    *out = *in;
    return 0;
}

/* Only used as the once-a-second keepalive so far; no rumble. */
static int xbox_one_build_output(Controller *ctrl,
                                 uint8_t large_motor, uint8_t small_motor,
                                 uint8_t r, uint8_t g, uint8_t b,
                                 uint8_t *buf, int max_len)
{
    XboxOnePrivate *priv = ctrl->priv;
    (void)large_motor; (void)small_motor; (void)r; (void)g; (void)b;

    unsigned step = ++priv->keepalives % GIP_GREET_EVERY;
    if (step >= GREETING_STEPS || max_len < 16)
        return 0;
    return greeting(priv, (int)step, buf);
}

static void xbox_one_cleanup(Controller *ctrl)
{
    free(ctrl->priv);
    ctrl->priv = NULL;
}

static const ControllerDriver xbox_one_driver = {
    .name         = "Xbox Controller",
    .type         = CTRL_TYPE_XBOX_ONE,
    .init         = xbox_one_init,
    .setup        = xbox_one_setup,
    .parse_input  = xbox_one_parse_input,
    .build_output = xbox_one_build_output,
    .cleanup      = xbox_one_cleanup,
};

const ControllerDriver *xbox_one_get_driver(void)
{
    return &xbox_one_driver;
}
