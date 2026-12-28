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
    SYSTEM_CALL_LEFT,           /* a controller called the system: left to it */
    SYSTEM_CALL_AGAIN,          /* the system does not have it: its PS button has to be pressed again */
    SYSTEM_REFUSED,             /* the call was handed to the system, which did not take the controller */
    SYSTEM_FULL,                /* a controller called, but the PS5 has no room for another */
    SYSTEM_LEAVING,             /* it disconnects one */
    SYSTEM_PAIRING,             /* the PS5 is searching: nothing is searched for here */
} host_system_news;

typedef struct {
    void (*on_connect)(void *ud, int slot, const pad_info *info);
    void (*on_state)(void *ud, int slot, const pad_state *st);
    void (*on_disconnect)(void *ud, int slot);
    void *ud;
    /* Called every time the host waits (at least every 50 ms), including
     * while it waits for the controller to answer at start-up. Must be quick
     * and must not call into the host. NULL: nothing to do. */
    void (*idle)(void *ud);
    /* AnyController: about controllers that are not ours. NULL: ignored. */
    void (*on_system)(void *ud, host_system_news what);
} host_events;

/* Prepares the controller and loads the paired pads from db_path. Returns
 * NULL if the controller does not answer. */
host_t *host_open(hci_t hci, const char *db_path, const host_events *ev);
void    host_close(host_t *h);

void host_poll(host_t *h, int timeout_ms);

/* AnyController: one short search, meant to be repeated. Returns 0 if it cannot
 * start now: a pad is being linked, or the system is being left alone. */
int  host_search(host_t *h, int ms);

/* AnyController: what the PS5's log tells. It has a new controller: its link is
 * set up. It disconnects one of its own: the events of that are for the system. */
void host_system_has_pad(host_t *h);
void host_system_leaves_pad(host_t *h);
/* The PS5 has checked the controller it got last: it is genuine, or that could not
 * be found out. Until then nothing is read here. */
void host_system_checked(host_t *h, int good);
/* How many controllers of its own the PS5 has, and whether that and ours are all
 * it takes. Nobody is let in then. */
void host_system_count(host_t *h, int others, int full);

/* AnyController: the process is about to end without host_close(), from a signal
 * handler maybe: the system gets its calls back. */
void host_emergency(void);

/* AnyController: switches the pad in `slot` off and ends its link. It stays
 * paired: switched on again, it reconnects. */
void host_power_off(host_t *h, int slot);

/* AnyController: shows on the pad which player it is, 1 to 4, or 0 for none
 * yet. */
void host_set_player(host_t *h, int slot, int player);

/* The controller went away (rest mode): close and open again. */
int  host_transport_lost(const host_t *h);

#endif
