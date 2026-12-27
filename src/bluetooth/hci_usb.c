#include "evstream.h"
#include "hci_usb.h"
#include "log.h"
#include "usb_desc.h"
#include "util.h"

#include <sys/ioctl.h>
#include <sys/types.h>

#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Where the Bluetooth chip may be: ugen0.2 on every console seen so far
 * (MediaTek and Marvell/NXP alike); the others as programs that run on
 * both chips also look. */
static const char *const k_nodes[] = { "/dev/ugen0.2", "/dev/ugen0.3", "/dev/ugen1.2", "/dev/ugen0.1" };
#define NODE        (g_ctx.node[0] ? g_ctx.node : k_nodes[0])

/* The endpoints are read from the chip's configuration descriptor. These are
 * a layout used only if the descriptor cannot be read: on a PS5 fat with
 * firmware 10.01 it is wrong (events come on
 * 0x81 and ACL on 0x82), which is why the descriptor is trusted instead. */
#define EP_EVENTS_DEFAULT   0x82
#define EP_ACL_IN_DEFAULT   0x81
#define EP_ACL_OUT_DEFAULT  0x01
#define MPS_EVENTS_DEFAULT  16

/* Reads kept pending to win packets from the system's driver. The kernel
 * caps the transfers one process may have open (around 65).
 *
 * AnyController: a read that was started is NEVER cancelled. All reads of an
 * endpoint share one queue in the kernel, the system driver's too, and to take
 * one out the USB host controller driver resets the endpoint and fails every
 * read that is queued in the hardware ("nuke remaining buffered transfers" in
 * FreeBSD's xhci_configure_msg()). The system's driver does not get over that:
 * from then on it hears nothing its controllers send, a DualSense that connects
 * is an "unknown device", and only a restart helps. Measured by BlueV on this
 * chip: 1 event read (never the one in the hardware) does no harm, 4 do, and so
 * does a single ACL read, even if they never receive a packet.
 * So a read that is not wanted any more is left to finish: ACL reads by the
 * input of our pads, event reads by the replies to harmless commands. */
#define N_EVENT_RD  24
#define N_ACL_RD    20
#define T_DRAIN_REPLY 8         /* ms to wait for one of those replies: the system may get it */
#define DRAIN_TRIES 120
#define T_CLOSE     200         /* ms to finish them at the end */
#define OP_READ_BUFFER_SIZE 0x1005
#define ACL_BUF     HCI_PKT_MAX

#define X_ACL_OUT   (N_EVENT_RD + N_ACL_RD)
#define X_ACL_OUT2  (X_ACL_OUT + 1)     /* the chip's second bulk OUT, tried if the first never finishes */
#define N_XFER      (X_ACL_OUT2 + 1)

#define RING        64

typedef struct {
    unsigned char pkt[RING][HCI_PKT_MAX];
    int len[RING];
    int head, count;
} ring;

typedef struct {
    int fd;
    struct usb_fs_endpoint ep[N_XFER];
    void *bufp[N_XFER][1];
    uint32_t lenp[N_XFER][1];
    unsigned char buf[N_XFER][ACL_BUF];
    unsigned char busy[N_XFER];
    int n_event, n_acl;             /* reads actually opened */
    long t_topup;                   /* when the missing reads were last tried again */
    int dead;                       /* the device went away */
    ring events, acl;

    /* The HCI function in use and its endpoints. */
    int iface;                      /* its interface number: where commands go */
    uint8_t ep_events, ep_acl_in, ep_acl_out, ep_acl_out2;
    int out_idx;                    /* the OUT transfer in use: X_ACL_OUT or X_ACL_OUT2 */
    int out2_open;
    int out_done_logged;
    int ev_read_len;                /* one packet of the events endpoint */
    evstream es;
    long yield_until;               /* event reads left to the system until then */
    int acl_want;                   /* AnyController: ACL reads to keep pending */
    int ev_want;                    /* event reads to keep pending: none when idle */
    int ev_len;                     /* length asked of each event read */

    char node[16];                  /* the device node in use */

    unsigned ev_done;               /* event reads that finished */
    unsigned drain_seen;            /* ... when the last drain command was sent */
    long t_drain;
    int drain_tries;
} usb_ctx;

