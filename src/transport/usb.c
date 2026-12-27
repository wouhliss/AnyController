/*
 * USB transport over FreeBSD ugen nodes (see usb.h).
 */

#include "../../include/transport/usb.h"
#include "../../include/controller.h"
#include "../../include/controllers/usb_hid.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#include <ps5/klog.h>

#define REJECT_MAX  32
#define NAME_LEN    16

#define VID_SONY           0x054C
#define PID_DUALSENSE      0x0CE6
#define PID_DUALSENSE_EDGE 0x0DF2

static UsbDevice usb_devices[USB_MAX_DEVICES];

/* Devices whose descriptor we read and that no driver supports. Rebuilt on
 * every scan from the nodes still present, so a reused address is retried.
 * Keeps the fast rescan from re-opening the PS5's internal USB devices. */
static struct {
    char name[NAME_LEN];
    bool dualsense;
} rejected[REJECT_MAX];
static int  rejected_count;
static int  dualsense_count = -1;       /* on a cable at the last scan, -1: none made yet */
static bool dualsense_moved;

int usb_init(void)
{
    memset(usb_devices, 0, sizeof(usb_devices));
    rejected_count = 0;
    return 0;
}

static bool is_held(const char *name)
{
    for (int i = 0; i < USB_MAX_DEVICES; i++)
        if (usb_devices[i].active && strcmp(usb_devices[i].name, name) == 0)
            return true;
    return false;
}

static void reject(const char *name, bool dualsense)
{
    if (rejected_count == REJECT_MAX)
        return;
    snprintf(rejected[rejected_count].name, NAME_LEN, "%s", name);
    rejected[rejected_count++].dualsense = dualsense;
}

/* Paired by cable, a DualSense connects over Bluetooth once it is unplugged. */
static void note_dualsense(void)
{
    int n = 0;

    for (int i = 0; i < rejected_count; i++)
        n += rejected[i].dualsense;
    if (dualsense_count >= 0 && n != dualsense_count)
        dualsense_moved = true;
    dualsense_count = n;
}

bool usb_dualsense_moved(void)
{
    bool moved = dualsense_moved;

    dualsense_moved = false;
    return moved;
}

/* ---- recognising controllers by their interface --------------------------- */

#define VID_NINTENDO    0x057E          /* theirs need a handshake: known ids only */
#define DESC_INTERFACE  0x04
#define DESC_ENDPOINT   0x05
#define DESC_HID        0x21
#define DESC_REPORT     0x22
#define SHORT_READ_OK   0x0004          /* USB_SHORT_XFER_OK, kernel-only in usbdi.h */

typedef struct {
    ControllerType type;            /* CTRL_TYPE_UNKNOWN: nothing for us */
    int iface_index, iface_number;
    int ep_in, ep_out;              /* interrupt endpoint numbers, 0: none */
    int report_desc_len;
} Match;

static ControllerType interface_type(const uint8_t *d)
{
    uint8_t cls = d[5], sub = d[6], proto = d[7];
    if (cls == 0xFF && sub == 0x5D && proto == 0x01) return CTRL_TYPE_XBOX_360;
    if (cls == 0xFF && sub == 0x47 && proto == 0xD0) return CTRL_TYPE_XBOX_ONE;
    if (cls == 0x03 && proto == 0) return CTRL_TYPE_GENERIC_HID;   /* not a boot keyboard or mouse */
    return CTRL_TYPE_UNKNOWN;
}

/* Next interface of a kind we know after number `after` (in descriptor order,
 * -1 for the first), with its interrupt endpoints. */
