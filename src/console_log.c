/*
 * The PS5's log (see console_log.h).
 *
 * The login manager writes a line for each thing that happens to a controller:
 *
 *   SCE_MBUS_EVENT_DEVICE_ADDED [DeviceId:0x5030d][type:1][subType:22]...
 *   SCE_MBUS_EVENT_DEVICE_OWNER_CHANGED [DeviceId:0x5030d][UserId:0x109f66dc]
 *   SCE_MBUS_EVENT_DEVICE_REMOVED [DeviceId:0x5030d][SubType:22][REASON:0]
 *
 * The id is the handle that /dev/hid gave for the virtual pad. Nothing else
 * tells a payload any of this: the PS5 goes on accepting the input of a pad
 * that was switched off from its menu.
 *
 * /dev/klog has a single reader. If a log server has it, it is asked instead,
 * on its usual TCP port. The idea of following these lines is from AnyPad PS5
 * and its fork sbihaiko/any-pad.
 */

#include "../include/console_log.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SERVER_PORT   3232
#define RETRY_S       20

static int         fd = -1;
static const char *source;
static time_t      retry_at;
static char        buf[4096];
static size_t      buf_len, buf_at;
static char        line[1024];
static size_t      line_len;

static time_t now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static bool open_log(void)
{
    struct sockaddr_in sin;
    int s;

    if (fd >= 0)
        return true;
    if (retry_at && now_s() < retry_at)
        return false;
    retry_at = now_s() + RETRY_S;
    line_len = buf_len = buf_at = 0;

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s >= 0) {
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_port = htons(SERVER_PORT);
        sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, (struct sockaddr *)&sin, sizeof(sin)) == 0) {
            fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
            fd = s;
            source = "log server";
            return true;
        }
        close(s);
    }
    fd = open("/dev/klog", O_RDONLY | O_NONBLOCK);
    source = fd >= 0 ? "/dev/klog" : NULL;
    return fd >= 0;
}

void console_log_close(void)
{
    if (fd >= 0)
        close(fd);
    fd = -1;
    source = NULL;
    retry_at = 0;
    line_len = buf_len = buf_at = 0;
}

const char *console_log_source(void)
{
    return source;
}

/* The next whole line, or false. */
static bool next_line(void)
{
    for (;;) {
        while (buf_at < buf_len) {
            char c = buf[buf_at++];
            if (c != '\n') {
                if (line_len < sizeof(line) - 1)
                    line[line_len++] = c;
                continue;
            }
            line[line_len] = '\0';
            line_len = 0;
            return true;
        }
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) {
            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                close(fd);          /* the server stopped, for one */
                fd = -1;
                source = NULL;
            }
            return false;
        }
        buf_len = (size_t)n;
        buf_at = 0;
    }
}

/* The number that follows `key`, or false. */
static bool number_after(const char *s, const char *key, uint32_t *value)
{
    const char *p = strstr(s, key);

    if (!p)
        return false;
    p += strlen(key);
    while (*p == ':' || *p == '=' || *p == ' ')
        p++;
    if (!isxdigit((unsigned char)*p))
        return false;
    *value = (uint32_t)strtoull(p, NULL, 16);
    return true;
}

bool console_log_next(const uint32_t *devices, int n, ConsoleNews *news)
{
    if (!open_log())
        return false;
    for (int lines = 0; lines < 200 && next_line(); lines++) {
        uint32_t id, user;

        /* Our own messages come back through the same log. */
        if (strstr(line, "[AnyController]"))
            continue;
        if (!number_after(line, "DeviceId", &id) && !number_after(line, "deviceId", &id) &&
            !number_after(line, "DeviceID", &id))
            continue;
        for (int i = 0; i < n; i++) {
            if (devices[i] != id)
                continue;
            news->device = id;
            news->user = 0;
            news->line = line;
            news->event = CONSOLE_OTHER;
            if (strstr(line, "DEVICE_REMOVED") || strstr(line, "DEVICE_DELETED") ||
                strstr(line, "disconnect event")) {
                news->event = CONSOLE_GONE;
            } else if (strstr(line, "DEVICE_OWNER_CHANGED") && number_after(line, "UserId", &user)) {
                news->event = CONSOLE_OWNER;
                /* 0xff and -1 are nobody. */
                news->user = user == 0xFF || user == 0xFFFFFFFFu ? 0 : (int32_t)user;
            }
            return true;
        }
    }
    return false;
}