static usb_ctx g_ctx;

/* ---- packet rings -------------------------------------------------------- */

static void ring_put(ring *r, const unsigned char *p, int n)
{
    if (n > HCI_PKT_MAX) n = HCI_PKT_MAX;
    if (r->count == RING) {             /* full: the oldest goes */
        r->head = (r->head + 1) % RING;
        r->count--;
    }
    {
        int slot = (r->head + r->count) % RING;
        memcpy(r->pkt[slot], p, (size_t)n);
        r->len[slot] = n;
        r->count++;
    }
}

static int ring_get(ring *r, unsigned char *out, int max)
{
    int n;

    if (!r->count) return 0;
    n = r->len[r->head] < max ? r->len[r->head] : max;
    memcpy(out, r->pkt[r->head], (size_t)n);
    r->head = (r->head + 1) % RING;
    r->count--;
    return n;
}

/* ---- transfers ----------------------------------------------------------- */

static int xfer_open_quiet(usb_ctx *c, int index, int ep_addr, int size)
{
    struct usb_fs_open op;

    memset(&op, 0, sizeof op);
    op.ep_index = (uint8_t)index;
    op.ep_no = (uint8_t)ep_addr;
    op.max_bufsize = (uint32_t)size;
    op.max_frames = 1;
    return ioctl(c->fd, USB_FS_OPEN, &op) == 0;
}

static int xfer_open(usb_ctx *c, int index, int ep_addr, int size)
{
    struct usb_fs_open op;

    memset(&op, 0, sizeof op);
    op.ep_index = (uint8_t)index;
    op.ep_no = (uint8_t)ep_addr;
    op.max_bufsize = (uint32_t)size;
    op.max_frames = 1;
    if (ioctl(c->fd, USB_FS_OPEN, &op) != 0) {
        log_line("usb: open endpoint %#x as transfer %d: errno %d", ep_addr, index, errno);
        return 0;
    }
    return 1;
}

static int xfer_start(usb_ctx *c, int index, int length)
{
    struct usb_fs_start st;

    c->lenp[index][0] = (uint32_t)length;
    c->ep[index].nFrames = 1;
    c->ep[index].aFrames = 0;
    c->ep[index].status = 0;
    memset(&st, 0, sizeof st);
    st.ep_index = (uint8_t)index;
    if (ioctl(c->fd, USB_FS_START, &st) != 0) {
        log_line("usb: start transfer %d: errno %d", index, errno);
        if (errno == ENXIO || errno == ENODEV || errno == EIO || errno == EBADF) c->dead = 1;
        return 0;
    }
    c->busy[index] = 1;
    return 1;
}

/* A finished read ends on a short packet, so it holds whole HCI packets
 * unless the system's read took the start of one: a trailing part that
 * does not add up is dropped. */
static void event_done(void *ctx, const uint8_t *ev, int len)
{
    usb_ctx *c = ctx;

    ring_put(&c->events, ev, len);
}

static void split_read(usb_ctx *c, int index)
{
    const unsigned char *p = c->buf[index];
    int n = (int)c->lenp[index][0], off = 0;

    if (index < N_EVENT_RD) {           /* a piece of the event stream */
        evstream_feed(&c->es, p, n, now_ms(), event_done, c);
        return;
    }
    while (off + 4 <= n) {              /* ACL: whole packets */
        int total = 4 + (int)le16(p + off + 2);
        if (off + total > n) {
            ring_put(&c->acl, p + off, n - off);
            break;
        }
        ring_put(&c->acl, p + off, total);
        off += total;
    }
}