static bool match_interface(const uint8_t *cfg, int len, int after, Match *m)
{
    bool inside = false;
    int index = -1;

    memset(m, 0, sizeof(*m));
    for (int i = 0; i + 2 <= len && cfg[i] >= 2 && i + cfg[i] <= len; i += cfg[i]) {
        const uint8_t *d = &cfg[i];
        if (d[1] == DESC_INTERFACE && d[0] >= 9) {
            if (d[3] != 0) {            /* only alternate setting 0 */
                inside = false;
                continue;
            }
            index++;
            if (m->type != CTRL_TYPE_UNKNOWN && m->ep_in)
                break;                  /* complete */
            memset(m, 0, sizeof(*m));
            m->type = index > after ? interface_type(d) : CTRL_TYPE_UNKNOWN;
            m->iface_index = index;
            m->iface_number = d[2];
            inside = m->type != CTRL_TYPE_UNKNOWN;
        } else if (inside && d[1] == DESC_HID && d[0] >= 9 && d[6] == DESC_REPORT) {
            m->report_desc_len = d[7] | (d[8] << 8);
        } else if (inside && d[1] == DESC_ENDPOINT && d[0] >= 7 && (d[3] & 3) == 3) {
            if ((d[2] & 0x80) && !m->ep_in)
                m->ep_in = d[2] & 0x0F;
            else if (!(d[2] & 0x80) && !m->ep_out)
                m->ep_out = d[2] & 0x0F;
        }
    }
    return m->type != CTRL_TYPE_UNKNOWN && m->ep_in;
}

/* A HID gamepad the PS5 has no use for by itself. Left alone: anything that is
 * not a "Game Pad" (keyboards, wheels, flight sticks), and pads licensed for
 * PlayStation, which the PS5 already supports. Those answer its authentication
 * reports, 0xF0 to 0xF2, whatever their maker. */
static bool is_foreign_gamepad(const uint8_t *d, int len)
{
    uint32_t page = 0, usage = 0;
    bool gamepad = false, auth_f0 = false, auth_f1 = false;

    for (int i = 0; i < len; ) {
        int size = d[i] & 3, type = (d[i] >> 2) & 3, tag = d[i] >> 4;
        uint32_t v = 0;

        if (d[i] == 0xFE) {             /* long item */
            if (i + 1 >= len) break;
            i += 3 + d[i + 1];
            continue;
        }
        if (size == 3) size = 4;
        if (i + 1 + size > len) break;
        for (int k = 0; k < size; k++)
            v |= (uint32_t)d[i + 1 + k] << (8 * k);
        i += 1 + size;

        if (type == 1 && tag == 0x0) page = v;
        else if (type == 1 && tag == 0x8) { auth_f0 |= v == 0xF0; auth_f1 |= v == 0xF1; }
        else if (type == 2 && tag == 0x0) usage = size == 4 ? v : (page << 16) | v;
        else if (type == 0) {
            if (tag == 0xA && v == 1 && usage == 0x00010005) gamepad = true;
            usage = 0;
        }
    }
    return gamepad && !(auth_f0 && auth_f1);
}

static int read_report_desc(int cfd, const Match *m, uint8_t *out)
{
    struct usb_ctl_request rq;
    int len = m->report_desc_len < USB_REPORT_DESC_MAX ? m->report_desc_len : USB_REPORT_DESC_MAX;

    if (len <= 0) return 0;
    memset(&rq, 0, sizeof(rq));
    rq.ucr_data = out;
    rq.ucr_flags = SHORT_READ_OK;
    rq.ucr_request.bmRequestType = UT_READ_INTERFACE;
    rq.ucr_request.bRequest = UR_GET_DESCRIPTOR;
    USETW2(rq.ucr_request.wValue, DESC_REPORT, 0);
    USETW(rq.ucr_request.wIndex, m->iface_number);
    USETW(rq.ucr_request.wLength, len);
    if (ioctl(cfd, USB_DO_REQUEST, &rq) != 0) return 0;
    return rq.ucr_actlen < len ? rq.ucr_actlen : len;
}

