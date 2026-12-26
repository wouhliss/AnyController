/*
 * USB HID gamepads (see usb_hid.h).
 */

#include "../../include/controllers/usb_hid.h"
#include "../../include/pad_convert.h"
#include "../../include/transport/usb.h"
#include "../bluetooth/profiles.h"

#include <stdlib.h>
#include <string.h>
#include <ps5/klog.h>

#define MAP_DIR "/data/anycontroller/maps"

typedef struct {
    const pad_profile *profile;
    pad_state          state;
    union { uint8_t bytes[PROFILE_CTX_MAX]; uint64_t align; } ctx;
} UsbHidPrivate;

bool usb_hid_is_ds4(uint16_t vid, uint16_t pid)
{
    const pad_profile *p = profile_find(vid, pid);
    return p && strcmp(p->name, "DualShock 4") == 0;
}

static int usb_hid_init(Controller *ctrl)
{
    const UsbDevice *dev = usb_device(ctrl->fd);
    if (!dev) return -1;

    UsbHidPrivate *priv = calloc(1, sizeof(*priv));
    if (!priv) return -1;
    pad_state_reset(&priv->state);

    if (usb_hid_is_ds4(dev->vendor_id, dev->product_id)) {
        priv->profile = profile_find(dev->vendor_id, dev->product_id);
    } else {
        priv->profile = &generic_profile;
        if (!generic_setup(priv->ctx.bytes, dev->report_desc, dev->report_desc_len,
                           dev->vendor_id, dev->product_id, MAP_DIR)) {
            klog_printf("[AnyController] usb hid %04x:%04x: no usable controls\n",
                        dev->vendor_id, dev->product_id);
            free(priv);
            return -1;
        }
    }
    klog_printf("[AnyController] usb hid %04x:%04x: read as %s\n",
                dev->vendor_id, dev->product_id, priv->profile->name);
    ctrl->priv = priv;
    return 0;
}

static int usb_hid_parse_input(Controller *ctrl, const uint8_t *r, int len,
                               NormalizedInput *out)
{
    UsbHidPrivate *priv = ctrl->priv;
    if (len < 1 || priv->profile->parse(priv->ctx.bytes, r, len, &priv->state) == PARSE_NONE)
        return -1;
    pad_to_normalized(&priv->state, out);
    return 0;
}

static void usb_hid_cleanup(Controller *ctrl)
{
    free(ctrl->priv);
    ctrl->priv = NULL;
}

static const ControllerDriver usb_hid_driver = {
    .name        = "USB gamepad",
    .type        = CTRL_TYPE_GENERIC_HID,
    .init        = usb_hid_init,
    .parse_input = usb_hid_parse_input,
    .cleanup     = usb_hid_cleanup,
};

const ControllerDriver *usb_hid_get_driver(void)
{
    return &usb_hid_driver;
}
