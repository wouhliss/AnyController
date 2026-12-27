/*
 * Notifications on the PS5's screen.
 */

#ifndef NOTICE_H
#define NOTICE_H

#include <stdbool.h>

/* Shows a message. The PS5 may drop some of those that come close together, so
 * they go out one at a time: at once if the last one was a while ago, else from
 * notice_tick(), in order. */
void notice(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void notice_tick(void);

/* A debug message only goes out if nothing else has to. False: try it later. */
bool notice_debug(const char *text);

/* True once the last message was long enough ago for another one. */
bool notice_quiet(void);

/* The last message before the end: drops those that wait and goes out at once.
 * May be used in a signal handler. */
void notice_last(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
