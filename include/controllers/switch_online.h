/*
 * Nintendo Switch Online controllers over USB: SNES, N64 and Mega Drive /
 * Genesis. They start up like a Switch Pro Controller; their buttons are read
 * by the Bluetooth host's profile for them.
 */

#ifndef SWITCH_ONLINE_H
#define SWITCH_ONLINE_H

#include "../controller.h"

/* One driver per model, NULL past the last. */
const ControllerDriver *switch_online_get_driver(int index);

#endif /* SWITCH_ONLINE_H */
