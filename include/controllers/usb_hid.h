/*
 * USB HID gamepads: the DualShock 4, and any other pad that describes itself
 * as a gamepad, read through the Bluetooth host's profiles.
 */

#ifndef USB_HID_H
#define USB_HID_H

#include "../controller.h"

/* Whether this is a DualShock 4 (or a pad with the same reports). */
bool usb_hid_is_ds4(uint16_t vid, uint16_t pid);

const ControllerDriver *usb_hid_get_driver(void);

#endif /* USB_HID_H */
