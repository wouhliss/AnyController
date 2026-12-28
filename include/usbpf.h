/*
 * Test versions: whether the USB traffic of the Bluetooth chip can be listened to
 * without taking any of it from the PS5.
 */

#ifndef USBPF_H
#define USBPF_H

/* Looks for FreeBSD's usbpf and tries it, for a second and a half at most. What it
 * finds goes to the log. `dir` is a folder that it may mount in. */
void usbpf_look(const char *dir);

#endif
