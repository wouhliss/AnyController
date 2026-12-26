/*
 * Xbox One and Series controllers over USB (the GIP protocol).
 *
 * What the PS5 needs for these was worked out by FGG-XSense
 * (https://github.com/FGGstore/FGG-XSense, GPL-3.0), which this follows:
 * the start-up messages, the acknowledgements and the report layout.
 */

#ifndef XBOX_ONE_H
#define XBOX_ONE_H

#include "../controller.h"

#define GIP_CMD_ACK        0x01
#define GIP_CMD_POWER      0x05
#define GIP_CMD_AUTH       0x06
#define GIP_CMD_GUIDE      0x07
#define GIP_CMD_LED        0x0A
#define GIP_CMD_INPUT      0x20

#define GIP_OPT_ACK        0x10
#define GIP_OPT_SYSTEM     0x20

#define GIP_HEADER_LEN     4
#define GIP_INPUT_LEN      (GIP_HEADER_LEN + 14)

/* Buttons: first two payload bytes of an input message */
#define GIP_MENU           0x0004
#define GIP_VIEW           0x0008
#define GIP_A              0x0010
#define GIP_B              0x0020
#define GIP_X              0x0040
#define GIP_Y              0x0080
#define GIP_DPAD_UP        0x0100
#define GIP_DPAD_DOWN      0x0200
#define GIP_DPAD_LEFT      0x0400
#define GIP_DPAD_RIGHT     0x0800
#define GIP_LB             0x1000
#define GIP_RB             0x2000
#define GIP_LSTICK         0x4000
#define GIP_RSTICK         0x8000

/* Third-party pads switch themselves off unless they are greeted again now
 * and then. In keepalives, which come once a second. */
#define GIP_GREET_EVERY    20

typedef struct {
    NormalizedInput last;       /* the guide button comes in its own message */
    uint8_t         seq;
    unsigned        keepalives;
} XboxOnePrivate;

const ControllerDriver *xbox_one_get_driver(void);

#endif /* XBOX_ONE_H */
