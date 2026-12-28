/*
 * The PS5's log (see console_log.h).
 *
 * The login manager writes a line for each thing that happens to a controller:
 *
 *   SCE_MBUS_EVENT_DEVICE_ADDED [DeviceId:0x5030d][type:1][subType:22]...
 *   SCE_MBUS_EVENT_DEVICE_OWNER_CHANGED [DeviceId:0x5030d][UserId:0x109f66dc]
 *   SCE_MBUS_EVENT_DEVICE_REMOVED [DeviceId:0x5030d][SubType:22][REASON:0]
 *
 * and now and then a table of them all, under a "[CIM]  Pad" header:
 *
 *   [CIM] [0] 0x5030d 0x109f66dc ...
 *
 * After each change there is a table of its four places, "[o]" for a taken one:
 *
 *   [SceShellUI][Pss] ConnectedDeviceStatus: count=3
 *   [SceShellUI][Pss]   [c][DeviceId          ][UserId    ][Model     ]
 *   [SceShellUI][Pss]   [o][0x0000000000050300][0x109f66dc][DUALSENSE ]
 *
 * Two seconds after a DualSense was connected, it says how the check went that it
 * is a genuine one. A serial number of zeros means that the PS5 got no answer, which
 * takes it a minute to find; it takes no more input from that controller:
 *
 *   SCE_MBUS_EVENT_DEVICE_STATUS_UPDATED [DeviceId:0x80301][type=7]
 *   DeviceSerialIdInfoJson:'{"InfoArray":[{"DeviceId":525057,"DeviceSerialId":"0000..."}]}'
 *
 * The id is the handle that /dev/hid gave for the virtual pad. Nothing else
 * tells a payload any of this: the PS5 goes on accepting the input of a pad
 * that was switched off from its menu.
 *
 * /dev/klog has a single reader. If a log server has it, it is asked instead,
 * on its usual TCP port. The idea of following these lines is from AnyPad PS5
 * and its fork sbihaiko/any-pad; the table is known from PS5_DevLoop.
 */

#include "../include/console_log.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SERVER_PORT   3232
#define RETRY_S       20
#define COPY_MAX      (2L << 20)
#define LINES_AT_ONCE 1000  /* per call: the rest waits for the next one */
#define SILENT_S      15    /* a server that sends nothing is no use */

static int         fd = -1;
static const char *source;
static time_t      retry_at, opened_at;
static bool        heard, avoid_server;
static char        buf[4096];
static size_t      buf_len, buf_at;
static char        line[1024];
static size_t      line_len;
static FILE       *copy;
static char        copy_path[128];
static int         controllers = -1, rows, taken;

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
    controllers = -1;
    opened_at = now_s();
    heard = false;

    s = avoid_server ? -1 : socket(AF_INET, SOCK_STREAM, 0);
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
    if (fd < 0)
        avoid_server = false;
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

void console_log_copy(const char *path)
{
    char old[sizeof(copy_path) + 2];

    if (copy)
        fclose(copy);
    copy = NULL;
    if (!path)
        return;
    if (path != copy_path)
        snprintf(copy_path, sizeof(copy_path), "%s", path);
    snprintf(old, sizeof(old), "%s.1", copy_path);
    rename(copy_path, old);         /* the last run's, or the first 2 MB */
    copy = fopen(copy_path, "w");
}

static void copy_line(void)
{
    struct timespec ts;

    if (!copy)
        return;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(copy, "[%8ld] %s\n", (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000, line);
    if (ftell(copy) >= COPY_MAX)
        console_log_copy(copy_path);
}

const char *console_log_source(void)
{
    return source;
}

static void count_controllers(void)
{
    const char *p;

    if (strstr(line, "ConnectedDeviceStatus: count=")) {
        rows = taken = 0;
    } else if ((p = strstr(line, "[Pss]   [")) != NULL && p[10] == ']' && (p[9] == 'o' || p[9] == ' ')) {
        taken += p[9] == 'o';
        if (++rows == CONSOLE_MAX)
            controllers = taken;
    }
}

int console_log_controllers(void)
{
    return fd >= 0 ? controllers : -1;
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
            } else if (!heard && !avoid_server && now_s() - opened_at >= SILENT_S &&
                       strcmp(source, "/dev/klog") != 0) {
                close(fd);
                fd = -1;
                source = NULL;
                avoid_server = true;
                retry_at = 0;
            }
            return false;
        }
        heard = true;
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

/* Whether the line names the device, as 0x5030d, 0x000000000005030d or 328461. */
static bool names(const char *s, uint32_t id)
{
    char text[12];

    for (int hex = 0; hex < 2; hex++) {
        size_t len = (size_t)snprintf(text, sizeof(text), hex ? "%x" : "%u", (unsigned)id);
        for (const char *p = s; (p = strstr(p, text)) != NULL; p++) {
            const char *before = p;
            if (isxdigit((unsigned char)p[len]))
                continue;
            while (before > s && before[-1] == '0')
                before--;
            if (hex ? before > s && (before[-1] == 'x' || before[-1] == 'X')
                    : before == s || !isxdigit((unsigned char)before[-1]))
                return true;
        }
    }
    return false;
}