static int reap(usb_ctx *c)
{
    struct usb_fs_complete done;
    int any = 0;

    for (;;) {
        memset(&done, 0, sizeof done);
        if (ioctl(c->fd, USB_FS_COMPLETE, &done) != 0) break;
        any = 1;
        if (done.ep_index >= N_XFER) continue;
        c->busy[done.ep_index] = 0;
        if (done.ep_index == X_ACL_OUT || done.ep_index == X_ACL_OUT2) {
            if (c->ep[done.ep_index].status)
                log_line("usb: ACL out status %u", (unsigned)c->ep[done.ep_index].status);
            else if (!c->out_done_logged) {
                c->out_done_logged = 1;
                log_line("usb: first ACL packet written on endpoint %#x",
                         done.ep_index == X_ACL_OUT ? c->ep_acl_out : c->ep_acl_out2);
            }
            continue;
        }
        if (done.ep_index < N_EVENT_RD) c->ev_done++;
        if (c->ep[done.ep_index].status == 0 && c->ep[done.ep_index].aFrames) split_read(c, done.ep_index);
    }
    return any;
}

/* If the controller was opened with fewer reads than wanted (another payload
 * still held some of its transfers), the missing ones are asked for again
 * every few seconds: when the other one lets go, this one recovers by itself
 * instead of running thin until it is restarted. */
static void topup_reads(usb_ctx *c)
{
    long now = now_ms();
    int before_e = c->n_event, before_a = c->n_acl;

    if (c->n_event >= N_EVENT_RD && c->n_acl >= N_ACL_RD) return;
    if (now - c->t_topup < 5000) return;
    c->t_topup = now;
    while (c->n_event < N_EVENT_RD && xfer_open_quiet(c, c->n_event, c->ep_events, ACL_BUF)) c->n_event++;
    while (c->n_acl < N_ACL_RD && xfer_open_quiet(c, N_EVENT_RD + c->n_acl, c->ep_acl_in, ACL_BUF)) c->n_acl++;
    if (c->n_event != before_e || c->n_acl != before_a)
        log_line("usb: more reads opened: %d event and %d ACL (wanted %d and %d)", c->n_event, c->n_acl,
                 N_EVENT_RD, N_ACL_RD);
}

static int op_missing_reads(void *ctx)
{
    usb_ctx *c = ctx;

    return (N_EVENT_RD - c->n_event) + (N_ACL_RD - c->n_acl);
}

static void keep_reads_pending(usb_ctx *c)
{
    int i, yielding = now_ms() < c->yield_until;

    if (!yielding) topup_reads(c);
    for (i = 0; i < c->n_event && i < c->ev_want && !yielding; i++)
        if (!c->busy[i]) xfer_start(c, i, c->ev_len);
    for (i = 0; i < c->n_acl && i < c->acl_want; i++)
        if (!c->busy[N_EVENT_RD + i]) xfer_start(c, N_EVENT_RD + i, ACL_BUF);
}

/* ---- hci_ops ------------------------------------------------------------- */

static int op_cmd(void *ctx, unsigned opcode, const void *params, int plen)
{
    usb_ctx *c = ctx;
    struct usb_ctl_request req;
    unsigned char pkt[3 + 255];

    if (plen < 0 || plen > 255) return 0;
    put16(pkt, opcode);
    pkt[2] = (unsigned char)plen;
    if (plen) memcpy(pkt + 3, params, (size_t)plen);
    memset(&req, 0, sizeof req);
    req.ucr_data = pkt;
    req.ucr_request.bmRequestType = UT_WRITE_CLASS_DEVICE;
    req.ucr_request.bRequest = 0;
    USETW(req.ucr_request.wValue, 0);
    USETW(req.ucr_request.wIndex, c->iface);
    USETW(req.ucr_request.wLength, 3 + plen);
    if (ioctl(c->fd, USB_DO_REQUEST, &req) != 0) {
        log_line("usb: command %#06x: errno %d", opcode, errno);
        if (errno == ENXIO || errno == ENODEV || errno == EIO || errno == EBADF) c->dead = 1;
        return 0;
    }
    return 1;
}