/* The driver for a device with no driver of its own. Only reads descriptors. */
static const ControllerDriver *match_driver(int cfd, uint16_t vid, uint16_t pid,
                                            Match *m, uint8_t *desc, int *desc_len)
{
    static uint8_t cfg[1024];
    struct usb_gen_descriptor gd;

    *desc_len = 0;
    memset(&gd, 0, sizeof(gd));
    gd.ugd_data = cfg;
    gd.ugd_maxlen = sizeof(cfg);
    gd.ugd_config_index = 0;
    if (ioctl(cfd, USB_GET_FULL_DESC, &gd) != 0)
        return NULL;
    int len = gd.ugd_actlen < sizeof(cfg) ? gd.ugd_actlen : (int)sizeof(cfg);

    /* Dongles often have a keyboard or mouse beside the gamepad. */
    bool ds4 = usb_hid_is_ds4(vid, pid);
    for (int after = -1; match_interface(cfg, len, after, m); after = m->iface_index) {
        if (m->type != CTRL_TYPE_GENERIC_HID)
            return controller_driver_find_by_type(m->type);
        if ((vid == VID_SONY && !ds4) || vid == VID_NINTENDO)
            continue;
        *desc_len = read_report_desc(cfd, m, desc);
        if (ds4 || is_foreign_gamepad(desc, *desc_len))
            return controller_driver_find_by_type(m->type);
    }
    *desc_len = 0;
    return NULL;
}

static int open_endpoint(const char *name, int ep, int flags)
{
    char path[64];
    if (!ep) return -1;
    snprintf(path, sizeof(path), "/dev/usb/%s.%d", name, ep);
    return open(path, flags | O_NONBLOCK);
}

/* -------------------------------------------------------------------------- */

static int try_open(const char *name, Controller *ctrl)
{
    char path[64];
    snprintf(path, sizeof(path), "/dev/usb/%s.0", name);

    int cfd = open(path, O_RDWR);
    if (cfd < 0) return -1;

    struct usb_device_descriptor dd;
    memset(&dd, 0, sizeof(dd));
    if (ioctl(cfd, USB_GET_DEVICE_DESC, &dd) != 0) {
        close(cfd);
        return -1;
    }
    uint16_t vid = UGETW(dd.idVendor);
    uint16_t pid = UGETW(dd.idProduct);

    static uint8_t desc[USB_REPORT_DESC_MAX];
    int desc_len = 0;
    Match m;
    memset(&m, 0, sizeof(m));

    const ControllerDriver *drv = controller_driver_find(vid, pid);
    bool by_interface = !drv;
    if (by_interface)
        drv = match_driver(cfd, vid, pid, &m, desc, &desc_len);
    if (!drv) {
        reject(name, vid == VID_SONY && (pid == PID_DUALSENSE || pid == PID_DUALSENSE_EDGE));
        close(cfd);
        return -1;
    }

    UsbDevice *slot = NULL;
    for (int i = 0; i < USB_MAX_DEVICES; i++)
        if (!usb_devices[i].active) { slot = &usb_devices[i]; break; }
    if (!slot) {
        close(cfd);
        return -1;
    }

    if (m.type == CTRL_TYPE_XBOX_ONE) {
        /* The PS5 enumerates these but never configures them. */
        int config = 0;
        if (ioctl(cfd, USB_SET_CONFIG, &config) != 0)
            klog_printf("[AnyController] usb %s: set config errno=%d\n", name, errno);
    }

    int iface = m.iface_index;
    ioctl(cfd, USB_IFACE_DRIVER_DETACH, &iface);
    iface = m.iface_index;
    if (ioctl(cfd, USB_CLAIM_INTERFACE, &iface) != 0)
        klog_printf("[AnyController] usb %s: claim interface errno=%d\n", name, errno);

    /* ugen exposes each direction of an endpoint separately and refuses an
     * open in a direction the endpoint lacks (EPERM), so probe for the first
     * IN and first OUT endpoint instead of assuming one bidirectional ep. */
    int in_fd = -1, out_fd = -1, in_ep = 0, out_ep = 0;
    if (by_interface) {
        in_ep = m.ep_in;
        out_ep = m.ep_out;
        in_fd = open_endpoint(name, in_ep, O_RDONLY);
        out_fd = open_endpoint(name, out_ep, O_WRONLY);
    }
    for (int ep = 1; ep <= USB_MAX_ENDPOINT && in_fd < 0 && !by_interface; ep++) {
        snprintf(path, sizeof(path), "/dev/usb/%s.%d", name, ep);
        in_fd = open(path, O_RDONLY | O_NONBLOCK);
        in_ep = ep;
    }
    for (int ep = 1; ep <= USB_MAX_ENDPOINT && out_fd < 0 && !by_interface; ep++) {
        snprintf(path, sizeof(path), "/dev/usb/%s.%d", name, ep);
        out_fd = open(path, O_WRONLY | O_NONBLOCK);
        out_ep = ep;
    }
    if (in_fd < 0) {
        klog_printf("[AnyController] usb %s: no readable endpoint, skipping device\n", name);
        if (out_fd >= 0) close(out_fd);
        close(cfd);
        reject(name, false);
        return -1;
    }
    int one = 1;
    ioctl(in_fd, USB_SET_RX_SHORT_XFER, &one);
    klog_printf("[AnyController] usb %s: IN ep%d, OUT %s%d\n", name, in_ep,
                out_fd >= 0 ? "ep" : "none ", out_fd >= 0 ? out_ep : 0);

    slot->ctrl_fd    = cfd;
    slot->in_fd      = in_fd;
    slot->out_fd     = out_fd;
    slot->vendor_id  = vid;
    slot->product_id = pid;
    slot->report_desc_len = desc_len;
    memcpy(slot->report_desc, desc, sizeof(desc));
    snprintf(slot->name, NAME_LEN, "%s", name);
    slot->active     = true;

    ctrl->driver    = drv;
    ctrl->fd        = in_fd;
    ctrl->state     = CTRL_STATE_CONNECTING;

    klog_printf("[AnyController] usb %s: opened %s (%04x:%04x)\n",
                name, drv->name, vid, pid);
    return 0;
}