/* The events that end a controller, word for word. A looser search does harm:
 * the login manager also names the device in steps such as
 * "[disconnectDeviceAfterLogout] resultJson = ...", which it goes through each
 * time a user is picked. */
static bool says_gone(const char *s)
{
    static const char *const events[] = {
        "SCE_MBUS_EVENT_DEVICE_REMOVED", "SCE_MBUS_EVENT_DEVICE_DELETED",
        "event=DEVICE_REMOVED", "event=DEVICE_DELETED", "eventType=DeviceRemoved ",
        "eventId=2 REMOVED", "Receive device disconnect event",
        /* What the PS5 does to a controller that it turns off, such as one whose
         * user picker was left. It has no other effect on a virtual one. */
        "sceMbusDisconnectDevice(",
    };

    for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); i++)
        if (strstr(s, events[i]))
            return true;
    return false;
}

/* A row of the table: "[CIM] [0] 0x<device> 0x<user> ...". */
static bool table_row(const char *s, uint32_t *id, uint32_t *user)
{
    const char *p = strstr(s, "[CIM] [");
    char *end;

    if (!p || !isdigit((unsigned char)p[7]) || !(p = strstr(p, "0x")))
        return false;
    *id = (uint32_t)strtoull(p, &end, 16);
    if (!(p = strstr(end, "0x")))
        return false;
    *user = (uint32_t)strtoull(p, NULL, 16);
    return true;
}

/* Users have large numbers; 0, 0xfe, 0xff and -1 stand for nobody. */
static int32_t real_user(uint32_t user)
{
    return user < 0x100 || user >= 0xFFFFFF00u ? 0 : (int32_t)user;
}

/* Whether the line tells who has a controller, or that it is gone. */
static bool read_news(ConsoleNews *news, uint32_t *row_id)
{
    uint32_t user = 0;

    *row_id = 0;
    news->user = 0;
    news->event = CONSOLE_OWNER;
    if (table_row(line, row_id, &user) ||
        (strstr(line, "DEVICE_OWNER_CHANGED") && number_after(line, "UserId", &user))) {
        news->user = real_user(user);
        return true;
    }
    news->event = CONSOLE_GONE;
    return says_gone(line);
}

static bool names_any(const char *s, const uint32_t *devices, int n)
{
    for (int i = 0; i < n; i++)
        if (names(s, devices[i]))
            return true;
    return false;
}

/* Whether the line is the result of a check: see above. */
static bool read_check(ConsoleNews *news)
{
    static uint32_t checked;
    char key[48];
    const char *p;

    if (strstr(line, "EVENT_DEVICE_STATUS_UPDATED") && strstr(line, "[type=7]")) {
        if (!number_after(line, "DeviceId", &checked))
            checked = 0;
        return false;
    }
    if (!checked || !strstr(line, "DeviceSerialIdInfoJson"))
        return false;
    snprintf(key, sizeof(key), "\"DeviceId\":%u,\"DeviceSerialId\":\"", (unsigned)checked);
    news->device = checked;
    news->user = 0;
    checked = 0;
    if (!(p = strstr(line, key)))
        return false;
    p += strlen(key);
    p += strspn(p, "0");
    news->event = *p == '"' ? CONSOLE_UNCHECKED : CONSOLE_CHECKED;
    return true;
}

bool console_log_next(const uint32_t *devices, int n, ConsoleNews *news)
{
    if (!open_log())
        return false;
    for (int lines = 0; lines < LINES_AT_ONCE && next_line(); lines++) {
        uint32_t row_id;

        /* Our own messages come back through the same log. */
        if (strstr(line, "[AnyController]"))
            continue;
        copy_line();
        count_controllers();
        if ((strstr(line, "SCE_MBUS_EVENT_DEVICE_ADDED") || strstr(line, "sceMbusDisconnectDevice(")) &&
            !names_any(line, devices, n)) {
            const char *id = strstr(line, "0x");
            news->event = strstr(line, "ADDED") ? CONSOLE_ADDED : CONSOLE_LEAVING;
            news->device = id ? (uint32_t)strtoull(id, NULL, 16) : 0;
            news->user = 0;
            return true;
        }
        if (read_check(news))
            return true;
        if (strstr(line, "SCE_MBUS_EVENT_BT_UNKNOWN_DEVICE")) {
            news->event = CONSOLE_UNKNOWN;
            news->device = 0;
            news->user = 0;
            return true;
        }
        if (!read_news(news, &row_id))
            continue;
        for (int i = 0; i < n; i++)
            if (row_id ? row_id == devices[i] : names(line, devices[i])) {
                news->device = devices[i];
                return true;
            }
    }
    if (copy)
        fflush(copy);
    return false;
}