static int op_acl_send(void *ctx, const unsigned char *pkt, int len)
{
    usb_ctx *c = ctx;
    long deadline = now_ms() + 500;

    if (len > ACL_BUF) return 0;
    while (c->busy[c->out_idx]) {
        reap(c);
        if (!c->busy[c->out_idx]) break;
        if (now_ms() >= deadline) {
            log_line("usb: ACL out still busy");
            return 0;
        }
        usleep(500);
    }
    memcpy(c->buf[c->out_idx], pkt, (size_t)len);
    return xfer_start(c, c->out_idx, len);
}

/* How many of the n reads from `first` on are pending. */
static int pending(const usb_ctx *c, int first, int n)
{
    int i, k = 0;

    for (i = 0; i < n; i++) k += c->busy[first + i] != 0;
    return k;
}

/* Finishes event reads that are not wanted any more: a command that changes
 * nothing, whose reply takes one of them, and the next when that has come. */
static void drain_events(usb_ctx *c)
{
    long now = now_ms();

    if ((c->ev_want > 0 && now >= c->yield_until) || !pending(c, 0, c->n_event)) {
        c->drain_tries = 0;
        return;
    }
    if (c->drain_tries && c->ev_done == c->drain_seen && now - c->t_drain < T_DRAIN_REPLY) return;
    if (c->drain_tries >= DRAIN_TRIES) {
        if (c->drain_tries++ == DRAIN_TRIES)
            log_line("usb: %d event reads could not be finished", pending(c, 0, c->n_event));
        return;
    }
    c->drain_tries++;
    c->drain_seen = c->ev_done;
    c->t_drain = now;
    op_cmd(c, OP_READ_BUFFER_SIZE, NULL, 0);
}

static int op_pump(void *ctx, int timeout_ms)
{
    usb_ctx *c = ctx;
    long deadline = now_ms() + timeout_ms;

    for (;;) {
        long left;
        int any;

        if (c->dead) return -1;
        keep_reads_pending(c);
        any = reap(c);
        drain_events(c);
        if (c->events.count || c->acl.count) return 1;
        if (any) continue;
        left = deadline - now_ms();
        if (left <= 0) return 0;
        /* With no read pending, nothing can come. */
        usleep(pending(c, 0, N_EVENT_RD + N_ACL_RD) ? 1000 : (useconds_t)left * 1000);
    }
}

/* For the reads started from now on. */
static void op_event_len(void *ctx, int n)
{
    usb_ctx *c = ctx;

    c->ev_len = n < 8 ? 8 : n > ACL_BUF ? ACL_BUF : n;
    log_line("usb: event reads of %d bytes", c->ev_len);
}

static void op_event_reads(void *ctx, int n)
{
    usb_ctx *c = ctx;

    c->ev_want = n < 0 ? 0 : n > N_EVENT_RD ? N_EVENT_RD : n;
    keep_reads_pending(c);              /* AnyController: queued before the command they are for */
}

/* AnyController: see hci_ops. */
static void op_acl_reads(void *ctx, int n)
{
    usb_ctx *c = ctx;

    c->acl_want = n < 0 ? 0 : n > N_ACL_RD ? N_ACL_RD : n;
    keep_reads_pending(c);
}

static int op_event_pending(void *ctx)
{
    usb_ctx *c = ctx;

    return pending(c, 0, c->n_event);
}

static int op_acl_pending(void *ctx)
{
    usb_ctx *c = ctx;

    return pending(c, N_EVENT_RD, c->n_acl);
}

/* Leaves the events to the system's driver for a while: ours are not renewed
 * until then, and those pending are finished (a DualSense reconnecting to the
 * console pages this controller, and only the system can answer it). */
static void op_yield(void *ctx, int ms)
{
    usb_ctx *c = ctx;

    c->yield_until = now_ms() + ms;
    /* The reply to the last command first: the chip takes one at a time. */
    c->t_drain = now_ms();
    c->drain_seen = c->ev_done;
    c->drain_tries = 1;
    log_line("usb: event reads left to the system for %d ms", ms);
}

static int op_next_event(void *ctx, unsigned char *out, int max)
{
    return ring_get(&((usb_ctx *)ctx)->events, out, max);
}

