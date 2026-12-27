/*
 * The PS5's own log, where it says who uses which controller.
 */

#ifndef CONSOLE_LOG_H
#define CONSOLE_LOG_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    CONSOLE_OWNER,      /* the device was given to `user`, 0: to nobody */
    CONSOLE_GONE,       /* the device was disconnected */
    CONSOLE_OTHER,      /* another line about it, or about another controller (device 0) */
} ConsoleEvent;

typedef struct {
    ConsoleEvent event;
    uint32_t     device;    /* the handle of the virtual pad */
    int32_t      user;
    const char  *line;
} ConsoleNews;

/* Next news about one of `devices` (n of them), or false if there is none now.
 * With `all`, also what is said about other controllers. Opens the log when it
 * is needed. */
bool console_log_next(const uint32_t *devices, int n, bool all, ConsoleNews *news);

/* Test versions: everything the PS5 logs while it is read here also goes to this
 * file. The one before becomes path.1, and so does this one past 2 MB. NULL:
 * no more. */
void console_log_copy(const char *path);

/* Lets the log go: others may be waiting to read it. */
void console_log_close(void);

/* What is being read: "log server", "/dev/klog", or NULL for nothing. */
const char *console_log_source(void);

#endif