int usb_open_next_controller(Controller *ctrl)
{
    DIR *d = opendir("/dev");
    if (!d) return -1;

    static __typeof__(rejected) prev;
    int  prev_count = rejected_count;
    memcpy(prev, rejected, sizeof(prev));
    rejected_count = 0;

    int result = -1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "ugen", 4) != 0) continue;
        const char *name = e->d_name + 4;

        int before = 0;
        while (before < prev_count && strcmp(prev[before].name, name) != 0)
            before++;
        if (before < prev_count) {
            reject(name, prev[before].dualsense);
            continue;
        }
        if (result == 0 || is_held(name)) continue;
        if (try_open(name, ctrl) == 0) result = 0;
    }
    closedir(d);
    if (result != 0)            /* else some were not looked at */
        note_dualsense();
    return result;
}

int usb_read_report(int fd, uint8_t *buf, int max_len)
{
    int n = read(fd, buf, max_len);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
        return -1;
    }
    return n;
}

static UsbDevice *find_by_in_fd(int fd)
{
    for (int i = 0; i < USB_MAX_DEVICES; i++)
        if (usb_devices[i].active && usb_devices[i].in_fd == fd)
            return &usb_devices[i];
    return NULL;
}

const UsbDevice *usb_device(int fd)
{
    return find_by_in_fd(fd);
}

int usb_write_report(int fd, const uint8_t *buf, int len)
{
    UsbDevice *dev = find_by_in_fd(fd);
    if (!dev || dev->out_fd < 0) return -1;
    int n = write(dev->out_fd, buf, len);
    if (n < 0) return -1;
    return n;
}

static void close_device(UsbDevice *dev)
{
    close(dev->in_fd);
    if (dev->out_fd >= 0) close(dev->out_fd);
    close(dev->ctrl_fd);
    dev->active = false;
}

void usb_close_device(int fd)
{
    UsbDevice *dev = find_by_in_fd(fd);
    if (dev) close_device(dev);
}

void usb_shutdown(void)
{
    for (int i = 0; i < USB_MAX_DEVICES; i++)
        if (usb_devices[i].active)
            close_device(&usb_devices[i]);
}