static int op_next_acl(void *ctx, unsigned char *out, int max)
{
    return ring_get(&((usb_ctx *)ctx)->acl, out, max);
}

static void op_close(void *ctx)
{
    usb_ctx *c = ctx;
    struct usb_fs_uninit un;
    long deadline;

    if (c->fd < 0) return;
    /* Closing cancels what is pending (see N_EVENT_RD), so it is finished first. */
    c->ev_want = c->acl_want = 0;
    for (deadline = now_ms() + T_CLOSE; !c->dead && now_ms() < deadline && pending(c, 0, N_EVENT_RD + N_ACL_RD);) {
        reap(c);
        drain_events(c);
        c->events.count = c->acl.count = 0;
        usleep(500);
        if (!pending(c, 0, N_EVENT_RD) && now_ms() > deadline - T_CLOSE / 2) break;     /* no more ACL to come */
    }
    log_line("usb: closed with %d event and %d ACL reads pending", pending(c, 0, N_EVENT_RD), pending(c, N_EVENT_RD, N_ACL_RD));
    memset(&un, 0, sizeof un);
    ioctl(c->fd, USB_FS_UNINIT, &un);
    close(c->fd);
    c->fd = -1;
}

/* The HCI function and endpoints to use, from the chip's own descriptor: the
 * first function in descriptor order. (The second one is where the system
 * runs the DualSense; the first was silent in every trial.) */
static int choose_endpoints(usb_ctx *c)
{
    struct usb_gen_descriptor gd;
    unsigned char cfg[512];
    hci_function f[HCI_FUNCTIONS_MAX];
    int n = 0, i;

    memset(&gd, 0, sizeof gd);
    gd.ugd_data = cfg;
    gd.ugd_maxlen = sizeof cfg;
    gd.ugd_config_index = 0xFF;                 /* the current configuration */
    if (ioctl(c->fd, USB_GET_FULL_DESC, &gd) == 0)
        n = usb_find_hci_functions(cfg, gd.ugd_actlen < (int)sizeof cfg ? gd.ugd_actlen : (int)sizeof cfg, f);
    if (n > 0) {
        for (i = 0; i < n; i++)
            log_line("usb: HCI function %d: interface %d, events %#x (%u bytes), ACL in %#x, ACL out %#x",
                     i, f[i].iface, f[i].ep_events, f[i].mps_events, f[i].ep_acl_in, f[i].ep_acl_out);
        log_line("usb: ACL packets of up to %u bytes in, %u out", f[0].mps_acl_in, f[0].mps_acl_out);
        c->iface = f[0].iface;
        c->ep_events = f[0].ep_events;
        c->ep_acl_in = f[0].ep_acl_in;
        c->ep_acl_out = f[0].ep_acl_out;
        c->ep_acl_out2 = usb_spare_acl_out(&f[0]);
        c->ev_read_len = f[0].mps_events >= 8 && f[0].mps_events <= 64 ? f[0].mps_events : MPS_EVENTS_DEFAULT;
        return n;
    }
    return 0;
}

static void default_endpoints(usb_ctx *c)
{
    log_line("usb: no HCI function found in the descriptor; using the default layout");
    c->iface = 0;
    c->ep_events = EP_EVENTS_DEFAULT;
    c->ep_acl_in = EP_ACL_IN_DEFAULT;
    c->ep_acl_out = EP_ACL_OUT_DEFAULT;
    c->ev_read_len = MPS_EVENTS_DEFAULT;
}


static const hci_ops k_usb_ops = {
    op_cmd, op_acl_send, op_pump, op_next_event, op_next_acl, op_close, op_yield, op_missing_reads,
    op_event_reads, op_acl_reads, op_acl_pending, op_event_pending, op_event_len,
};

