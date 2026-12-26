/*
 * Turns the Bluetooth host's pad state into a NormalizedInput, for every
 * driver that reads a controller through one of its profiles.
 */

#ifndef PAD_CONVERT_H
#define PAD_CONVERT_H

#include "controller.h"
#include "../src/bluetooth/pad.h"

void pad_to_normalized(const pad_state *st, NormalizedInput *out);

#endif /* PAD_CONVERT_H */
