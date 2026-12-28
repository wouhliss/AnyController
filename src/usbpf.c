/*
 * usbpf (see usbpf.h).
 *
 * FreeBSD's usbdump sees every USB transfer through /dev/bpf and a "usbusN"
 * interface for each bus. That is a part of the kernel, which cannot be added on a
 * PS5. But the PS4 did have /dev/bpf, and a node that is missing in /dev may only be
 * hidden there. So it is asked for in four places:
 *
 *   - the kernel's settings of bpf;
 *   - its list of interfaces that can be made, with "usbus" if usbpf is in it;
 *   - its list of all devices, which leaves out nothing that is hidden;
 *   - a /dev of our own, in which nothing is hidden, if that list has a bpf.
 *
 * If it is there it is tried: how many transfers are seen on each endpoint is
 * counted. Their contents are not kept.
 */

#include "../include/usbpf.h"
#include "bluetooth/log.h"
#include "bluetooth/util.h"

#include <sys/types.h>
#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <net/if.h>
#include <net/bpf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <dev/usb/usb_pf.h>

_Static_assert(sizeof(dev_t) == 4, "the kernel takes 4 bytes");

#define LISTEN_MS   1500
#define DEVICES    16384    /* device numbers looked at */
#define BUS        "usbus0" /* the chip is /dev/ugen0.2 */

static void settings(void)
{
    static const char *const names[] = { "net.bpf.bufsize", "net.bpf.maxbufsize", "debug.bpf_bufsize" };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        long value = 0;
        size_t len = sizeof(value);
        if (sysctlbyname(names[i], &value, &len, NULL, 0) == 0)
            log_line("usbpf: the kernel has %s = %ld", names[i], value);
        else
            log_line("usbpf: no setting %s (errno %d)", names[i], errno);
    }
}

/* Whether "usbus" is among the interfaces that can be made. */
static bool cloners(int s)
{
    char names[64][IFNAMSIZ], text[512] = "";
    struct if_clonereq req;
    bool usbus = false;

    memset(names, 0, sizeof(names));
    memset(&req, 0, sizeof(req));
    req.ifcr_count = 64;
    req.ifcr_buffer = names[0];
    if (ioctl(s, SIOCIFGCLONERS, &req) != 0) {
        log_line("usbpf: the kinds of interfaces cannot be listed (errno %d)", errno);
        return false;
    }
    for (int i = 0; i < req.ifcr_total && i < 64; i++) {
        size_t at = strlen(text);
        names[i][IFNAMSIZ - 1] = '\0';
        usbus |= strcmp(names[i], "usbus") == 0;
        snprintf(text + at, sizeof(text) - at, " %s", names[i]);
    }
    log_line("usbpf: %d kinds of interfaces:%s", req.ifcr_total, text);
    return usbus;
}

static bool has_interface(int s, const char *name)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name);
    return ioctl(s, SIOCGIFFLAGS, &ifr) == 0;
}

/* The kernel's own list of devices. Returns whether bpf is among them. */
static bool devices(void)
{
    char text[600] = "";
    int total = 0;
    bool bpf = false;

    for (dev_t dev = 1; dev < DEVICES; dev++) {
        char name[128] = "";
        size_t len = sizeof(name) - 1, at = strlen(text);
        if (sysctlbyname("kern.devname", name, &len, &dev, sizeof(dev)) != 0 || !name[0])
            continue;
        total++;
        if (strncmp(name, "bpf", 3) == 0)
            bpf = true;
        else if (strncmp(name, "bt", 2) != 0 && strncmp(name, "bluetooth", 9) != 0 &&
                 strcmp(name, "ugen0.2") != 0 && strstr(name, "0.2.") == NULL)
            continue;
        snprintf(text + at, sizeof(text) - at, " %s", name);
    }
    if (total)
        log_line("usbpf: the kernel has %d devices, bpf is %s them. About Bluetooth:%s", total,
                 bpf ? "AMONG" : "not among", text[0] ? text : " none");
    else
        log_line("usbpf: the kernel does not tell its devices (errno %d)", errno);
    return bpf;
}

static int open_bpf(const char *dir)
{
    char path[160];

    for (int i = -1; i < 4; i++) {
        int fd;
        if (i < 0)
            snprintf(path, sizeof(path), "%s/bpf", dir);
        else
            snprintf(path, sizeof(path), "%s/bpf%d", dir, i);
        fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            log_line("usbpf: opened %s", path);
            return fd;
        }
    }
    return -1;
}

