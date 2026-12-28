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
    CONSOLE_ADDED,      /* one that is not in `devices` was connected */
    CONSOLE_LEAVING,    /* one that is not in `devices` is being disconnected */
    CONSOLE_CHECKED,    /* one of the PS5's own was found genuine */
    CONSOLE_UNCHECKED,  /* ... or that could not be found out: the PS5 ignores it from now on */
    CONSOLE_UNKNOWN,    /* the PS5 turned a Bluetooth controller down (device 0) */
} ConsoleEvent;

typedef struct {
    ConsoleEvent event;
    uint32_t     device;    /* the handle of the virtual pad */
    int32_t      user;
} ConsoleNews;

/* Next news, about one of `devices` (n of them) if any, or false if there is none now.
 * Opens the log when it is needed. */
bool console_log_next(const uint32_t *devices, int n, ConsoleNews *news);

/* How many controllers the PS5 has, the virtual ones included, or -1 if it has not
 * said so yet. It takes CONSOLE_MAX. */
#define CONSOLE_MAX 4
int console_log_controllers(void);

/* Test versions: everything the PS5 logs while it is read here also goes to this
 * file. The one before becomes path.1, and so does this one past 2 MB. NULL:
 * no more. */
void console_log_copy(const char *path);

/* Lets the log go: others may be waiting to read it. */
void console_log_close(void);

/* What is being read: "log server", "/dev/klog", or NULL for nothing. */
const char *console_log_source(void);

#endif
