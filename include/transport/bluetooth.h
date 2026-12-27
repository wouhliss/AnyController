/*
 * Bluetooth transport — pads paired through the console's own Bluetooth chip.
 *
 * The chip (/dev/ugen0.2) stays with Sony's driver: the HCI endpoints are read
 * alongside it, nothing is detached. The Bluetooth host itself lives in
 * src/bluetooth/ (see the NOTICE there); this layer owns its lifetime, looks
 * for controllers in pairing mode, and turns them into virtual DualSenses
 * through vpad.c.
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

/* Prepare state. The chip is opened by the first bt_poll. */
void bt_init(const BtHooks *hooks);

/* Run Bluetooth for about wait_ms. Returns false if it is closed, in which
 * case it returned at once and the caller should sleep instead. */
bool bt_poll(int wait_ms);

/* The console is going to rest mode: switch the pads off and let go of the
 * chip. bt_wake opens it again; pads paired before reconnect. */
void bt_sleep(void);
void bt_wake(void);

/* Switch the pads off, put the chip's settings back and let go of it, before
 * stop_limit (util.h) if that is set. */
void bt_shutdown(void);

/* For a signal handler, when bt_shutdown() is not to come any more: gives the
 * system back what it cannot do without. */
void bt_emergency(void);

#endif /* TRANSPORT_BLUETOOTH_H */