/* A /dev without rules: everything the kernel has is in it. */
static int open_hidden(const char *dir)
{
    char mount_at[128], type[] = "fstype", devfs[] = "devfs", where[] = "fspath";
    struct iovec iov[4];
    int fd, why;

    snprintf(mount_at, sizeof(mount_at), "%s/dev", dir);
    mkdir(mount_at, 0700);
    iov[0].iov_base = type;     iov[0].iov_len = sizeof(type);
    iov[1].iov_base = devfs;    iov[1].iov_len = sizeof(devfs);
    iov[2].iov_base = where;    iov[2].iov_len = sizeof(where);
    iov[3].iov_base = mount_at; iov[3].iov_len = strlen(mount_at) + 1;
    if (nmount(iov, 4, 0) != 0) {
        log_line("usbpf: no /dev of our own (errno %d)", errno);
        rmdir(mount_at);
        return -1;
    }
    fd = open_bpf(mount_at);
    why = errno;
    if (fd < 0)
        log_line("usbpf: not in a /dev of our own either (errno %d)", why);
    if (unmount(mount_at, 0) != 0 && unmount(mount_at, MNT_FORCE) != 0)
        log_line("usbpf: %s is still mounted (errno %d)", mount_at, errno);
    else
        rmdir(mount_at);
    return fd;
}

static void listen_to_bus(int fd, int s, bool can_make)
{
    unsigned size = 1 << 16, on = 1, finished[256] = { 0 }, all = 0;
    struct ifreq ifr;
    bool made = false;
    char text[400] = "";
    char *buf;
    long end;

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", BUS);
    if (!has_interface(s, BUS)) {
        if (!can_make || ioctl(s, SIOCIFCREATE, &ifr) != 0) {
            log_line("usbpf: there is no %s%s", BUS, can_make ? " and it cannot be made" : "");
            return;
        }
        made = true;
    }
    ioctl(fd, BIOCSBLEN, &size);
    if (ioctl(fd, BIOCSETIF, &ifr) != 0 || ioctl(fd, BIOCGBLEN, &size) != 0 || !(buf = malloc(size))) {
        log_line("usbpf: %s cannot be listened to (errno %d)", BUS, errno);
    } else {
        ioctl(fd, BIOCIMMEDIATE, &on);
        for (end = now_ms() + LISTEN_MS; now_ms() < end;) {
            ssize_t n = read(fd, buf, size);
            if (n <= 0) {
                usleep(2000);
                continue;
            }
            for (ssize_t at = 0; at + (ssize_t)sizeof(struct bpf_hdr) <= n;) {
                struct bpf_hdr head;
                struct usbpf_pkthdr usb;
                memcpy(&head, buf + at, sizeof(head));
                if (!head.bh_hdrlen || at + head.bh_hdrlen + (ssize_t)head.bh_caplen > n)
                    break;
                all++;
                if (head.bh_caplen >= sizeof(usb)) {
                    memcpy(&usb, buf + at + head.bh_hdrlen, sizeof(usb));
                    if (usb.up_address == 2 && usb.up_type == USBPF_XFERTAP_DONE)
                        finished[usb.up_endpoint & 0xFF]++;
                }
                at += (ssize_t)BPF_WORDALIGN(head.bh_hdrlen + head.bh_caplen);
            }
        }
        free(buf);
        for (int i = 0; i < 256; i++)
            if (finished[i])
                snprintf(text + strlen(text), sizeof(text) - strlen(text), " %#04x: %u", i, finished[i]);
        log_line("usbpf: IT WORKS: %u records in %d ms, the chip's by endpoint:%s", all, LISTEN_MS,
                 text[0] ? text : " none");
    }
    if (made)
        ioctl(s, SIOCIFDESTROY, &ifr);
}

void usbpf_look(const char *dir)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0), fd;
    bool usbus, listed;

    settings();
    usbus = s >= 0 && cloners(s);
    log_line("usbpf: %s %s", BUS, s >= 0 && has_interface(s, BUS) ? "is there" : "is not there");
    listed = devices();
    fd = open_bpf("/dev");
    if (fd < 0 && listed)
        fd = open_hidden(dir);
    if (fd >= 0 && s >= 0)
        listen_to_bus(fd, s, usbus);
    else
        log_line("usbpf: this kernel %s", listed ? "has bpf, but it cannot be opened" : "has no bpf that can be found");
    if (fd >= 0)
        close(fd);
    if (s >= 0)
        close(s);
}
