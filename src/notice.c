/*
 * Notifications on the PS5's screen (see notice.h).
 */

#include "../include/notice.h"
#include "bluetooth/util.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <ps5/klog.h>

#define APART_MS   1300
#define WAITING    16

typedef struct {
    char useless1[45];
    char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static char queue[WAITING][200];
static int  head, waiting;
static long next_ms;

static void send_now(const char *text)
{
    static notify_request_t req;

    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", text);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
    next_ms = now_ms() + APART_MS;
    klog_printf("[AnyController] %s\n", req.message);
}

bool notice_quiet(void)
{
    return now_ms() >= next_ms;
}

void notice_tick(void)
{
    if (!waiting || !notice_quiet())
        return;
    send_now(queue[head]);
    head = (head + 1) % WAITING;
    waiting--;
}

void notice(const char *fmt, ...)
{
    va_list args;

    if (waiting == WAITING) {       /* the latest matter most */
        head = (head + 1) % WAITING;
        waiting--;
    }
    va_start(args, fmt);
    vsnprintf(queue[(head + waiting) % WAITING], sizeof(queue[0]), fmt, args);
    va_end(args);
    waiting++;
    notice_tick();
}

bool notice_debug(const char *text)
{
    if (waiting || !notice_quiet())
        return false;
    send_now(text);
    return true;
}

void notice_last(const char *fmt, ...)
{
    char text[200];
    va_list args;

    waiting = 0;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    send_now(text);
}