/* Opens one device node and reads its device descriptor. */
static int open_node(usb_ctx *c, const char *path, int log_failure)
{
    struct usb_device_descriptor dd;

    snprintf(c->node, sizeof c->node, "%s", path);
    c->fd = open(path, O_RDWR);
    if (c->fd < 0) {
        if (log_failure) log_line("usb: open %s: errno %d", path, errno);
        return 0;
    }
    if (ioctl(c->fd, USB_GET_DEVICE_DESC, &dd) == 0) {
        log_line("usb: %s is %04x:%04x", path, UGETW(dd.idVendor), UGETW(dd.idProduct));
    }
    return 1;
}

int hci_usb_open(hci_t *out)
{
    usb_ctx *c = &g_ctx;
    struct usb_fs_init init;
    int i;
    size_t k;

    memset(c, 0, sizeof *c);
    c->fd = -1;
    /* The first node that is a Bluetooth chip (an HCI function in its
     * descriptor); if none is, ugen0.2 with the default layout, as before. */
    for (k = 0; k < sizeof k_nodes / sizeof k_nodes[0] && c->fd < 0; k++) {
        if (!open_node(c, k_nodes[k], k == 0)) continue;
        if (choose_endpoints(c) > 0) break;
        close(c->fd);
        c->fd = -1;
    }
    if (c->fd < 0) {
        if (!open_node(c, k_nodes[0], 1)) return 0;
        default_endpoints(c);
    }
    evstream_init(&c->es);

    for (i = 0; i < N_XFER; i++) {
        c->bufp[i][0] = c->buf[i];
        c->lenp[i][0] = ACL_BUF;
        c->ep[i].ppBuffer = c->bufp[i];
        c->ep[i].pLength = c->lenp[i];
        c->ep[i].nFrames = 1;
        c->ep[i].flags = USB_FS_FLAG_SINGLE_SHORT_OK;
    }
    /* A bulk OUT transfer that is a multiple of the packet size must end
     * with a zero-length packet. */
    c->ep[X_ACL_OUT].flags = USB_FS_FLAG_FORCE_SHORT;
    c->ep[X_ACL_OUT2].flags = USB_FS_FLAG_FORCE_SHORT;
    c->out_idx = X_ACL_OUT;

    memset(&init, 0, sizeof init);
    init.pEndpoints = c->ep;
    init.ep_index_max = N_XFER;
    if (ioctl(c->fd, USB_FS_INIT, &init) != 0) {
        log_line("usb: init: errno %d", errno);
        op_close(c);
        return 0;
    }

    /* The OUT transfer first: if the kernel's budget runs out, it must not
     * be the one left without a transfer. */
    if (!xfer_open(c, X_ACL_OUT, c->ep_acl_out, ACL_BUF)) {
        op_close(c);
        return 0;
    }
    /* The spare OUT is opened only if it is there; its absence is no failure. */
    if (c->ep_acl_out2) c->out2_open = xfer_open(c, X_ACL_OUT2, c->ep_acl_out2, ACL_BUF);
    /* On this chip (MediaTek 0e8d:3603) the bulk OUT the descriptor names
     * first (0x01) takes HCI commands, not ACL: an ACL packet written there
     * runs as a command whose opcode is its header (handle 0x033 with its
     * flags reads as 0x2033), answered "unknown command" to whoever reads
     * events, the system's stack included. ACL goes to the other one (0x02)
     * from the start; 0x01 only if there is no other. */
    if (c->out2_open) c->out_idx = X_ACL_OUT2;
    c->ev_want = c->acl_want = 0;       /* none until they are needed */
    c->ev_len = c->ev_read_len;
    for (c->n_event = 0; c->n_event < N_EVENT_RD; c->n_event++)
        if (!xfer_open(c, c->n_event, c->ep_events, ACL_BUF)) break;
    for (c->n_acl = 0; c->n_acl < N_ACL_RD; c->n_acl++)
        if (!xfer_open(c, N_EVENT_RD + c->n_acl, c->ep_acl_in, ACL_BUF)) break;
    if (!c->n_event || !c->n_acl) {
        op_close(c);
        return 0;
    }

    log_line("usb: controller open beside the system: up to %d event reads, %d ACL reads",
             c->n_event, c->n_acl);
    out->ops = &k_usb_ops;
    out->ctx = c;
    return 1;
}
