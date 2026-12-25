/*
 * Bluetooth transport — pads paired through the console's own Bluetooth chip.
 *
 * The chip (/dev/ugen0.2) stays with Sony's driver: the HCI endpoints are read
 * alongside it, nothing is detached. The Bluetooth host itself lives in
 * src/bluetooth/ (see the NOTICE there); this layer owns its lifetime and
 * turns its pads into virtual DualSenses through vpad.c.
 *
 * The chip is only opened while it is needed: for a pairing window, and for as
 * long as a pad has been paired in this run.
 */

#ifndef TRANSPORT_BLUETOOTH_H
#define TRANSPORT_BLUETOOTH_H

#include <stdbool.h>

typedef struct {
    /* On-screen notification, printf style. */
    void (*notify)(const char *fmt, ...);
    /* Called whenever the Bluetooth host waits for the chip, so USB pads keep
     * being served. Must not call back into this layer. */
    void (*idle)(void);
} BtHooks;

/* Prepare state and open a pairing window. Never blocks on the chip. */
void bt_init(const BtHooks *hooks);

/* Open a pairing window (opens the chip first if it is closed). */
void bt_pair(void);

/* Run Bluetooth for about wait_ms. Returns false if it is closed, in which
 * case it returned at once and the caller should sleep instead. */
bool bt_poll(int wait_ms);

/* Disconnect the pads, put the chip's settings back and let go of it. */
void bt_shutdown(void);

#endif /* TRANSPORT_BLUETOOTH_H */
