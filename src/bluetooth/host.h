/* Bluetooth HID host for game controllers, on a controller shared with the
 * console's own driver.
 *
 * Runs on one thread: host_poll() pumps the transport, dispatches what
 * arrived and advances every link's state machine. Every step that needs a
 * reply is retried or timed out, since a few packets go to the system's
 * driver instead of here.
 *
 *   pairing:    host_search() looks for a pad in pairing mode, connects,
 *               pairs, reads its vendor/product id over SDP and opens the
 *               HID channels. The link key and ids are stored.
 *   reconnect:  a stored pad that is switched on connects by itself; it is
 *               accepted, authenticated with the stored key and its HID
 *               channels accepted or opened.
 */
#ifndef PH_HOST_H
#define PH_HOST_H

#include "hci.h"
#include "pad.h"

#define HOST_MAX_PADS 6     /* AnyController: 6, so that Joy-Con pairs leave room for others */

typedef struct host host_t;

typedef enum {
    ASIDE_CALL,                 /* it called, and the system missed that */
    ASIDE_PAIRING,              /* it is being paired */
    ASIDE_LINK,                 /* it is connecting: our pads pause meanwhile */
} host_aside;

typedef struct {
    void (*on_connect)(void *ud, int slot, const pad_info *info);
    void (*on_state)(void *ud, int slot, const pad_state *st);
    void (*on_disconnect)(void *ud, int slot);
    void *ud;
    /* Called every time the host waits (at least every 50 ms), including
     * while it waits for the controller to answer at start-up. Must be quick
     * and must not call into the host. NULL: nothing to do. */
    void (*idle)(void *ud);
    /* AnyController: one of the system's own controllers was stuck and has
     * just been freed; switched on again, it should connect. NULL: ignored. */
    void (*on_system_pad_freed)(void *ud);
    /* AnyController: everything but the pads already connected waits, so that a
     * controller can connect to the system. */
    void (*on_aside)(void *ud, host_aside why);
} host_events;

/* Prepares the controller and loads the paired pads from db_path. Returns
 * NULL if the controller does not answer. */
host_t *host_open(hci_t hci, const char *db_path, const host_events *ev);
void    host_close(host_t *h);

void host_poll(host_t *h, int timeout_ms);

/* AnyController: one short search, meant to be repeated. Returns 0 if it cannot
 * start now: a pad is being linked, or the system is being left alone. */
int  host_search(host_t *h, int ms);

/* AnyController: a DualSense is likely to be paired now. Leaves the radio and the
 * chip's events to the system for a minute; connected pads play on. Returns 0
 * if it cannot now, because a pad is being linked. */
int  host_make_room(host_t *h);

/* AnyController: the system has a new controller: its link is set up. */
void host_system_has_pad(host_t *h);

/* AnyController: switches the pad in `slot` off and ends its link. It stays
 * paired: switched on again, it reconnects. */
void host_power_off(host_t *h, int slot);

/* AnyController: shows on the pad which player it is, 1 to 4, or 0 for none
 * yet. */
void host_set_player(host_t *h, int slot, int player);

/* The controller went away (rest mode): close and open again. */
int  host_transport_lost(const host_t *h);

#endif
