#include "host_int.h"
#include "log.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const pad_output k_player_colours[HOST_MAX_PADS] = {
    { 0, 0, 0x00, 0x00, 0x40, 1 },      /* blue */
    { 0, 0, 0x40, 0x00, 0x00, 2 },      /* red */
    { 0, 0, 0x00, 0x40, 0x00, 3 },      /* green */
    { 0, 0, 0x20, 0x00, 0x20, 4 },      /* pink */
    { 0, 0, 0x20, 0x20, 0x00, 1 },
    { 0, 0, 0x00, 0x20, 0x20, 2 },
};


/* ---- helpers -------------------------------------------------------------- */

const char *addr_str(const unsigned char *a)
{
    static char buf[4][18];
    static int which;
    char *s = buf[which++ & 3];

    snprintf(s, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
    return s;
}

static int reads_full(host_t *h);
static void pump(host_t *h, int timeout_ms);
static void system_pairs(host_t *h, const char *how);
static void system_data(host_t *h, unsigned handle, long now);

/* None are kept while idle: a command opens them all for a while, so that its
 * reply is read. */
static void reads_for(host_t *h, int n)
{
    if (n == h->reads_now || !h->hci.ops->event_reads) return;
    h->hci.ops->event_reads(h->hci.ctx, n);
    h->reads_now = n;
}

/* Test versions: answers to commands that only the PS5 can have sent. */
static uint16_t sent_ops[64] = { OP_READ_BUFFER_SIZE, OP_ACCEPT_CONNECTION, OP_WRITE_SCAN_ENABLE, OP_DISCONNECT };

static void note_sent(unsigned op)
{
    int i;

    for (i = 0; i < 63 && sent_ops[i] && sent_ops[i] != op; i++) {}
    sent_ops[i] = (uint16_t)op;
}

static void note_answer(unsigned op)
{
    static int left = 60;
    int i;

    if (!op || !log_testing() || left <= 0) return;
    for (i = 0; i < 64; i++)
        if (sent_ops[i] == op) return;
    left--;
    log_line("the answer to the PS5's command %#06x was read here", op);
}

int send_cmd(host_t *h, unsigned op, const void *p, int len)
{
    note_sent(op);
    if (h->reads_now < HOST_EV_READS) {
        h->full_reads_until = now_ms() + T_FULL_READS;
        reads_for(h, HOST_EV_READS);
    }
    return h->hci.ops->cmd(h->hci.ctx, op, p, len);
}

static int slot_of(host_t *h, const link_t *l) { return (int)(l - h->links); }

link_t *link_by_addr(host_t *h, const unsigned char *a)
{
    int i;

    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && memcmp(h->links[i].addr, a, 6) == 0) return &h->links[i];
    return NULL;
}

static link_t *link_by_handle(host_t *h, unsigned handle)
{
    int i;

    handle &= 0x0FFF;
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && h->links[i].connected && h->links[i].handle == handle)
            return &h->links[i];
    return NULL;
}

static void chan_init(chan *c, unsigned psm, unsigned scid)
{
    memset(c, 0, sizeof *c);
    c->psm = psm;
    c->scid = scid;
}

/* AnyController: what to call a pad in messages. */
const char *pad_label(const link_t *l)
{
    if (l->vid == 0x057E)
        switch (l->pid) {
        case 0x2006: return "Joy-Con L";
        case 0x2007: return "Joy-Con R";
        case 0x2009: return "Switch Pro";
        case 0x2066: return "Joy-Con 2 R";
        case 0x2067: return "Joy-Con 2 L";
        case 0x2069: return "Switch 2 Pro";
        }
    return l->prof ? l->prof->name : addr_str(l->addr);
}

link_t *link_new(host_t *h, const unsigned char *addr)
{
    int i;

    for (i = 0; i < HOST_MAX_PADS; i++) {
        link_t *l = &h->links[i];
        if (l->used) continue;
        memset(l, 0, sizeof *l);
        l->used = 1;
        memcpy(l->addr, addr, 6);
        l->t_create = now_ms();
        chan_init(&l->sdp, PSM_SDP, CID_SDP);
        chan_init(&l->ctrl, PSM_HID_CTRL, CID_CTRL);
        chan_init(&l->intr, PSM_HID_INTR, CID_INTR);
        pad_state_reset(&l->st);
        l->out = k_player_colours[i];
        l->out.player = 0;                  /* AnyController: see host_set_player() */
        return l;
    }
    return NULL;
}

void link_free(host_t *h, link_t *l)
{
    if (l->connected) {
        h->own_gone_at[h->own_gone_next & 3] = now_ms();
        h->own_gone[h->own_gone_next++ & 3] = l->handle + 1;
        if (db_find(h, l->addr) || l->le) h->away_since = now_ms();
        if (l->le_s.ns2 && l->off_at && !l->disconnecting) {    /* AnyController: it did as it was told */
            int i;
            for (i = 0; i < HOST_MAX_PADS; i++)
                if (memcmp(h->le_off[i].addr, l->addr, 6) == 0) {
                    h->le_off[i].done = 1;
                    h->le_off[i].until = now_ms() + T_LE_OFF_DONE;
                }
        }
    }
    if (h->asked == l) h->asked = NULL;
    if (l->announced && h->ev.on_disconnect) h->ev.on_disconnect(h->ev.ud, slot_of(h, l));
    memset(l, 0, sizeof *l);
}

void link_disconnect(host_t *h, link_t *l, const char *why)
{
    unsigned char p[3];

    if (!l->connected) {
        log_line("%s: dropped (%s)", pad_label(l), why);
        link_free(h, l);
        return;
    }
    if (l->disconnecting) return;
    log_line("%s: disconnecting (%s)", pad_label(l), why);
    put16(p, l->handle);
    p[2] = 0x13;                        /* remote user terminated */
    send_cmd(h, OP_DISCONNECT, p, 3);
    l->disconnecting = 1;
}

/* ---- paired-pad store ----------------------------------------------------- */

db_rec *db_find(host_t *h, const unsigned char *addr)
{
    int i;

    for (i = 0; i < h->ndb; i++)
        if (memcmp(h->db[i].addr, addr, 6) == 0) return &h->db[i];
    return NULL;
}

/* The store file: a magic string, then one fixed-size record per pad:
 *   addr 6, key 16, key type 1, vid 2, pid 2, le 1, addr type 1, ediv 2,
 *   rand 8, irk 16, has irk 1, padding */
void db_save(host_t *h)
{
    char tmp[300];
    FILE *f;
    int i, ok;

    /* Written beside, then renamed over: a crash leaves the old or the new
     * store, never half of one. */
    snprintf(tmp, sizeof tmp, "%s.new", h->db_path);
    f = fopen(tmp, "wb");
    if (!f) {
        log_line("store: cannot write %s: errno %d", tmp, errno);
        return;
    }
    fwrite(DB_MAGIC, 1, 8, f);
    for (i = 0; i < h->ndb; i++) {
        const db_rec *d = &h->db[i];
        unsigned char r[DB_REC];

        memset(r, 0, sizeof r);
        memcpy(r, d->addr, 6);
        memcpy(r + 6, d->key, 16);
        r[22] = d->type;
        put16(r + 23, d->vid);
        put16(r + 25, d->pid);
        r[27] = d->le;
        r[28] = d->addr_type;
        put16(r + 29, d->ediv);
        memcpy(r + 31, d->rand, 8);
        memcpy(r + 39, d->irk, 16);
        r[55] = d->has_irk;
        fwrite(r, 1, sizeof r, f);
    }
    ok = fflush(f) == 0 && !ferror(f);
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, h->db_path) != 0) {
        log_line("store: could not save %s: errno %d", h->db_path, errno);
        remove(tmp);
    }
}

static void db_load(host_t *h)
{
    FILE *f = fopen(h->db_path, "rb");
    unsigned char r[DB_REC];

    h->ndb = 0;
    if (!f) return;
    if (fread(r, 1, 8, f) != 8 || memcmp(r, DB_MAGIC, 8) != 0) {
        log_line("store: %s is not a store of paired pads, ignored", h->db_path);
        fclose(f);
        return;
    }
    while (h->ndb < DB_MAX && fread(r, 1, sizeof r, f) == sizeof r) {
        db_rec *d = &h->db[h->ndb++];
        memcpy(d->addr, r, 6);
        memcpy(d->key, r + 6, 16);
        d->type = r[22];
        d->vid = (uint16_t)le16(r + 23);
        d->pid = (uint16_t)le16(r + 25);
        d->le = r[27];
        d->addr_type = r[28];
        d->ediv = (uint16_t)le16(r + 29);
        memcpy(d->rand, r + 31, 8);
        memcpy(d->irk, r + 39, 16);
        d->has_irk = r[55];
    }
    fclose(f);
    log_line("store: %d paired pad(s)", h->ndb);
}

db_rec *db_put(host_t *h, const unsigned char *addr)
{
    db_rec *d = db_find(h, addr);

    if (d) return d;
    if (h->ndb == DB_MAX) {             /* full: forget the oldest */
        memmove(h->db, h->db + 1, sizeof h->db[0] * (DB_MAX - 1));
        h->ndb--;
    }
    d = &h->db[h->ndb++];
    memset(d, 0, sizeof *d);
    memcpy(d->addr, addr, 6);
    return d;
}

void db_forget(host_t *h, const unsigned char *addr)
{
    db_rec *d = db_find(h, addr);

    if (!d) return;
    memmove(d, d + 1, sizeof *d * (size_t)(h->ndb - (d - h->db) - 1));
    h->ndb--;
    db_save(h);
}

/* ---- ACL out ---------------------------------------------------------------- */

static void pool_expire(acl_pool *p)
{
    long now = now_ms();

    while (p->count && now - p->inflight[p->head] > INFLIGHT_MS) {
        p->head = (p->head + 1) % INFLIGHT_MAX;
        p->count--;
        if (p->credits < p->max) p->credits++;
    }
}

/* Packets the controller reports sent: their buffers are free again. */
static void pool_done(acl_pool *p, int n)
{
    int i;

    for (i = 0; i < n && p->count; i++) {
        p->head = (p->head + 1) % INFLIGHT_MAX;
        p->count--;
    }
    p->credits += n;
    if (p->credits > p->max) p->credits = p->max;
}

static acl_pool *pool_of(host_t *h, const link_t *l)
{
    return l->le && h->le_separate ? &h->lep : &h->br;
}

/* Sends one L2CAP frame, unfragmented. With no controller buffer free the
 * frame is dropped; everything sent here is retried or refreshed. */
int l2_send(host_t *h, link_t *l, unsigned cid, const unsigned char *d, int len)
{
    unsigned char frame[HCI_PKT_MAX], pkt[HCI_PKT_MAX];
    acl_pool *pool = pool_of(h, l);
    int mtu = (int)(l->le && h->le_separate ? h->le_mtu : h->acl_mtu);
    int total = 4 + len, at, part;

    if (!l->connected) return 0;
    if (!mtu) mtu = total;
    /* AnyController: an LE buffer may hold no more than 27 bytes, so a frame
     * for an LE pad is cut in pieces if it has to be. */
    if (4 + total > (int)sizeof pkt || (total > mtu && !l->le)) {
        log_line("l2cap: %d-byte frame too large", len);
        return 0;
    }
    pool_expire(pool);
    if (pool->credits < (total + mtu - 1) / mtu) {
        log_line("l2cap: no controller buffer free, frame dropped");
        return 0;
    }
    put16(frame, (unsigned)len);
    put16(frame + 2, cid);
    memcpy(frame + 4, d, (size_t)len);
    for (at = 0; at < total; at += part) {
        part = total - at < mtu ? total - at : mtu;
        /* Start of a frame: auto-flushable on Classic, non-flushable on LE. */
        put16(pkt, (l->handle & 0x0FFF) | (at ? 0x1000 : l->le ? 0x0000 : 0x2000));
        put16(pkt + 2, (unsigned)part);
        memcpy(pkt + 4, frame + at, (size_t)part);
        if (!h->hci.ops->acl_send(h->hci.ctx, pkt, 4 + part)) return 0;

        pool->credits--;
        if (pool->count == INFLIGHT_MAX) {
            pool->head = (pool->head + 1) % INFLIGHT_MAX;
            pool->count--;
        }
        pool->inflight[(pool->head + pool->count) % INFLIGHT_MAX] = now_ms();
        pool->count++;
    }
    return 1;
}

static int sig_send(host_t *h, link_t *l, unsigned char code, unsigned char id,
                    const unsigned char *d, int len)
{
    unsigned char p[64];

    if (len > (int)sizeof p - 4) return 0;
    p[0] = code;
    p[1] = id;
    put16(p + 2, (unsigned)len);
    if (len) memcpy(p + 4, d, (size_t)len);
    return l2_send(h, l, CID_SIGNALING, p, 4 + len);
}

static unsigned char next_sig_id(host_t *h)
{
    if (++h->sig_id == 0) h->sig_id = 1;
    return h->sig_id;
}

/* ---- L2CAP channels ------------------------------------------------------- */

static chan *chan_by_scid(link_t *l, unsigned cid)
{
    if (l->sdp.st != CH_CLOSED && l->sdp.scid == cid) return &l->sdp;
    if (l->ctrl.st != CH_CLOSED && l->ctrl.scid == cid) return &l->ctrl;
    if (l->intr.st != CH_CLOSED && l->intr.scid == cid) return &l->intr;
    return NULL;
}

static chan *chan_by_psm(link_t *l, unsigned psm)
{
    if (psm == PSM_HID_CTRL) return &l->ctrl;
    if (psm == PSM_HID_INTR) return &l->intr;
    return NULL;            /* SDP is only ever opened by us */
}

static void chan_set(chan *c, chan_state st)
{
    if (st == CH_CLOSED || st == CH_CONNECTING) c->early_cfg = 0;
    c->st = st;
    c->t_state = now_ms();
    if (st != CH_OPEN) c->cfg_ours_ok = c->cfg_theirs_ok = 0;
    if (st == CH_CONFIG) c->cfg_tries = 0;
}

static void chan_send_cfg(host_t *h, link_t *l, chan *c)
{
    unsigned char r[4];

    put16(r, c->dcid);
    put16(r + 2, 0);                    /* flags; no options: defaults */
    sig_send(h, l, SIG_CFG_REQ, next_sig_id(h), r, 4);
    c->t_cfg = now_ms();
    c->cfg_tries++;
}

static void chan_check_open(link_t *l, chan *c)
{
    if (c->st == CH_CONFIG && c->cfg_ours_ok && c->cfg_theirs_ok) {
        chan_set(c, CH_OPEN);
        c->refused = 0;
        c->retry_at = 0;
        log_line("pad %s: channel %#x open", addr_str(l->addr), c->psm);
    }
}

static void chan_connect(host_t *h, link_t *l, chan *c)
{
    unsigned char r[4];

    if (now_ms() < c->retry_at) return;
    chan_set(c, CH_CONNECTING);
    put16(r, c->psm);
    put16(r + 2, c->scid);
    sig_send(h, l, SIG_CONN_REQ, next_sig_id(h), r, 4);
}

static void chan_close(host_t *h, link_t *l, chan *c)
{
    unsigned char r[4];

    if (c->st == CH_OPEN || c->st == CH_CONFIG) {
        put16(r, c->dcid);
        put16(r + 2, c->scid);
        sig_send(h, l, SIG_DISC_REQ, next_sig_id(h), r, 4);
    }
    chan_set(c, CH_CLOSED);
}

/* The pad closed a channel, or it never finished: without both HID
 * channels the pad is of no use. */
static void chan_lost(host_t *h, link_t *l, chan *c)
{
    chan_set(c, CH_CLOSED);
    if (c != &l->sdp && l->ready) link_disconnect(h, l, "HID channel closed");
}

static void chan_tick(host_t *h, link_t *l, chan *c, long now)
{
    if (c->st == CH_CONNECTING && now - c->t_state > T_CHAN_CONNECT) {
        log_line("pad %s: channel %#x: no connection response", addr_str(l->addr), c->psm);
        chan_set(c, CH_CLOSED);         /* opened again by the link's step */
    } else if (c->st == CH_CONFIG && now - c->t_state > T_CFG_TIMEOUT) {
        /* Only the pad can repeat its configuration request; if it went to
         * the system's driver, start the channel over. */
        log_line("pad %s: channel %#x: configuration stuck, reopening (ours %d theirs %d tries %d dcid %#x)", addr_str(l->addr), c->psm, c->cfg_ours_ok, c->cfg_theirs_ok, c->cfg_tries, c->dcid);
        chan_close(h, l, c);
    } else if (c->st == CH_CONFIG && !c->cfg_ours_ok && now - c->t_cfg >= T_CFG_RESEND) {
        if (c->cfg_tries >= CFG_TRIES) {
            log_line("pad %s: channel %#x: configuration never answered", addr_str(l->addr), c->psm);
            chan_close(h, l, c);
        } else {
            chan_send_cfg(h, l, c);
        }
    }
}

static void on_signaling(host_t *h, link_t *l, const unsigned char *d, int len)
{
    while (len >= 4) {
        unsigned char code = d[0], id = d[1], r[16];
        int clen = (int)le16(d + 2);
        const unsigned char *c = d + 4;
        chan *ch;

        if (4 + clen > len) break;

        switch (code) {
        case SIG_CONN_REQ:      /* psm, source cid */
            if (clen < 4) break;
            ch = chan_by_psm(l, le16(c));
            put16(r + 2, le16(c + 2));
            put16(r + 6, 0);
            if (!ch) {
                put16(r, 0);
                put16(r + 4, 0x0002);   /* PSM not supported */
                sig_send(h, l, SIG_CONN_RSP, id, r, 8);
                break;
            }
            /* The pad opens its own channel: take it, even over one of
             * ours still being set up. */
            ch->early_cfg = 0;
            chan_set(ch, CH_CONFIG);
            ch->dcid = le16(c + 2);
            put16(r, ch->scid);
            put16(r + 4, 0);            /* success */
            sig_send(h, l, SIG_CONN_RSP, id, r, 8);
            chan_send_cfg(h, l, ch);
            log_line("pad %s: accepted channel %#x", addr_str(l->addr), ch->psm);
            break;

        case SIG_CONN_RSP:      /* dcid, scid, result, status */
            if (clen < 8) break;
            ch = chan_by_scid(l, le16(c + 2));
            if (!ch || ch->st != CH_CONNECTING) break;
            if (le16(c + 4) == 1) break;            /* pending */
            if (le16(c + 4) != 0) {
                log_line("pad %s: channel %#x refused (%u)", addr_str(l->addr), ch->psm, le16(c + 4));
                long delay = 250L << (ch->refused < 4 ? ch->refused : 4);
                ch->refused++;
                chan_set(ch, CH_CLOSED);
                ch->retry_at = now_ms() + delay;
                /* "No resources" for the first channel (SDP) again and again on
                 * a link just made: the pad is busy with something of its own
                 * (the 8BitDo refused 8 times on its first link, twice on the
                 * console, with and without a call of its own turned down, and
                 * a new link worked at once both times). A fresh link is made
                 * instead of waiting out the eight refusals: at most
                 * FRESH_LINK_TRIES per search, then the refusals run out as before. */
                if (le16(c + 4) == 4 && l->pairing && ch->refused >= 3 &&
                    h->fresh_left > 0 && memcmp(h->last_call, l->addr, 6) == 0) {
                    h->fresh_left--;                    /* the search window is not stretched */
                    h->repage_at = now_ms() + T_FRESH_LINK;
                    link_disconnect(h, l, "no resources for a channel: a fresh link is made");
                    break;
                }
                if (ch->refused >= 8)
                    link_disconnect(h, l, "channel refused eight times");
                break;
            }
            ch->dcid = le16(c);
            chan_set(ch, CH_CONFIG);
            chan_send_cfg(h, l, ch);
            if (ch->early_cfg) {
                put16(r, ch->dcid);
                put16(r + 2, 0); put16(r + 4, 0);
                sig_send(h, l, SIG_CFG_RSP, ch->early_cfg_id, r, 6);
                ch->early_cfg = 0;
                ch->cfg_theirs_ok = 1;
                chan_check_open(l, ch);
                log_line("pad %s: early default config answered on PSM %#x", addr_str(l->addr), ch->psm);
            }
            break;

        case SIG_CFG_REQ:       /* dcid (ours), flags, options */
            if (clen < 4) break;
            ch = chan_by_scid(l, le16(c));
            if (!ch) break;
            if (ch->st == CH_CONNECTING) {
                /* Only the default, complete request needs no option parsing.
                 * Keep its identifier until our peer CID is known. Requests
                 * with options/continuation retain the previous retry path. */
                if (clen == 4 && le16(c + 2) == 0) {
                    ch->early_cfg_id = id;
                    ch->early_cfg = 1;
                }
                break;
            }
            put16(r, ch->dcid);
            put16(r + 2, 0);
            put16(r + 4, 0);            /* success, options as asked */
            sig_send(h, l, SIG_CFG_RSP, id, r, 6);
            ch->cfg_theirs_ok = 1;
            chan_check_open(l, ch);
            break;

        case SIG_CFG_RSP:       /* scid (ours), flags, result */
            if (clen < 6) break;
            ch = chan_by_scid(l, le16(c));
            if (!ch) break;
            if (le16(c + 4) == 0) {
                ch->cfg_ours_ok = 1;
                chan_check_open(l, ch);
            } else {
                log_line("pad %s: channel %#x configuration result %u",
                         addr_str(l->addr), ch->psm, le16(c + 4));
            }
            break;

        case SIG_DISC_REQ:      /* dcid (ours), scid */
            if (clen < 4) break;
            sig_send(h, l, SIG_DISC_RSP, id, c, 4);
            ch = chan_by_scid(l, le16(c));
            if (ch) chan_lost(h, l, ch);
            break;

        case SIG_DISC_RSP:
            break;

        case SIG_ECHO_REQ:
            sig_send(h, l, SIG_ECHO_RSP, id, c, clen < 32 ? clen : 32);
            break;

        case SIG_INFO_REQ:
            if (clen < 2) break;
            memset(r, 0, sizeof r);
            put16(r, le16(c));
            if (le16(c) == 2) {                 /* extended features: none */
                sig_send(h, l, SIG_INFO_RSP, id, r, 8);
            } else if (le16(c) == 3) {          /* fixed channels: signaling */
                r[4] = 0x02;
                sig_send(h, l, SIG_INFO_RSP, id, r, 12);
            } else {
                put16(r + 2, 1);                /* not supported */
                sig_send(h, l, SIG_INFO_RSP, id, r, 4);
            }
            break;

        case SIG_REJECT:
            log_line("pad %s: command rejected (reason %u)", addr_str(l->addr),
                     clen >= 2 ? le16(c) : 0);
            break;

        default:
            break;
        }
        d += 4 + clen;
        len -= 4 + clen;
    }
}

/* ---- SDP client: the Device ID record ------------------------------------- */

/* One data element header: sets type and content length, returns the
 * header length or 0 if it does not fit. */
static int de_header(const unsigned char *p, int avail, int *type, int *clen)
{
    static const int fixed[5] = { 1, 2, 4, 8, 16 };
    int size;

    if (avail < 1) return 0;
    *type = p[0] >> 3;
    size = p[0] & 7;
    if (*type == 0) { *clen = 0; return 1; }
    if (size < 5) { *clen = fixed[size]; return 1 + *clen <= avail ? 1 : 0; }
    if (size == 5) { if (avail < 2) return 0; *clen = p[1]; return 2 + *clen <= avail ? 2 : 0; }
    if (size == 6) { if (avail < 3) return 0; *clen = (int)be16(p + 1); return 3 + *clen <= avail ? 3 : 0; }
    if (avail < 5) return 0;
    {   /* 32-bit length: compared unsigned, as a huge one is no int */
        uint32_t big = be32(p + 1);
        if (big > (uint32_t)(avail - 5)) return 0;
        *clen = (int)big;
    }
    return 5;
}

/* Walks an attribute list depth-first, flattening the sequences: the
 * Device ID's vendor (0x0201) and product (0x0202) are each an attribute
 * id followed by a 16-bit value. Returns 1 if both were found. */
static int sdp_find_ids(const unsigned char *p, int n, uint16_t *vid, uint16_t *pid)
{
    int i = 0, want = 0, got = 0;

    while (i < n) {
        int type, clen, hl = de_header(p + i, n - i, &type, &clen);

        if (!hl) return 0;
        if (type == 6 || type == 7) {   /* sequence: step inside */
            i += hl;
            continue;
        }
        if (type == 1 && clen == 2) {
            unsigned v = be16(p + i + hl);
            if (want == 1) { *vid = (uint16_t)v; got |= 1; want = 0; }
            else if (want == 2) { *pid = (uint16_t)v; got |= 2; want = 0; }
            else if (v == 0x0201) want = 1;
            else if (v == 0x0202) want = 2;
        } else {
            want = 0;
        }
        i += hl + clen;
    }
    return got == 3;
}

/* The HID descriptor list: {{0x22, descriptor bytes}}. Finds the bytes
 * that follow a one-byte 0x22 (report descriptor type). */
static int sdp_find_descriptor(const unsigned char *p, int n, const unsigned char **desc, int *dlen)
{
    int i = 0, after_type = 0;

    while (i < n) {
        int type, clen, hl = de_header(p + i, n - i, &type, &clen);

        if (!hl) return 0;
        if (type == 6 || type == 7) {
            i += hl;
            continue;
        }
        if (type == 4 && after_type) {          /* text string: the descriptor */
            *desc = p + i + hl;
            *dlen = clen;
            return 1;
        }
        after_type = type == 1 && clen == 1 && p[i + hl] == 0x22;
        i += hl + clen;
    }
    return 0;
}

static void sdp_send_request(host_t *h, link_t *l)
{
    /* Service Search Attribute requests, each answer up to 256 bytes:
     *   ids:  {UUID 0x1200 PnP Information}, attributes 0x0200-0x0205
     *   desc: {UUID 0x1124 HID}, attribute 0x0206 HIDDescriptorList */
    static const unsigned char ids[] = {
        0x35, 0x03, 0x19, 0x12, 0x00,  0x01, 0x00,
        0x35, 0x05, 0x0A, 0x02, 0x00, 0x02, 0x05,
    };
    static const unsigned char desc[] = {
        0x35, 0x03, 0x19, 0x11, 0x24,  0x01, 0x00,
        0x35, 0x03, 0x09, 0x02, 0x06,
    };
    const unsigned char *body = l->sdp_query == SDP_Q_IDS ? ids : desc;
    int blen = l->sdp_query == SDP_Q_IDS ? (int)sizeof ids : (int)sizeof desc;
    unsigned char req[64], two[24];
    unsigned char pdu = 0x06;           /* Service Search Attribute */
    int n = 5;

    if (l->sdp_two_step && !l->sdp_have_records) {
        /* Service Search: the same pattern, up to SDP_RECORDS handles */
        memcpy(two, body, 5);
        two[5] = 0x00;
        two[6] = SDP_RECORDS;
        body = two;
        blen = 7;
        pdu = 0x02;
    } else if (l->sdp_two_step) {
        /* Service Attribute: one record's handle, then the same byte limit
         * and attribute list as in the one-step request */
        uint32_t rec = l->sdp_rec[l->sdp_irec];
        two[0] = (unsigned char)(rec >> 24);
        two[1] = (unsigned char)(rec >> 16);
        two[2] = (unsigned char)(rec >> 8);
        two[3] = (unsigned char)rec;
        memcpy(two + 4, body + 5, (size_t)(blen - 5));
        body = two;
        blen = 4 + blen - 5;
        pdu = 0x04;
    }
    memcpy(req + n, body, (size_t)blen);
    n += blen;
    req[n++] = (unsigned char)l->sdp_cont_len;
    memcpy(req + n, l->sdp_cont, (size_t)l->sdp_cont_len);
    n += l->sdp_cont_len;

    l->sdp_tid = (l->sdp_tid + 1) & 0xFFFF;
    req[0] = pdu;
    req[1] = (unsigned char)(l->sdp_tid >> 8);
    req[2] = (unsigned char)l->sdp_tid;
    req[3] = (unsigned char)((n - 5) >> 8);
    req[4] = (unsigned char)(n - 5);
    l2_send(h, l, l->sdp.dcid, req, n);
    l->sdp_sent = 1;
    l->sdp_tries++;
    l->t_sdp = now_ms();
}

static void sdp_start(link_t *l, int query)
{
    l->sdp_query = query;
    l->sdp_sent = l->sdp_tries = 0;
    l->sdp_len = l->sdp_cont_len = 0;
    l->sdp_have_records = l->sdp_nrec = l->sdp_irec = 0;
}

/* A query is over: use what it brought, or what failing means. A pad that
 * did not answer the one-step query is asked again in two steps first. */
static int ids_from_name(const char *name, uint16_t *vid, uint16_t *pid);

static void sdp_finish(host_t *h, link_t *l, int ok)
{
    int query = l->sdp_query;

    if (!ok && !l->sdp_two_step && query) {
        l->sdp_two_step = 1;
        log_line("pad %s: no answer to the one-step SDP query; asking in two steps", addr_str(l->addr));
        sdp_start(l, query);
        return;
    }
    l->sdp_query = 0;
    if (query == SDP_Q_IDS) {
        uint16_t vid = 0, pid = 0;
        if (ok && sdp_find_ids(l->sdp_buf, l->sdp_len, &vid, &pid)) {
            db_rec *r = db_put(h, l->addr);
            r->vid = vid;
            r->pid = pid;
            db_save(h);
            log_line("pad %s: vendor %04x product %04x", addr_str(l->addr), vid, pid);
        } else {
            log_line("pad %s: no Device ID record, treating it as generic", addr_str(l->addr));
        }
        if (!vid && !pid && ids_from_name(l->name, &vid, &pid)) {
            db_rec *r = db_find(h, l->addr);
            log_line("pad %s: it says it is a \"%s\": read as %04x:%04x", addr_str(l->addr), l->name, vid, pid);
            if (r) {                    /* AnyController: its next call comes without a name */
                r->vid = vid;
                r->pid = pid;
                db_save(h);
            }
        }
        l->vid = vid;
        l->pid = pid;
        l->ids_known = 1;
    } else if (query == SDP_Q_DESC) {
        const unsigned char *desc;
        int dlen;
        if (ok && sdp_find_descriptor(l->sdp_buf, l->sdp_len, &desc, &dlen) &&
            generic_setup(l->pctx.bytes, desc, dlen, l->vid, l->pid, h->map_dir)) {
            l->prof = &generic_profile;
        } else {
            link_disconnect(h, l, "no usable HID descriptor");
        }
    }
}

/* Two steps, first answer: the matching records' handles. */
static void sdp_on_records(host_t *h, link_t *l, const unsigned char *d, int len)
{
    int count, end, cl, i;

    if (len < 10) { sdp_finish(h, l, 0); return; }
    count = (int)be16(d + 7);
    end = 9 + 4 * count;
    if (end >= len) { sdp_finish(h, l, 0); return; }
    for (i = 0; i < count && l->sdp_nrec < SDP_RECORDS; i++)
        l->sdp_rec[l->sdp_nrec++] = be32(d + 9 + 4 * i);
    cl = d[end];
    if (cl > (int)sizeof l->sdp_cont || end + 1 + cl > len) { sdp_finish(h, l, 0); return; }
    if (cl && l->sdp_nrec < SDP_RECORDS) {          /* more handles to come */
        memcpy(l->sdp_cont, d + end + 1, (size_t)cl);
        l->sdp_cont_len = cl;
        l->sdp_tries = 0;
        sdp_send_request(h, l);
        return;
    }
    if (!l->sdp_nrec) {                             /* no such record: like an empty answer */
        sdp_finish(h, l, 1);
        return;
    }
    l->sdp_have_records = 1;
    l->sdp_irec = 0;
    l->sdp_cont_len = l->sdp_len = 0;
    l->sdp_tries = 0;
    sdp_send_request(h, l);
}

/* Two steps: one record read; was what we look for in it? */
static int sdp_found(link_t *l)
{
    uint16_t vid, pid;
    const unsigned char *desc;
    int dlen;

    if (l->sdp_query == SDP_Q_IDS) return sdp_find_ids(l->sdp_buf, l->sdp_len, &vid, &pid);
    return sdp_find_descriptor(l->sdp_buf, l->sdp_len, &desc, &dlen);
}

static void on_sdp(host_t *h, link_t *l, const unsigned char *d, int len)
{
    int bytes, cl;
    unsigned char want = !l->sdp_two_step ? 0x07 : l->sdp_have_records ? 0x05 : 0x03;

    if (!l->sdp_query || !l->sdp_sent || len < 5) return;
    if (be16(d + 1) != l->sdp_tid) return;          /* an answer to an older try */
    if (d[0] != want || len < 8) {
        sdp_finish(h, l, 0);
        return;
    }
    if (want == 0x03) {
        sdp_on_records(h, l, d, len);
        return;
    }
    bytes = (int)be16(d + 5);
    if (8 + bytes > len || l->sdp_len + bytes > (int)sizeof l->sdp_buf) {
        sdp_finish(h, l, 0);
        return;
    }
    memcpy(l->sdp_buf + l->sdp_len, d + 7, (size_t)bytes);
    l->sdp_len += bytes;
    cl = d[7 + bytes];
    if (cl > (int)sizeof l->sdp_cont || 8 + bytes + cl > len) {
        sdp_finish(h, l, 0);
        return;
    }
    if (cl) {                                       /* more to come: ask for it */
        memcpy(l->sdp_cont, d + 8 + bytes, (size_t)cl);
        l->sdp_cont_len = cl;
        l->sdp_tries = 0;
        sdp_send_request(h, l);
        return;
    }
    if (want == 0x05 && !sdp_found(l) && l->sdp_irec + 1 < l->sdp_nrec) {
        l->sdp_irec++;                              /* not in this record: the next one */
        l->sdp_cont_len = l->sdp_len = 0;
        l->sdp_tries = 0;
        sdp_send_request(h, l);
        return;
    }
    sdp_finish(h, l, 1);
}

/* Moves an SDP query along: channel, request, retries. */
static void sdp_step(host_t *h, link_t *l, long now)
{
    int calling = l->sdp.st == CH_CONNECTING;
    uint16_t vid, pid;

    chan_tick(h, l, &l->sdp, now);
    if (calling && l->sdp.st == CH_CLOSED && l->sdp_query == SDP_Q_IDS && ids_from_name(l->name, &vid, &pid)) {
        /* AnyController: the answer went to the system. The pad has the channel
         * open and refuses another one, but its name says what it is. */
        l->sdp_two_step = 1;
        sdp_finish(h, l, 0);
        return;
    }
    if (l->sdp.st == CH_CLOSED) {
        chan_connect(h, l, &l->sdp);
    } else if (l->sdp.st == CH_OPEN && (!l->sdp_sent || now - l->t_sdp > T_SDP_RESEND)) {
        if (l->sdp_tries >= SDP_TRIES) {
            log_line("pad %s: SDP not answered", addr_str(l->addr));
            sdp_finish(h, l, 0);
        } else {
            sdp_send_request(h, l);
        }
    }
}

/* ---- HID ------------------------------------------------------------------ */

/* Sends an output report: buf[1..n] is the report, id first; buf[0] is
 * room for the Classic HID header. */
static int send_report(host_t *h, link_t *l, unsigned char *buf, int n)
{
    if (l->le) return le_send_report(h, l, buf + 1, n);
    buf[0] = HID_DATA_OUTPUT;
    return l2_send(h, l, l->intr.dcid, buf, n + 1);
}

static int send_output(host_t *h, link_t *l)
{
    unsigned char buf[128];
    int n;

    if (!l->ready || !l->prof->build_output) return 0;
    n = l->prof->build_output(l->pctx.bytes, &l->out, buf + 1, (int)sizeof buf - 1);
    if (n <= 0) return 0;
    l->t_out = now_ms();
    return send_report(h, l, buf, n);
}

static void on_hid(host_t *h, link_t *l, const chan *c, const unsigned char *d, int len)
{
    if (len < 1) return;
    if (c == &l->ctrl) {
        if (d[0] == HID_CONTROL_UNPLUG) link_disconnect(h, l, "virtual cable unplugged");
        return;                         /* handshakes and feature data unused */
    }
    if (d[0] != HID_DATA_INPUT || len < 2) return;
    link_input(h, l, d + 1, len - 1);
}

static void announce(host_t *h, link_t *l, int report_id, int len);
static void note_report(link_t *l, int id);

/* One input report, id first, from either transport. */
void link_input(host_t *h, link_t *l, const unsigned char *rep, int len)
{
    long now = now_ms(), gap = now - l->t_rx;
    int r;

    if (l->ready && l->n_rx++) {
        l->n_late += gap >= 100;
        if (gap > l->gap) {
            l->gap = gap;
            l->gap_why = l->why;
        }
    }
    l->why = 0;
    l->t_rx = now;
    if (!l->prof || len < 1) return;
    note_report(l, rep[0]);
    r = l->prof->parse(l->pctx.bytes, rep, len, &l->st);
    if (r == PARSE_REINIT) {
        /* It dropped its report mode (a Wii pad after a status report):
         * the wake-up sequence is sent again at once. */
        l->full = 0;
        l->init_done = 0;
        l->init_step = 0;
        l->init_rounds = 0;
        l->t_init = now_ms() - T_INIT_STEP;
        return;
    }
    if (r == PARSE_FULL) l->full = 1;
    if (r != PARSE_NONE && l->ready && !l->announced) announce(h, l, rep[0], len);
    if (now_ms() < h->acl_hold_until) return;       /* read before the pause: it would stay pressed */
    if (r != PARSE_NONE && l->ready && h->ev.on_state)
        h->ev.on_state(h->ev.ud, slot_of(h, l), &l->st);
}

void link_ready(host_t *h, link_t *l)
{
    l->ready = 1;
    l->ssp_stage = 0;
    {
        db_rec *d = db_find(h, link_id_addr(l));
        if (d) d->seen = 1;
    }
    if (memcmp(h->last_call, l->addr, 6) == 0) {    /* the call worked: no extra tries left */
        h->repage_left = 0;
        h->repage_at = 0;
    }
    log_line("%s: ready in slot %d, waiting for its input", pad_label(l), slot_of(h, l));
}

/* The pad's virtual DualSense is created at its first input, not when its
 * link is ready: a pad that links but stays silent (the 8BitDo coming back
 * from sleep) would otherwise leave a virtual pad that never moves, and
 * the console's user screen would wait on it and take no other pad. */
static void announce(host_t *h, link_t *l, int report_id, int len)
{
    pad_info info;

    l->announced = 1;
    memset(&info, 0, sizeof info);
    info.vid = l->vid;
    info.pid = l->pid;
    info.profile = l->prof->name;
    memcpy(info.addr, l->addr, 6);
    log_line("%s: first input (report %#04x, %d bytes)", pad_label(l), report_id, len);
    if (h->ev.on_connect) h->ev.on_connect(h->ev.ud, slot_of(h, l), &info);
}

/* Which reports a pad sends, for the log when it does not wake up. */
static void note_report(link_t *l, int id)
{
    int i;

    for (i = 0; i < 4; i++) {
        if (l->seen_n[i] && l->seen_id[i] == id) { l->seen_n[i]++; return; }
        if (!l->seen_n[i]) { l->seen_id[i] = (unsigned char)id; l->seen_n[i] = 1; return; }
    }
}

/* Asks for a feature report on the control channel (HID GET_REPORT). Some
 * DualShock 4 clones stay in their short report 0x01 until their
 * calibration (0x05) is read, as the PS4 itself does when one connects. */
static void ask_feature(host_t *h, link_t *l, unsigned char id)
{
    unsigned char b[2] = { 0x43, 0 };   /* GET_REPORT, feature */

    if (l->le || !l->connected || l->ctrl.st != CH_OPEN) return;
    b[1] = id;
    if (l2_send(h, l, l->ctrl.dcid, b, 2) && l->init_rounds == 1)
        log_line("pad %s: still in its short report; asking for its feature report %#04x", addr_str(l->addr), id);
}

/* Sends the pad's wake-up sequence one report at a time, and repeats it
 * while the pad has not switched to its full report. */
void init_tick(host_t *h, link_t *l, long now)
{
    unsigned char buf[128];
    int n;

    if (l->init_done || !l->prof->init_report) return;
    if (l->init_step < 0) {                     /* between rounds */
        if (l->full) l->init_done = 1;
        else if (now - l->t_init >= (l->init_rounds >= INIT_ROUNDS ? T_INIT_SLOW : T_INIT_RETRY)) {
            l->init_step = 0;
            if (l->prof->wake_feature) ask_feature(h, l, l->prof->wake_feature);
        }
        return;
    }
    if (now - l->t_init < T_INIT_STEP) return;

    n = l->prof->init_report(l->pctx.bytes, l->init_step, &l->out, buf + 1, (int)sizeof buf - 1);
    if (n > 0) {
        send_report(h, l, buf, n);
        l->init_step++;
        l->t_init = now;
        return;
    }
    l->init_rounds++;
    if (!l->prof->needs_full || l->full) {
        l->init_done = 1;
    } else {
        /* A pad left in its simple report sends buttons and sticks in another
         * layout (it "goes mad" until it switches): never give up, keep
         * asking every few seconds once the quick rounds are spent. */
        if (l->init_rounds == INIT_ROUNDS) {
            char seen[64];
            int i, pos = 0;
            seen[0] = 0;
            for (i = 0; i < 4 && l->seen_n[i]; i++)
                pos += snprintf(seen + pos, sizeof seen - (size_t)pos, " %#04x x%d", l->seen_id[i], l->seen_n[i]);
            log_line("pad %s: not in its full report yet; asking again every %d s (reports seen:%s)",
                     addr_str(l->addr), T_INIT_SLOW / 1000, pos ? seen : " none");
        }
        l->init_step = -1;
        l->t_init = now;
    }
}

/* ---- inbound ACL ---------------------------------------------------------- */

static void on_frame(host_t *h, link_t *l, unsigned cid, const unsigned char *d, int len)
{
    chan *c;

    if (l->le) {
        le_on_frame(h, l, cid, d, len);
        return;
    }
    if (cid == CID_SIGNALING) {
        on_signaling(h, l, d, len);
        return;
    }
    c = chan_by_scid(l, cid);
    if (!c) return;
    if (c == &l->sdp) on_sdp(h, l, d, len);
    else on_hid(h, l, c, d, len);
}

/* Test versions: packets of the PS5's own controllers that are not input. Only
 * what kind they are, never what is in them. */
static void note_packet(unsigned handle, const unsigned char *p, int len)
{
    static struct { unsigned handle, cid; unsigned char kind, id; } seen[40];
    static int n;
    unsigned cid;
    int i;

    if (!log_testing() || len < 6 || n == 40 || handle >= LE_HANDLE_FIRST) return;
    cid = le16(p + 2);
    for (i = 0; i < n; i++)
        if (seen[i].handle == handle && seen[i].cid == cid && seen[i].kind == p[4] && seen[i].id == p[5]) return;
    seen[n].handle = handle;
    seen[n].cid = cid;
    seen[n].kind = p[4];
    seen[n++].id = p[5];
    log_line("read here of the PS5's link %#x: channel %#x, kind %#04x, report %#04x, %u bytes", handle, cid, p[4], p[5],
             le16(p));
}

static void on_acl(host_t *h, const unsigned char *pkt, int len)
{
    unsigned hdr;
    int pb, dlen;
    link_t *l;

    if (len < 4) return;
    hdr = le16(pkt);
    pb = (int)(hdr >> 12) & 3;
    dlen = (int)le16(pkt + 2);
    l = link_by_handle(h, hdr);
    if (!l) {
        if (4 + dlen == len) {
            system_data(h, hdr & 0x0FFF, now_ms());
            if (pb != 1) note_packet(hdr & 0x0FFF, pkt + 4, dlen);
        }
        return;
    }
    if (4 + dlen > len) {               /* cut short; the start may do (AnyController) */
        if (l->le && pb != 1 && len >= 8 && len - 4 <= (int)sizeof l->rx) {
            memcpy(l->rx, pkt + 4, (size_t)(len - 4));
            l->rx_len = len - 4;
            l->rx_need = 0;
            ns2_first_piece(h, l);
        }
        return;
    }

    if (pb == 1) {                      /* continuation */
        if (!l->rx_need || l->rx_len + dlen > (int)sizeof l->rx) {
            l->rx_need = 0;
            return;
        }
        memcpy(l->rx + l->rx_len, pkt + 4, (size_t)dlen);
        l->rx_len += dlen;
    } else {                            /* start: a lost tail is abandoned */
        if (dlen < 4 || dlen > (int)sizeof l->rx) return;
        memcpy(l->rx, pkt + 4, (size_t)dlen);
        l->rx_len = dlen;
        l->rx_need = 4 + (int)le16(pkt + 4);
        if (l->le && l->rx_len < l->rx_need && ns2_first_piece(h, l)) return;
    }
    if (l->rx_need && l->rx_len >= l->rx_need) {
        int need = l->rx_need;
        l->rx_need = 0;
        on_frame(h, l, le16(l->rx + 2), l->rx + 4, need - 4);
    }
}

/* ---- HCI events ----------------------------------------------------------- */

static int is_banned(const host_t *h, const unsigned char *addr);

static void send_io_cap_reply(host_t *h, const unsigned char *addr)
{
    unsigned char p[9];

    memcpy(p, addr, 6);
    p[6] = 0x03;                        /* NoInputNoOutput */
    p[7] = 0x00;                        /* no OOB data */
    p[8] = 0x04;                        /* general bonding, no MITM */
    send_cmd(h, OP_IO_CAP_REPLY, p, 9);
}

static void pair_with(host_t *h, const unsigned char *rec)
{
    unsigned char p[13];
    link_t *l;

    if (is_banned(h, rec) || link_by_addr(h, rec) ||
        (h->collision_blocked && memcmp(h->collision_addr, rec, 6) == 0)) return;
    if (db_find(h, rec)) {
        log_line("pad %s: in pairing mode again, forgetting its old key", addr_str(rec));
        db_forget(h, rec);
    }
    l = link_new(h, rec);
    if (!l) {
        log_line("pairing: no free slot");
        return;
    }
    l->pairing = 1;
    l->cod = (uint32_t)rec[8] | (uint32_t)rec[9] << 8 | (uint32_t)rec[10] << 16;
    memcpy(h->last_call, rec, sizeof h->last_call);
    if (!h->in_repage) h->repage_left = REPAGE_TRIES;      /* a new call gets its extra tries */
    if (h->inquiring) send_cmd(h, OP_INQUIRY_CANCEL, NULL, 0);
    h->inquiring = 0;

    memcpy(p, rec, 6);
    put16(p + 6, 0xCC18);               /* DM1..DH5 */
    p[8] = rec[6];                      /* page scan repetition mode */
    p[9] = 0;
    put16(p + 10, le16(rec + 11) | 0x8000);   /* clock offset, valid */
    p[12] = 1;                          /* allow role switch */
    send_cmd(h, OP_CREATE_CONNECTION, p, 13);
    {
        char hex[3 * 14 + 1];
        int k;
        for (k = 0; k < 14; k++) snprintf(hex + 3 * k, 4, "%02x ", rec[k]);
        log_line("pad %s: call data: page-scan mode %u, clock offset %04x, answer %s", addr_str(rec),
                 (unsigned)rec[6], (unsigned)le16(rec + 11), hex);
    }
    log_line("pad %s: connecting to pair", addr_str(rec));
}

/* ---- banned addresses ---------------------------------------------------------
 *
 * <data dir>/ban.txt lists Bluetooth addresses (one per line, "AA:BB:CC:DD:EE:FF"
 * or "AABBCCDDEEFF", '#' starts a comment) that the search must never look at:
 * a DualSense that must stay the PS5's, for one. A banned address is skipped as soon
 * as the search reports it, before anything else is done with it. With no
 * ban.txt nothing changes. */

static int is_banned(const host_t *h, const unsigned char *addr)
{
    int i;

    for (i = 0; i < h->n_ban; i++)
        if (memcmp(h->ban[i], addr, 6) == 0) return 1;
    return 0;
}

static void ban_load(host_t *h)
{
    char line[96];
    FILE *f = fopen(h->ban_path, "r");

    if (!f) return;
    while (h->n_ban < 16 && fgets(line, sizeof line, f)) {
        unsigned v[6];
        char *hash = strchr(line, '#');
        int i;

        if (hash) *hash = '\0';
        if (sscanf(line, " %2x:%2x:%2x:%2x:%2x:%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6 &&
            sscanf(line, " %2x%2x%2x%2x%2x%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
            continue;
        for (i = 0; i < 6; i++) h->ban[h->n_ban][5 - i] = (unsigned char)v[i];     /* shown MSB first */
        h->n_ban++;
    }
    fclose(f);
    log_line("ban list: %d address(es) the search will never look at", h->n_ban);
}

/* An inquiry record: addr 6, page scan mode 1, reserved 1, class 3,
 * clock offset 2, RSSI 1. */
/* What a pad in range says about itself before any connection (its
 * extended inquiry response): name, services, maybe its model. Logged
 * during a search, for pads of the game pad class, to learn which models
 * can be told apart without connecting. */
static void log_eir(host_t *h, const unsigned char *rec, const unsigned char *eir, int n)
{
    uint32_t cod = (uint32_t)rec[8] | (uint32_t)rec[9] << 8 | (uint32_t)rec[10] << 16;
    char out[200];
    int pos = 0, i;

    if (now_ms() >= h->pair_until || !profile_class_is_gamepad(cod)) return;
    for (i = 0; i + 1 < n && eir[i] > 0 && i + 1 + eir[i] <= n; i += 1 + eir[i]) {
        int type = eir[i + 1], dlen = eir[i] - 1, k;
        const unsigned char *d = eir + i + 2;
        if (pos > (int)sizeof out - 40) break;
        if (type == 0x08 || type == 0x09) {
            pos += snprintf(out + pos, sizeof out - (size_t)pos, " name=\"%.*s\"", dlen > 40 ? 40 : dlen, (const char *)d);
        } else {
            pos += snprintf(out + pos, sizeof out - (size_t)pos, " %02x:", type);
            for (k = 0; k < dlen && k < 12 && pos < (int)sizeof out - 4; k++)
                pos += snprintf(out + pos, sizeof out - (size_t)pos, "%02x", d[k]);
            if (dlen > 12 && pos < (int)sizeof out - 4) pos += snprintf(out + pos, sizeof out - (size_t)pos, "..");
        }
    }
    log_line("inquiry: %s class %06x eir%s", addr_str(rec), (unsigned)cod, pos ? out : " (empty)");
}

/* Whether an extended answer carries at least one field. */
/* The pad's name from its search answer (complete or short name), "" if none. */
static void eir_name(const unsigned char *eir, int n, char *out, int max)
{
    int i;

    out[0] = 0;
    if (!eir) return;
    for (i = 0; i + 1 < n && eir[i] > 0 && i + 1 + eir[i] <= n; i += 1 + eir[i]) {
        int type = eir[i + 1], len = eir[i] - 1;
        if ((type == 0x09 || type == 0x08) && len > 0) {
            if (len > max - 1) len = max - 1;
            memcpy(out, eir + i + 2, (size_t)len);
            out[len] = 0;
            if (type == 0x09) return;   /* the complete name wins */
        }
    }
}

/* Which PIN a pad asking for one gets: our address for Nintendo's Wii
 * pads (named "Nintendo RVL-...", or with the Wii Remote's class, or that
 * already refused "0000"), "0000" for the rest. */
static int pin_is_address(const host_t *h, const link_t *l)
{
    if (strncmp(l->name, "Nintendo RVL-", 13) == 0) return 1;
    if (l->cod == 0x002504) return 1;               /* peripheral, joystick: the Wii Remote */
    return h->pin_addr_set && memcmp(h->pin_addr, l->addr, 6) == 0;
}

/* Pads that give no vendor and product (some clones answer the Device ID
 * question empty) but say what they are in their name: read as the pad
 * they copy. */
static int ids_from_name(const char *name, uint16_t *vid, uint16_t *pid)
{
    static const struct { const char *name; uint16_t vid, pid; } k[] = {
        { "Wireless Controller",      0x054C, 0x05C4 },     /* DualShock 4 and its clones */
        { "DualSense Wireless Controller", 0x054C, 0x0CE6 },
        { "DualSense Edge Wireless Controller", 0x054C, 0x0DF2 },
        { "Pro Controller",           0x057E, 0x2009 },     /* Switch Pro and pads emulating it */
        { "Joy-Con (L)",              0x057E, 0x2006 },
        { "Joy-Con (R)",              0x057E, 0x2007 },
        { "Xbox Wireless Controller", 0x045E, 0x02E0 },     /* Xbox One S, and clones in Xbox mode */
    };
    size_t i;

    for (i = 0; name[0] && i < sizeof k / sizeof k[0]; i++)
        if (strcmp(name, k[i].name) == 0) {
            *vid = k[i].vid;
            *pid = k[i].pid;
            return 1;
        }
    return 0;
}

static int eir_has_fields(const unsigned char *eir, int n)
{
    return n >= 2 && eir[0] > 0 && 1 + eir[0] <= n;
}

/* AnyController: whether a pad with no pairing here is still one of ours to deal
 * with, and not the system's: a search found it, or its address is one of
 * Nintendo's (the PS5 pairs none of them). */
static int not_the_systems(const host_t *h, const unsigned char *addr)
{
    static const unsigned char nintendo[][3] = {
        { 0x00, 0x09, 0xBF }, { 0x00, 0x16, 0x56 }, { 0x00, 0x17, 0xAB }, { 0x00, 0x19, 0x1D },
        { 0x00, 0x1B, 0xEA }, { 0x00, 0x1F, 0x32 }, { 0x00, 0x22, 0xD7 }, { 0x00, 0x24, 0xF3 },
        { 0x00, 0x26, 0x59 }, { 0x04, 0x03, 0xD6 }, { 0x18, 0x2A, 0x7B }, { 0x2C, 0x10, 0xC1 },
        { 0x34, 0xAF, 0x2C }, { 0x40, 0xD2, 0x8A }, { 0x40, 0xF4, 0x07 }, { 0x48, 0xA5, 0xE7 },
        { 0x58, 0x2F, 0x40 }, { 0x58, 0xBD, 0xA3 }, { 0x5C, 0x52, 0x1E }, { 0x60, 0x6B, 0xFF },
        { 0x64, 0xB5, 0xC6 }, { 0x70, 0x48, 0xF7 }, { 0x78, 0xA2, 0xA0 }, { 0x7C, 0xBB, 0x8A },
        { 0x8C, 0x56, 0xC5 }, { 0x8C, 0xCD, 0xE8 }, { 0x94, 0x58, 0xCB }, { 0x98, 0x41, 0x5C },
        { 0x98, 0xB6, 0xE9 }, { 0x98, 0xE8, 0xFA }, { 0xA4, 0x5C, 0x27 }, { 0xA4, 0xC0, 0xE1 },
        { 0xA4, 0xC1, 0xE8 }, { 0xB8, 0x78, 0x26 }, { 0xB8, 0x8A, 0xEC }, { 0xB8, 0xAE, 0x6E },
        { 0xCC, 0x9E, 0x00 }, { 0xCC, 0xFB, 0x65 }, { 0xD8, 0x6B, 0xF7 }, { 0xDC, 0x68, 0xEB },
        { 0xDC, 0xCD, 0x18 }, { 0xE0, 0x0C, 0x7F }, { 0xE0, 0xE7, 0x51 }, { 0xE0, 0xF6, 0xB5 },
        { 0xE8, 0x4E, 0xCE }, { 0xEC, 0xC4, 0x0D },
    };
    size_t i;
    int k;

    for (i = 0; i < sizeof nintendo / sizeof nintendo[0]; i++)      /* addr: lowest byte first */
        if (addr[5] == nintendo[i][0] && addr[4] == nintendo[i][1] && addr[3] == nintendo[i][2]) return 1;
    for (k = 0; k < HOST_MINE && k < h->n_mine; k++)
        if (memcmp(h->mine[k], addr, 6) == 0) return 1;
    return 0;
}

static void on_found(host_t *h, const unsigned char *rec, const unsigned char *eir, int eir_len)
{
    uint32_t cod = (uint32_t)rec[8] | (uint32_t)rec[9] << 8 | (uint32_t)rec[10] << 16;

    if (now_ms() >= h->pair_until) return;
    if (is_banned(h, rec)) return;          /* banned: not even looked at */
    if (!profile_class_is_gamepad(cod)) return;
    /* Empty EIR is not proof of USB truncation. Keep the existing bounded
     * wait heuristic, but validate framing separately before reaching here. */
    if (eir && !eir_has_fields(eir, eir_len)) {
        if (!h->defer_at) {
            memcpy(h->defer_rec, rec, sizeof h->defer_rec);
            h->defer_at = now_ms();
            log_line("inquiry: %s answered without data; waiting up to %d s for a complete answer before calling it",
                     addr_str(rec), T_EIR_WAIT / 1000);
        }
        return;
    }
    if (h->defer_at && memcmp(h->defer_rec, rec, 6) == 0) h->defer_at = 0;
    if (!not_the_systems(h, rec)) memcpy(h->mine[h->n_mine++ % HOST_MINE], rec, 6);
    log_line("found gamepad %s (class %06x) after %ld ms of search", addr_str(rec), (unsigned)cod,
             now_ms() - h->search_started);
    pair_with(h, rec);
    {
        link_t *nl = link_by_addr(h, rec);
        if (nl) eir_name(eir, eir_len, nl->name, (int)sizeof nl->name);
    }
}

/* An unknown existing handle may belong to the system. Never sweep handles
 * to recover a refused connection: there is no proof of ownership here. */
static void report_existing_link(void)
{
    static long said;

    if (said && now_ms() - said < 60000) return;
    said = now_ms();
    log_line("the chip has a connection to that pad already, the system's or one unknown: left alone");
}

static void stop_inquiry(host_t *h)
{
    if (h->inquiring) {
        send_cmd(h, OP_INQUIRY_CANCEL, NULL, 0);
        h->inq_ours_until = now_ms() + T_INQ_STRAY;
    }
    h->inquiring = 0;
}

/* ---- the door: who gets the calls (AnyController) --------------------------------
 *
 * A DualSense uses this same controller of the chip as our pads. Each event and
 * each packet of data goes to whoever asked first, and both sides answer whoever
 * calls: the system takes a Switch Pro Controller's call just as well. A link
 * that is set up by both comes to nothing, and an end that the system does not
 * hear of locks that DualSense out until the console restarts.
 *
 * Nobody can call while page scan is off. So it is a door that is open for one
 * side at a time:
 *   DOOR_SYSTEM  the system's own setting; nothing is read here;
 *   DOOR_OURS    open for a moment (T_LISTEN), with all our reads pending: every
 *                call comes here. A pad of ours is taken; anyone else is turned
 *                down, and calls again while we stand aside;
 *   DOOR_SHUT    no calls. Nothing is read, or only for ourselves.
 * After DOOR_SYSTEM nothing is read for T_QUIET, so that a connection that has
 * begun is the system's to the end.
 *
 * With pads of ours connected, or Classic ones awaited, it is DOOR_OURS now and
 * then and else shut. Data can only be left to the system by not reading it,
 * which our pads have to pause for, so a DualSense may not come unannounced. If
 * only LE pads are awaited, which do not come through the door, it is mostly
 * DOOR_SYSTEM. If nothing is, all of the time, but for searches.
 *
 * And no read is ever cancelled: see hci_usb.c. */

static int yielding(const host_t *h, long now) { return now < h->yield_until; }

/* Asks host_poll() to leave everything to the system for a while. Returns 0 if
 * that cannot be now, because a pad is being linked. */
static int stand_aside(host_t *h, long ms, host_system_news why)
{
    int i;

    if (!h->hci.ops->yield || h->dead || h->aside_due) return 0;
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && (!h->links[i].ready || h->links[i].off_at)) return 0;
    h->aside_due = 1;
    h->aside_ms = ms;
    h->aside_why = why;
    return 1;
}

/* A command that only matters here, asked again quickly if its reply is lost. */
static int ask(host_t *h, unsigned op, const void *p, int plen)
{
    int i;

    if (!reads_full(h)) return 0;
    for (i = 0; i < 4 && !h->dead; i++) {
        long deadline = now_ms() + 50;
        h->cc_op = 0;
        if (!send_cmd(h, op, p, plen)) return 0;
        while (h->cc_op != op && now_ms() < deadline) pump(h, 2);
        if (h->cc_op == op) return h->cc_len > 5 && h->cc[5] == 0;
    }
    return 0;
}

static void page_scan_activity(host_t *h, int ours)
{
    unsigned iv = ours == 2 ? PS_PLAY_INTERVAL : ours ? PS_OURS_INTERVAL : h->ps_orig_iv;
    unsigned win = ours ? PS_OURS_WINDOW : h->ps_orig_win;
    unsigned char p[4];

    if (h->ps_ours == ours) return;
    put16(p, iv);
    put16(p + 2, win);
    if (ask(h, OP_WRITE_PAGE_SCAN_ACT, p, 4)) h->ps_ours = ours;
}

/* ---- one press ----
 *
 * A DualSense that calls while DOOR_OURS is open is the PS5's, but only we know
 * of its call. Turned down, it stays silent until its PS button is pressed again.
 * So it is handed over: we stop reading and then accept the call for the PS5,
 * whose driver reads all that follows, "connection complete" first. It takes the
 * controller although it never saw it call (seen on firmware 14.22). If it did not,
 * the next call is turned down after all, and the one after that goes to the PS5. */

/* The PS5's own Classic links, by bit. */
static unsigned system_links(host_t *h)
{
    unsigned char p[2];
    unsigned links = 0;
    int i;

    h->asked = NULL;                    /* its answer would be taken for one of these */
    for (i = 0; i < SYS_HANDLES && !h->dead; i++) {
        put16(p, SYS_HANDLE_FIRST + (unsigned)i);
        if (!link_by_handle(h, SYS_HANDLE_FIRST + (unsigned)i) && ask(h, OP_READ_RSSI, p, 2)) links |= 1u << i;
    }
    return links;
}

static int count_bits(unsigned v)
{
    int n = 0;

    for (; v; v &= v - 1) n++;
    return n;
}

/* Leaves every event to the system from here on. Returns 0 if a read of ours
 * is still waiting: the next event would come here. */
static int read_nothing(host_t *h)
{
    long end;

    reads_for(h, 0);
    for (end = now_ms() + 300; !h->dead && now_ms() < end && h->hci.ops->event_pending &&
         h->hci.ops->event_pending(h->hci.ctx) > 0;) pump(h, 2);
    h->full_reads_until = now_ms();
    return !h->hci.ops->event_pending || h->hci.ops->event_pending(h->hci.ctx) == 0;
}

/* To be called from host_poll() only: it waits for replies. */
static void door(host_t *h, int to)
{
    unsigned char on = (unsigned char)(h->scan_orig | 0x02), off = (unsigned char)(h->scan_orig & ~0x02);

    if (to == (int)h->door) return;
    if (to == DOOR_SHUT && h->door == DOOR_SYSTEM) {
        /* Nothing may be read now, so the reply is left to the system. */
        h->hci.ops->cmd(h->hci.ctx, OP_WRITE_SCAN_ENABLE, &off, 1);
        pump(h, 6);
        h->hci.ops->cmd(h->hci.ctx, OP_WRITE_SCAN_ENABLE, &off, 1);
        h->quiet_until = now_ms() + T_QUIET;
    } else if (to == DOOR_SHUT) {
        ask(h, OP_WRITE_SCAN_ENABLE, &off, 1);
    } else if (to == DOOR_OURS) {
        int i, playing = 0;
        for (i = 0; i < HOST_MAX_PADS; i++) playing |= h->links[i].used;
        page_scan_activity(h, playing ? 2 : 1);
        ask(h, OP_WRITE_SCAN_ENABLE, &on, 1);
    } else {
        /* Someone may be calling already, so first nothing is read any more, and
         * then the door is opened. Twice: the chip drops a command that comes
         * while it works on another. */
        page_scan_activity(h, 0);
        read_nothing(h);
        h->hci.ops->cmd(h->hci.ctx, OP_WRITE_SCAN_ENABLE, &on, 1);
        pump(h, 6);
        h->hci.ops->cmd(h->hci.ctx, OP_WRITE_SCAN_ENABLE, &on, 1);
    }
    h->door = to;
}

static host_t *g_host;

void host_emergency(void)
{
    host_t *h = g_host;
    unsigned char on;

    if (!h || h->dead || h->door == DOOR_SYSTEM) return;
    on = (unsigned char)(h->scan_orig | 0x02);
    h->hci.ops->cmd(h->hci.ctx, OP_WRITE_SCAN_ENABLE, &on, 1);
}

static void hold_data(host_t *h, long until);
static void finish_data(host_t *h, int ms);

/* The call that came here goes to the PS5: see "one press". */
static void pass_the_call_on(host_t *h)
{
    unsigned char p[7];
    unsigned links;

    memcpy(p, h->call_addr, 6);
    p[6] = 0x00;                        /* become central, as a host does */
    finish_data(h, T_FINISH_DATA);      /* its first packet comes soon after it is linked */
    /* The link of the call is there already: the one that was not before. */
    links = system_links(h);
    h->call_link = -1;
    if (h->known_at && count_bits(links & ~h->known_links) == 1)
        for (h->call_link = 0; !(links & ~h->known_links & 1u << h->call_link);) h->call_link++;
    log_line("links of the PS5: %#x, known %#x, the call is %#x", links, h->known_links,
             h->call_link < 0 ? 0 : SYS_HANDLE_FIRST + (unsigned)h->call_link);
    page_scan_activity(h, 0);
    h->call_handed = 0;
    if (h->call_held && (!h->refused_at || now_ms() - h->refused_at > T_REFUSED) && read_nothing(h)) {
        h->hci.ops->cmd(h->hci.ctx, OP_ACCEPT_CONNECTION, p, 7);
        h->call_handed = 1;
        pump(h, 10);
    } else if (h->call_held && reads_full(h)) {
        p[6] = 0x0D;                    /* limited resources: for now, that is */
        send_cmd(h, OP_REJECT_CONNECTION, p, 7);
    }
    h->call_held = 0;
    h->call_at = now_ms();
    h->call_helped = 0;
    h->call_until = now_ms() + (h->call_handed ? T_HANDED : T_TOLD_AGAIN);
    log_show("%s calls the PS5: %s", addr_str(h->call_addr), h->call_handed ? "handed to it" : "turned down");
}

/* Ends a link of the PS5's own, if there is one: its controller would not call again
 * while it lasts. The PS5 has to hear of the end, or it goes on believing in it, so
 * nothing is read here until then. */
static void cut_system_link(host_t *h, int link)
{
    unsigned char p[3];
    unsigned links;

    h->yield_until = 0;
    h->hci.ops->yield(h->hci.ctx, 0);
    links = system_links(h);
    log_line("links of the PS5 now: %#x", links);
    read_nothing(h);
    if (link >= 0 && links & 1u << link) {
        put16(p, SYS_HANDLE_FIRST + (unsigned)link);
        p[2] = 0x13;
        h->hci.ops->cmd(h->hci.ctx, OP_DISCONNECT, p, 3);
        log_line("link %#x of the PS5 ended", SYS_HANDLE_FIRST + (unsigned)link);
    }
    h->known_at = 0;
    h->yield_until = now_ms() + T_CUT;
    h->hci.ops->yield(h->hci.ctx, T_CUT);
    h->acl_hold_until = now_ms();       /* our pads go on */
}

/* The PS5 does not have the DualSense that called. */
static void call_failed(host_t *h)
{
    h->call_until = 0;
    log_line("%s: the PS5 does not have it", addr_str(h->call_addr));
    if (h->call_handed) {
        h->refused_at = now_ms();
        cut_system_link(h, h->call_link);
    }
    if (h->ev.on_system) h->ev.on_system(h->ev.ud, h->call_handed ? SYSTEM_REFUSED : SYSTEM_CALL_AGAIN);
}

/* ---- the PS5's buffers ----
 *
 * The chip reports each packet that it has sent, and whoever sent it may then send
 * another. A report about a packet of the PS5's that is read here is one buffer less
 * for the PS5, for good: after PS5_BUFFERS of them it cannot send any more. Its
 * controllers stay connected but do nothing, new ones do not get past their
 * lights, and it takes a restart. So each of them is given back: a packet that says
 * nothing is sent to that controller, and the report about it is the PS5's. */
static int give_back(host_t *h, int link)
{
    /* L2CAP: an echo response that nobody asked for, which is to be ignored */
    unsigned char pkt[12] = { 0, 0, 8, 0, 4, 0, CID_SIGNALING, 0, SIG_ECHO_RSP, 0xEE, 0, 0 };

    pool_expire(&h->br);
    if (h->br.credits < 2) return 0;            /* our own pads come first */
    put16(pkt, (SYS_HANDLE_FIRST + (unsigned)link) | 0x2000);
    if (!h->hci.ops->acl_send(h->hci.ctx, pkt, (int)sizeof pkt)) return 0;
    h->br.credits--;                            /* back after INFLIGHT_MS: its report is not ours */
    if (h->br.count < INFLIGHT_MAX) h->br.inflight[(h->br.head + h->br.count++) % INFLIGHT_MAX] = now_ms();
    h->gave_at = now_ms();
    h->n_given++;
    return 1;
}

static void settle(host_t *h, long now)
{
    int i;

    if (h->reads_now > 0 || !h->hci.ops->event_pending || h->hci.ops->event_pending(h->hci.ctx) > 0 ||
        h->call_held || now - h->gave_at < T_GIVE_BACK) return;
    if (h->call_until && h->call_handed) {
        /* The PS5 does not get on with the call. If it is out of buffers, from
         * a version that did not give them back, this gets it going again. */
        if (h->call_helped < PS5_BUFFERS && h->call_link >= 0 && now - h->call_at > T_NO_ANSWER) {
            if (!h->call_helped) log_line("no sign of the PS5: giving it %d buffers back", PS5_BUFFERS);
            h->call_helped += give_back(h, h->call_link);
        }
        return;
    }
    for (i = 0; i < SYS_HANDLES; i++) {
        if (h->owed[i] <= 0 || link_by_handle(h, SYS_HANDLE_FIRST + (unsigned)i)) continue;
        h->owed[i] -= give_back(h, i);
        return;
    }
}

static void go_aside(host_t *h)
{
    long now, ms = h->aside_ms;

    h->aside_due = 0;
    if (h->acl_since && h->aside_why != SYSTEM_LEAVING) {
        ms = h->call_held ? T_FINISH_DATA + T_HANDED + 1000 : T_ASIDE_PLAYING;
        hold_data(h, now_ms() + ms);
        if (h->hci.ops->acl_reads) h->hci.ops->acl_reads(h->hci.ctx, 0);
    }
    stop_inquiry(h);
    le_scan_stop(h);
    h->pair_until = h->search_at = h->repage_at = h->defer_at = 0;
    h->le_listen = 0;
    h->listen_at = h->share_at = h->listen_end = 0;
    if (h->call_held) {
        pass_the_call_on(h);
        if (h->acl_since && !h->call_handed) {
            ms = T_ASIDE_TOLD;
            hold_data(h, now_ms() + ms);
        }
    }
    if (h->door != DOOR_SYSTEM && h->aside_why != SYSTEM_LEAVING) door(h, DOOR_SYSTEM);
    now = now_ms();
    h->full_reads_until = now;
    reads_for(h, 0);
    h->yield_until = now + ms;
    h->hci.ops->yield(h->hci.ctx, (int)ms);
    if (h->ev.on_system) h->ev.on_system(h->ev.ud, h->aside_why);
}

/* Whether pads of ours are awaited that call (Classic), or that advertise (LE). */
static void awaited(const host_t *h, long now, int *classic, int *le)
{
    int i, j;

    *classic = *le = 0;
    for (i = 0; i < h->ndb; i++) {
        const db_rec *d = &h->db[i];
        long away = now - h->away_since;
        int linked = 0;
        for (j = 0; j < HOST_MAX_PADS; j++)
            linked |= h->links[j].used && memcmp(link_id_addr(&h->links[j]), d->addr, 6) == 0;
        if (linked || !h->away_since) continue;
        if (d->le) *le |= away < (ns2_known(d) ? T_AWAY_LE_SLOW : T_AWAY_LE);
        else *classic |= d->seen ? away < T_AWAY_CLASSIC : now - h->opened_at < T_START_CLASSIC;
    }
}

/* Opens and shuts the door, while nothing else goes on. */
static void mind_the_door(host_t *h, long now)
{
    int i, used = 0, classic, le;

    for (i = 0; i < HOST_MAX_PADS; i++) used |= h->links[i].used;
    awaited(h, now, &classic, &le);

    if (!used && !classic && !le) {                     /* the system's, all of the time */
        h->le_listen = 0;
        door(h, DOOR_SYSTEM);
        return;
    }
    if (h->listen_end) {                                /* listening */
        if (now < h->listen_end) return;
        h->listen_end = 0;
        h->le_listen = 0;
        le_scan_stop(h);
        door(h, DOOR_SHUT);
        h->listen_at = now + (h->system_full ? 3 * T_LISTEN_PLAYING : used ? T_LISTEN_PLAYING : T_LISTEN_EVERY) - T_LISTEN;
        h->share_at = 0;
        h->full_reads_until = now_ms() + 20;
        return;
    }
    if (used || classic) {
        door(h, DOOR_SHUT);
        if (now < h->listen_at || now < h->quiet_until) return;
        if (!h->known_at || now - h->known_at > T_KNOWN_LINKS) {
            reads_full(h);
            h->known_links = system_links(h);
            h->known_at = now_ms();
            for (i = 0; i < SYS_HANDLES; i++)
                if (!(h->known_links & 1u << i)) h->owed[i] = 0;
        }
        door(h, DOOR_OURS);
        h->le_listen = le;
        h->listen_end = now_ms() + T_LISTEN;
        return;
    }
    if (!h->share_at) {
        door(h, DOOR_SYSTEM);
        h->share_at = now_ms();
    } else if (now - h->share_at >= T_SHARE_SYSTEM) {
        door(h, DOOR_SHUT);
        if (now_ms() < h->quiet_until) return;
        h->le_listen = 1;
        h->listen_end = now_ms() + T_SHARE_LISTEN;
    }
}

static void system_pairs(host_t *h, const char *how)
{
    if (now_ms() < h->aside_again || !stand_aside(h, T_ASIDE_PAIRING, SYSTEM_PAIRING)) return;
    h->aside_again = h->yield_until + T_ASIDE_GAP;
    log_show("system pairing (%s): standing aside for %d s", how, T_ASIDE_PAIRING / 1000);
}

static void hold_data(host_t *h, long until)
{
    int i;

    h->acl_hold_until = until;
    for (i = 0; i < HOST_MAX_PADS; i++) {       /* nothing stays pressed meanwhile */
        link_t *l = &h->links[i];
        pad_state idle = l->st;
        if (!l->used || !l->ready || !l->announced || !h->ev.on_state) continue;
        idle.buttons = idle.half_buttons = 0;
        idle.half_rail = idle.l2 = idle.r2 = 0;
        idle.lx = idle.ly = idle.rx = idle.ry = idle.half_x = idle.half_y = 128;
        h->ev.on_state(h->ev.ud, i, &idle);
    }
}

/* Whether a link of ours with that handle ended just now. */
static int was_ours(const host_t *h, unsigned handle)
{
    int i;

    for (i = 0; i < 4; i++)
        if (h->own_gone[i] == handle + 1 && now_ms() - h->own_gone_at[i] < T_OWN_LATE) return 1;
    return 0;
}

/* A packet of a link of the system's came here. The first DualSense may have a way of
 * its own, but the input of the next ones comes this way. */
static void system_data(host_t *h, unsigned handle, long now)
{
    int i, k = 0;

    if (handle >= LE_HANDLE_FIRST) return;      /* one of ours, just opened or closed */
    if (was_ours(h, handle)) return;
    h->sys_packets++;
    h->sys_data_at = now;
    for (i = 0; i < 4; i++) {
        if (h->sys_link[i].handle == handle && h->sys_link[i].seen) {
            h->sys_link[i].seen = now;
            return;
        }
        if (h->sys_link[i].seen < h->sys_link[k].seen) k = i;
    }
    h->sys_link[k].handle = handle;
    h->sys_link[k].seen = now;
    log_line("data of the PS5's own link %#05x came here", handle);
}

void host_system_count(host_t *h, int others, int full)
{
    h->system_pads = others;
    h->system_full = full;
}

void host_system_has_pad(host_t *h)
{
    long now = now_ms();

    log_show("the PS5 has a new controller");
    h->check_link = h->call_until && h->call_handed ? h->call_link : -1;
    if (h->call_until && h->call_handed) log_line("%s: handed over, one press was enough", addr_str(h->call_addr));
    h->call_until = h->refused_at = 0;
    h->known_at = 0;                    /* one more */
    /* The PS5 checks now that it is a genuine one. An answer of the controller that
     * is read here is lost: a minute later the PS5 gives up and ignores it. */
    if (h->acl_since) hold_data(h, now + T_CHECK);
    h->yield_until = now + T_CHECK;
    h->hci.ops->yield(h->hci.ctx, T_CHECK);
}

void host_system_checked(host_t *h, int good)
{
    long now = now_ms();

    if (!good) {
        h->cut_due = h->check_link >= 0;
        return;
    }
    if (h->yield_until > now + T_CHECKED && h->yield_until <= now + T_CHECK) {
        h->yield_until = now + T_CHECKED;
        h->hci.ops->yield(h->hci.ctx, T_CHECKED);
        if (h->acl_hold_until > now + T_CHECKED) h->acl_hold_until = now + T_CHECKED;
    }
}

void host_system_leaves_pad(host_t *h)
{
    if (h->reads_now > 0 && !yielding(h, now_ms()) && stand_aside(h, T_LEAVING, SYSTEM_LEAVING))
        log_line("the PS5 disconnects a controller of its own: its events are left to it");
}

/* How many reads of data to keep: see ACL_READS_SHARED. */
static int data_reads(host_t *h, long now)
{
    int i, used = 0, linking = 0, shared = h->sys_data_at && now - h->sys_data_at < T_SHARED;

    for (i = 0; i < HOST_MAX_PADS; i++) {
        const link_t *l = &h->links[i];
        used |= l->used && !l->off_at && !l->disconnecting;
        linking |= l->used && !l->ready;
    }
    if (!used) {
        h->acl_since = 0;
        return 0;
    }
    if (!h->acl_since) h->acl_since = now;
    if (now < h->acl_hold_until) {
        if (shared) h->sys_data_at = now;       /* nothing is read, so nothing can be seen */
        return 0;
    }
    if (!shared) return HOST_ACL_READS;
    if (now >= h->vary_at) {
        uint8_t r[2];
        le_random(r, 2);
        h->reads_vary = r[0] % 3 - 1;
        h->vary_at = now + T_VARY + r[1] % T_VARY_MORE;
    }
    return (linking ? ACL_READS_LINKING : ACL_READS_SHARED) + h->reads_vary;
}

/* Lets the pending reads of data finish by the input that still comes. To be
 * called before the last pad is switched off: later nothing would finish them. */
static void finish_data(host_t *h, int ms)
{
    long deadline = now_ms() + ms;

    if (!h->hci.ops->acl_reads || !h->hci.ops->acl_pending) return;
    h->hci.ops->acl_reads(h->hci.ctx, 0);
    while (!h->dead && h->hci.ops->acl_pending(h->hci.ctx) > 0 && now_ms() < deadline) pump(h, 2);
}

/* Test versions: the system's events that were read here, never their contents
 * (one holds a key). */
static void note_taken(const host_t *h, const unsigned char *ev, int len)
{
    static int left = 200;
    int at;

    if (!log_testing() || left <= 0) return;
    switch (ev[0]) {
    case 0x03: at = 5; break;
    case 0x36: at = 3; break;
    case 0x04: case 0x16: case 0x17: case 0x18: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: at = 2; break;
    default: return;
    }
    if (len < at + 6) return;
    for (int i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && memcmp(h->links[i].addr, ev + at, 6) == 0) return;
    left--;
    log_line("read here: event %#04x about %s", ev[0], addr_str(ev + at));
}

/* Validate only discovery events. A plausible header is not proof of
 * framing, so never scan payload bytes for a guessed next HCI event. */
static int inquiry_record_valid(const unsigned char *rec)
{
    int i, any = 0, all_ff = 1;
    for (i = 0; i < 6; i++) {
        any |= rec[i];
        if (rec[i] != 0xff) all_ff = 0;
    }
    return any && !all_ff && rec[6] <= 2;
}

static int inquiry_valid(const unsigned char *ev, int len)
{
    int i, n;
    if (len < 3 || len != 2 + ev[1]) return 0;
    n = ev[2];
    if (ev[0] == 0x2f) {
        if (len != 257 || n != 1 || !inquiry_record_valid(ev + 3)) return 0;
        for (i = 17; i < len && ev[i]; i += 1 + ev[i])
            if (i + 1 + ev[i] > len) return 0;
        return 1;
    }
    if (n < 1 || len != 3 + 14 * n) return 0;
    for (i = 0; i < n; i++)
        if (!inquiry_record_valid(ev + 3 + 14 * i)) return 0;
    return 1;
}

/* The end of a link that is not ours was read here: the system goes on believing
 * that this controller is connected. Nothing can hand the event back. */
static void system_lost_end(host_t *h, unsigned handle)
{
    int i;

    for (i = 0; i < 4; i++)
        if (h->own_gone[i] == handle + 1) {     /* a late one of our own */
            h->own_gone[i] = 0;
            if (now_ms() - h->own_gone_at[i] < T_OWN_LATE) return;
        }
    log_show("the end of the PS5's own link %#05x was read here", handle);
}

static void on_event(host_t *h, const unsigned char *ev, int len)
{
    unsigned char p[32];
    link_t *l;
    int i;

    if (len < 2) return;
    if ((ev[0] == 0x02 || ev[0] == 0x22 || ev[0] == 0x2f) && !inquiry_valid(ev, len)) {
        return;
    }
    note_taken(h, ev, len);
    if ((ev[0] == 0x01 || ev[0] == 0x02 || ev[0] == 0x22 || ev[0] == 0x2f) &&
        !h->inquiring && now_ms() >= h->inq_ours_until) {
        system_pairs(h, "the PS5 is searching");
        return;
    }
    switch (ev[0]) {
    case 0x01:  /* Inquiry Complete */
        if (len != 3) break;            /* a damaged event: not an end of inquiry */
        h->inquiring = 0;
        break;

    case 0x02:  /* Inquiry Result: addr, scan mode, 2 reserved, class, clock */
        for (i = 0; i < ev[2] && 3 + (i + 1) * 14 <= len; i++) {
            const unsigned char *r = ev + 3 + i * 14;
            unsigned char rec[14];
            memcpy(rec, r, 7);          /* to the RSSI layout on_found reads */
            rec[7] = 0;
            memcpy(rec + 8, r + 9, 5);
            rec[13] = 0;
            on_found(h, rec, NULL, 0);
        }
        break;

    case 0x22:  /* Inquiry Result with RSSI */
        for (i = 0; i < ev[2] && 3 + (i + 1) * 14 <= len; i++) on_found(h, ev + 3 + i * 14, NULL, 0);
        break;

    case 0x2F:  /* Extended Inquiry Result */
        if (len >= 17) {
            log_eir(h, ev + 3, ev + 17, len - 17);
            on_found(h, ev + 3, ev + 17, len - 17);
        }
        break;

    case 0x04:  /* Connection Request: addr, class, link type */
        if (len < 12 || ev[11] != 1) break;
        {
            db_rec *r = db_find(h, ev + 2);
            if (h->system_full && !(r && r->le) && !link_by_addr(h, ev + 2)) {
                memcpy(p, ev + 2, 6);
                p[6] = 0x0D;            /* limited resources */
                send_cmd(h, OP_REJECT_CONNECTION, p, 7);
                log_line("%s is calling, but the PS5 has all the controllers it takes", addr_str(ev + 2));
                if (h->ev.on_system) h->ev.on_system(h->ev.ud, SYSTEM_FULL);
                break;
            }
            if (!r && !link_by_addr(h, ev + 2) && not_the_systems(h, ev + 2)) {
                /* AnyController: it was paired with this console and is not any
                 * more. Taken for a DualSense, it got the events left to the
                 * system for 30 s, again and again, in which it could not be
                 * paired either. Turned down, its sync button works at once. */
                static long said;
                memcpy(p, ev + 2, 6);
                p[6] = 0x0D;            /* limited resources */
                send_cmd(h, OP_REJECT_CONNECTION, p, 7);
                if (!said || now_ms() - said > 20000)
                    log_line("%s is calling, but is not paired any more: hold its sync button", addr_str(ev + 2));
                said = now_ms();
                break;
            }
            if (!r && !link_by_addr(h, ev + 2)) {
                /* Somebody that is not a paired pad is paging this controller:
                 * usually a DualSense reconnecting to the console, which uses
                 * this controller for that. It is the system's to answer, so it
                 * is only noted, once in a while. */
                static unsigned char last[6];
                static long last_at;
                if (memcmp(last, ev + 2, 6) != 0 || now_ms() - last_at > 30000) {
                    memcpy(last, ev + 2, 6);
                    last_at = now_ms();
                    log_line("incoming connection from %s (class %02x%02x%02x): not ours, left to the system",
                             addr_str(ev + 2), ev[10], ev[9], ev[8]);
                }
                if (h->call_held) break;        /* one at a time: it goes on calling */
                memcpy(h->call_addr, ev + 2, 6);
                h->call_held = 1;
                if (stand_aside(h, T_YIELD, SYSTEM_CALL_LEFT)) break;
                h->call_held = 0;               /* a pad of ours is being linked */
                memcpy(p, ev + 2, 6);
                p[6] = 0x0D;                    /* limited resources: for now, that is */
                send_cmd(h, OP_REJECT_CONNECTION, p, 7);
                break;
            }
            if (!r || r->le) break;                                 /* not ours */
            l = link_by_addr(h, ev + 2);
            if (l) {
                /* The controller lets no one call over a link it still has:
                 * a paired pad calling while its link is open here means that
                 * link is gone and its end never reached us (some pads drop
                 * without a word, or the event went to the system). The old
                 * one is let go and the call taken; it would otherwise wait
                 * unanswered and the pad stay dead until switched off. */
                if (!l->connected || !l->ready || l->disconnecting) break;   /* still being set up: not this */
                log_line("pad %s: calling again while its old link was still open here: that link is gone, taking the call",
                         addr_str(ev + 2));
                link_free(h, l);
            }
        }
        l = link_new(h, ev + 2);
        memcpy(p, ev + 2, 6);
        if (!l) {
            p[6] = 0x0D;                /* limited resources */
            send_cmd(h, OP_REJECT_CONNECTION, p, 7);
            break;
        }
        l->cod = (uint32_t)ev[8] | (uint32_t)ev[9] << 8 | (uint32_t)ev[10] << 16;
        p[6] = 0x00;                    /* become central, as a host does */
        send_cmd(h, OP_ACCEPT_CONNECTION, p, 7);
        log_line("pad %s: reconnecting", addr_str(ev + 2));
        break;

    case 0x03:  /* Connection Complete: status, handle, addr, type, enc */
        if (len >= 13 && ev[2] == 0 && !link_by_addr(h, ev + 5)) {
            /* The system took that call, and will not hear that the link is up.
             * Ended, the controller calls again. */
            put16(p, le16(ev + 3) & 0x0FFF);
            p[2] = 0x13;
            send_cmd(h, OP_DISCONNECT, p, 3);
            h->own_gone_at[h->own_gone_next & 3] = now_ms();
            h->own_gone[h->own_gone_next++ & 3] = (le16(ev + 3) & 0x0FFF) + 1;
            stand_aside(h, T_YIELD, SYSTEM_CALL_LEFT);
            log_show("%s: its link to the PS5 came here, ended", addr_str(ev + 5));
            break;
        }
        if (len >= 13 && h->call_held && memcmp(h->call_addr, ev + 5, 6) == 0) {
            h->call_held = 0;           /* the DualSense gave up */
            log_line("the call of %s is over (status %#04x)", addr_str(ev + 5), ev[2]);
        }
        if (len < 13 || !(l = link_by_addr(h, ev + 5)) || l->connected) break;
        if (ev[2] != 0) {
            log_line("%s: connection failed (status %#04x)", pad_label(l), ev[2]);
            /* A pad found in this search that did not answer the page is not
             * given up on: it is called again, up to REPAGE_TRIES more times,
             * and the search is held open meanwhile. Found late and called
             * once, it would otherwise be lost for a whole new search. */
            if (ev[2] == 0x04 && l->pairing && !l->le && h->repage_left > 0 &&
                memcmp(h->last_call, l->addr, 6) == 0) {
                long hold = now_ms() + T_REPAGE_WAIT + T_CONN_TIMEOUT + 5000;
                h->repage_left--;
                h->repage_at = now_ms() + T_REPAGE_WAIT;
                if (h->pair_until < hold) h->pair_until = hold;
                log_line("pad %s: no answer to the call; calling it again (%d more after this)",
                         addr_str(l->addr), h->repage_left);
            }
            link_free(h, l);
            break;
        }
        l->connected = 1;
        l->handle = le16(ev + 3) & 0x0FFF;
        l->t_conn = now_ms();
        log_line("%s: connected, starting it", pad_label(l));
        break;

    case 0x05:  /* Disconnection Complete: status, handle, reason */
        if (len < 6) break;
        if (!(l = link_by_handle(h, le16(ev + 3)))) {
            if (ev[2] == 0) system_lost_end(h, le16(ev + 3) & 0x0FFF);
            break;
        }
        log_line("%s: disconnected (reason %#04x)", pad_label(l), ev[5]);
        link_free(h, l);
        h->own_gone[(h->own_gone_next - 1) & 3] = 0;    /* its end has been read */
        break;

    case 0x06:  /* Authentication Complete: status, handle */
        if (len < 5 || !(l = link_by_handle(h, le16(ev + 3)))) break;
        l->ssp_stage = 0;
        if (ev[2] == 0) {
            l->auth_ok = 1;
            l->t_auth_ok = now_ms();
            break;
        }
        log_line("pad %s: authentication failed (status %#04x)", addr_str(l->addr), ev[2]);
        if (l->pin_zero) {
            /* "0000" refused: its next try gets our address, as Wii pads want. */
            memcpy(h->pin_addr, l->addr, 6);
            h->pin_addr_set = 1;
            log_line("pad %s: it refused the PIN 0000; next time this console's address", addr_str(l->addr));
        }
        if (!l->pairing) db_forget(h, l->addr);     /* the pad lost its key */
        link_disconnect(h, l, "authentication failed");
        break;

    case 0x08:  /* Encryption Change: status, handle, enabled */
        if (len < 6 || !(l = link_by_handle(h, le16(ev + 3)))) break;
        if (l->le) {
            le_on_encryption(h, l, ev[2], ev[5]);
            break;
        }
        if (ev[2] == 0 && ev[5]) {
            l->enc_on = 1;
            l->auth_ok = 1;             /* encryption implies it */
        } else if (ev[2] == 0x05 || ev[2] == 0x06) {    /* AnyController: the pad has another key, or none */
            log_line("pad %s: its key does not fit any more (status %#04x)", addr_str(l->addr), ev[2]);
            db_forget(h, l->addr);
            link_disconnect(h, l, "encryption failed");
        }
        break;

    case 0x30:  /* Encryption Key Refresh Complete: status, handle */
        if (len < 5 || !(l = link_by_handle(h, le16(ev + 3))) || !l->le) break;
        le_on_encryption(h, l, ev[2], ev[2] == 0);
        break;

    case 0x3E:  /* LE Meta */
        if (len >= 3) le_on_meta(h, ev + 2, len - 2);
        break;

    case 0x0E:  /* Command Complete: credits, opcode, return parameters */
        if (len < 6) break;
        note_answer(le16(ev + 3));
        if (le16(ev + 3) == OP_READ_RSSI && h->asked) {
            l = h->asked;
            h->asked = NULL;
            if (ev[5] == 0x02) {        /* unknown connection: its end was read by the system */
                log_line("pad %s: its link is gone", addr_str(l->addr));
                link_free(h, l);
            }
        }
        h->cc_op = le16(ev + 3);
        h->cc_len = len < (int)sizeof h->cc ? len : (int)sizeof h->cc;
        memcpy(h->cc, ev, (size_t)h->cc_len);
        break;

    case 0x0F:  /* Command Status: status, credits, opcode */
        if (len >= 6) note_answer(le16(ev + 4));
        if (len >= 6 && le16(ev + 4) == OP_INQUIRY) {
            long now = now_ms();
            if (ev[2]) log_line("inquiry: controller answered status %#04x", ev[2]);
            if (ev[2] == 0 && !h->inquiring && now >= h->inq_ours_until) {
                system_pairs(h, "the PS5 starts a search");
            } else if (ev[2] == 0x0C && h->inquiring && now - h->inq_started > 1000) {
                system_pairs(h, "the PS5's search was refused, ours was on");
            } else if (ev[2] == 0x0C && h->inq_fresh) {
                /* Not one of ours: it must not be stopped, as it was once. */
                h->inquiring = 0;
                h->pair_until = h->inq_ours_until = now;
                system_pairs(h, "the PS5 is searching already");
            } else if (ev[2] == 0x0C) {
                /* Command disallowed: an inquiry is already running, probably one
                 * an earlier run left on the chip. Stop it and wait for its end
                 * instead of asking again at once. */
                h->inquiring = 1;
                h->inq_started = now_ms();
                send_cmd(h, OP_INQUIRY_CANCEL, NULL, 0);
            } else if (ev[2] != 0) {
                h->inquiring = 0;
            }
        }
        if (len >= 6 && le16(ev + 4) == 0x200D) {     /* LE: its own handling */
            le_on_create_status(h, ev[2]);
            break;
        }
        if (len < 6 || ev[2] == 0) break;
        if (le16(ev + 4) == OP_CREATE_CONNECTION && ev[2] == 0x0B) report_existing_link();
        if (le16(ev + 4) == OP_CREATE_CONNECTION || le16(ev + 4) == 0x200D) {
            int want_le = le16(ev + 4) == 0x200D;
            for (i = 0; i < HOST_MAX_PADS; i++) {
                l = &h->links[i];
                if (l->used && !l->connected && l->le == want_le &&
                    (l->pairing || want_le)) {
                    if (!want_le && ev[2] == 0x0b && h->turned_down < TURNDOWN_TRIES) {
                        /* Usually the pad itself is calling the console: it
                         * thinks it is still linked from an earlier session,
                         * and its call stays pending for the connection accept
                         * timeout (29 s), blocking ours. It is turned down
                         * and called at once. If no call was pending, the
                         * reply to the rejection says so, and it is a real
                         * link: then it is left alone, as before. */
                        unsigned char r[7];
                        long hold = now_ms() + T_TURNDOWN_WAIT + T_CONN_TIMEOUT + 5000;
                        memcpy(r, l->addr, 6);
                        r[6] = 0x0D;            /* limited resources: it may call again later */
                        send_cmd(h, OP_REJECT_CONNECTION, r, 7);
                        memcpy(h->reject_addr, l->addr, 6);
                        h->reject_pending = 1;
                        h->turned_down++;
                        h->repage_at = now_ms() + T_TURNDOWN_WAIT;
                        if (h->pair_until < hold) h->pair_until = hold;
                        log_line("pad %s: its own call to the console was pending (it thinks it is still linked): "
                                 "turned down, calling it again", addr_str(l->addr));
                    } else if (!want_le && ev[2] == 0x0b) {
                        memcpy(h->collision_addr, l->addr, 6);
                        h->collision_blocked = 1;
                    }
                    log_line("pad %s: connection refused (status %#04x)", addr_str(l->addr), ev[2]);
                    link_free(h, l);
                }
            }
        } else if (le16(ev + 4) == OP_REJECT_CONNECTION && h->reject_pending) {
            /* There was no call to turn down: a real link holds the pad. */
            h->reject_pending = 0;
            h->repage_at = 0;
            if (h->repage_left > 0 && not_the_systems(h, h->reject_addr) &&
                memcmp(h->last_call, h->reject_addr, 6) == 0) {
                /* AnyController: what is left of a call of its own. The pad is in
                 * pairing mode, so it is on its way out: called again soon. */
                long hold = now_ms() + T_LINKED_WAIT + T_CONN_TIMEOUT + 5000;
                h->repage_left--;
                h->repage_at = now_ms() + T_LINKED_WAIT;
                if (h->pair_until < hold) h->pair_until = hold;
                log_line("pad %s: still linked from a call of its own, calling it again soon",
                         addr_str(h->reject_addr));
                break;
            }
            memcpy(h->collision_addr, h->reject_addr, 6);
            h->collision_blocked = 1;
            log_line("pad %s: no call of its own was pending; a link exists, left alone", addr_str(h->reject_addr));
        } else if (le16(ev + 4) == OP_AUTH_REQUESTED) {
            /* Usually a collision with the pad's own authentication:
             * wait and see, and ask again if nothing comes of it. */
            for (i = 0; i < HOST_MAX_PADS; i++) {
                l = &h->links[i];
                if (l->used && l->auth_sent && !l->auth_ok) {
                    l->auth_sent = 0;
                    l->t_conn = now_ms();
                }
            }
        }
        break;

    case 0x13:  /* Number Of Completed Packets: (handle, count) pairs */
        for (i = 0; i < ev[2] && 3 + i * 4 + 4 <= len; i++) {
            int done = (int)le16(ev + 3 + i * 4 + 2);
            unsigned handle = le16(ev + 3 + i * 4) & 0x0FFF;
            l = link_by_handle(h, handle);
            if (l) pool_done(pool_of(h, l), done);
            else if (handle >= SYS_HANDLE_FIRST && handle < SYS_HANDLE_FIRST + SYS_HANDLES && !was_ours(h, handle)) {
                int *owed = &h->owed[handle - SYS_HANDLE_FIRST];
                *owed = *owed + done > PS5_BUFFERS ? PS5_BUFFERS : *owed + done;
                h->n_owed += (unsigned)done;
            }
        }
        break;

    case 0x16:  /* PIN Code Request: legacy pairing */
        if (len < 8 || !(l = link_by_addr(h, ev + 2))) break;
        memset(p, 0, sizeof p);
        memcpy(p, ev + 2, 6);
        if (pin_is_address(h, l)) {
            /* Nintendo's Wii pads paired with their Sync button take the
             * host's address as their PIN, its 6 bytes as sent (wiibrew). */
            p[6] = 6;
            memcpy(p + 7, h->bdaddr, 6);
            l->pin_zero = 0;
            log_line("pad %s: PIN requested; answering with this console's address (Wii pads)", addr_str(l->addr));
        } else {
            p[6] = 4;
            memcpy(p + 7, "0000", 4);
            l->pin_zero = 1;
        }
        send_cmd(h, OP_PIN_CODE_REPLY, p, 23);
        break;

    case 0x17:  /* Link Key Request */
        if (len < 8 || !link_by_addr(h, ev + 2)) break;
        {
            db_rec *r = db_find(h, ev + 2);
            if (r) {
                memcpy(p, ev + 2, 6);
                memcpy(p + 6, r->key, 16);
                send_cmd(h, OP_LINK_KEY_REPLY, p, 22);
            } else {
                send_cmd(h, OP_LINK_KEY_NEG_REPLY, ev + 2, 6);
                l = link_by_addr(h, ev + 2);
                if (l) { l->ssp_stage = 1; l->t_ssp = now_ms(); }
            }
        }
        break;

    case 0x18:  /* Link Key Notification: addr, key, type */
        if (len < 25 || !(l = link_by_addr(h, ev + 2))) break;
        {
            db_rec *r = db_put(h, ev + 2);
            memcpy(r->key, ev + 8, 16);
            r->type = ev[24];
            db_save(h);
        }
        l->t_key = now_ms();
        log_line("pad %s: paired, key stored", addr_str(ev + 2));
        break;

    case 0x31:  /* IO Capability Request */
        if (len < 8 || !(l = link_by_addr(h, ev + 2))) break;
        send_io_cap_reply(h, ev + 2);
        l->ssp_stage = 2;
        l->t_ssp = now_ms();
        break;

    case 0x33:  /* User Confirmation Request */
        if (len < 8 || !(l = link_by_addr(h, ev + 2))) break;
        send_cmd(h, OP_USER_CONFIRM_REPLY, ev + 2, 6);
        l->ssp_stage = 3;
        break;

    default:
        break;
    }
}

/* ---- per-link state machine ---------------------------------------------- */

/* AnyController: a Switch 2 pad that is still there is told again. One that is
 * only cut off goes on calling, and connects itself again after a while. */
static void off_again(host_t *h, link_t *l, long now)
{
    if (!l->le_s.ns2 || !l->off_at || l->disconnecting || now - l->off_again < T_OFF_AGAIN) return;
    l->off_again = now;
    if (ns2_power_off(h, l)) l->off_told++;
}

/* Advances one link from whatever has happened so far. Each step waits
 * first for the pad to take it, then takes it itself, so it works for pads
 * that drive their own reconnection and for those that wait to be asked. */
static void link_step(host_t *h, link_t *l, long now)
{
    unsigned char p[3];

    /* AnyController: with few event reads, the end of a link may be read by
     * the system. A silent pad's link is asked about. */
    if (l->ready && l->connected && !l->disconnecting && !l->off_at &&
        (!h->asked || now - h->asked->t_asked > T_SILENT) &&
        now - l->t_rx > (l->prof->needs_full && l->full ? T_SILENT_STREAM : T_SILENT) &&
        now - l->t_asked > T_SILENT) {
        l->t_asked = now;
        put16(p, l->handle);
        if (reads_full(h) && l->used && l->connected && send_cmd(h, OP_READ_RSSI, p, 2)) {
            h->asked = l;
            h->full_reads_until = now_ms() + T_FULL_READS;
        }
        if (!l->used) return;
    }
    if (l->off_at) {                    /* AnyController: see host_power_off() */
        off_again(h, l, now);
        if (!l->disconnecting && now - l->off_at >= T_POWER_OFF) {
            if (l->le_s.ns2) log_line("pad %s: did not switch off, told %d times", addr_str(l->addr), l->off_told);
            link_disconnect(h, l, "switched off");
        }
        else if (l->disconnecting && now - l->off_at >= T_POWER_OFF + T_OFF_LOST) {
            /* The end of the link went to the system's driver. Kept, it would
             * make the pad's next call look like one still being set up. */
            log_line("pad %s: end of its link not seen, let go anyway", addr_str(l->addr));
            link_free(h, l);
        }
        return;
    }
    if (l->le) {
        le_step(h, l, now);
        return;
    }
    if (!l->connected) {
        if (now - l->t_create > T_CONN_TIMEOUT) link_disconnect(h, l, "no connection");
        return;
    }
    if (l->disconnecting) return;
    /* A pairing event lost on the way (taken by the system's driver, which
     * reads the same pipe) would leave the pairing waiting for the whole
     * setup time. The answer to the step that did not come is given anyway:
     * if the controller never asked, it ignores it. */
    if (l->ssp_stage && l->ssp_stage < 3 && !l->auth_ok && now - l->t_ssp > T_SSP_STALL) {
        if (l->ssp_stage == 1) {
            log_line("pad %s: no capability request after the key was refused; answering it anyway", addr_str(l->addr));
            send_io_cap_reply(h, l->addr);
            l->ssp_stage = 2;
        } else {
            log_line("pad %s: no confirmation request after our capabilities; confirming anyway", addr_str(l->addr));
            send_cmd(h, OP_USER_CONFIRM_REPLY, l->addr, 6);
            l->ssp_stage = 3;
        }
        l->t_ssp = now;
    }
    if (!l->ready && now - l->t_conn > T_SETUP_TIMEOUT) {
        link_disconnect(h, l, "setup did not finish");
        return;
    }

    /* Authentication and encryption. */
    if (!l->auth_ok) {
        if (!l->auth_sent && now - l->t_conn >= (l->pairing ? 0 : T_SELF_AUTH)) {
            put16(p, l->handle);
            send_cmd(h, OP_AUTH_REQUESTED, p, 2);
            l->auth_sent = 1;
            l->t_auth = now;
        } else if (l->t_key && now - l->t_key > T_SEC_STALL) {
            /* AnyController: any of these events can go to the system. Waiting
             * for one cost the whole setup time, and then the link. */
            log_line("pad %s: key agreed, end of the authentication not seen: going on", addr_str(l->addr));
            l->auth_ok = 1;
            l->t_auth_ok = now;
        } else if (l->auth_sent && !l->pairing && now - l->t_auth > T_AUTH_STALL) {
            log_line("pad %s: no word of the authentication, asking again", addr_str(l->addr));
            l->auth_sent = 0;
        }
        return;
    }
    if (!l->enc_on) {
        if (!l->enc_sent && now - l->t_auth_ok >= (l->pairing ? 0 : T_SELF_ENCRYPT)) {
            put16(p, l->handle);
            p[2] = 1;
            send_cmd(h, OP_SET_ENCRYPTION, p, 3);
            l->enc_sent = 1;
            l->t_enc = now;
        } else if (l->enc_sent && now - l->t_enc > T_SEC_STALL) {   /* AnyController: as above */
            unsigned handle = l->handle;
            int on;
            put16(p, handle);
            on = hci_sync(h, OP_READ_ENC_KEY_SIZE, p, 2);   /* refused while there is no encryption */
            if (!l->used || !l->connected || l->handle != handle || l->enc_on) return;
            log_line("pad %s: encryption not heard of, the chip says it is %s", addr_str(l->addr), on ? "on" : "off");
            l->t_enc = now_ms();
            if (on) l->enc_on = 1;
            else l->enc_sent = 0;
        }
        return;
    }
    if (!l->t_secure) {
        l->t_secure = now;
        log_line("pad %s: link encrypted", addr_str(l->addr));
    }

    /* Which pad is it: the store, the pad's Device ID record, and for pads
     * with no profile, the pad's own HID descriptor. */
    if (!l->ids_known && !l->sdp_query) {
        db_rec *r = db_find(h, l->addr);
        if (r && (r->vid || r->pid)) {
            l->vid = r->vid;
            l->pid = r->pid;
            l->ids_known = 1;
        } else {
            sdp_start(l, SDP_Q_IDS);
        }
    }
    if (l->ids_known && !l->prof && !l->sdp_query) {
        l->prof = profile_find(l->vid, l->pid);
        if (l->prof && l->prof->setup) l->prof->setup(l->pctx.bytes, l->vid, l->pid);
        if (!l->prof) {
            log_line("pad %s: %04x:%04x has no profile, reading its HID descriptor",
                     addr_str(l->addr), l->vid, l->pid);
            sdp_start(l, SDP_Q_DESC);
        }
    }
    if (l->sdp_query) {
        sdp_step(h, l, now);
        return;
    }
    if (l->disconnecting || !l->prof) return;
    if (l->sdp.st == CH_OPEN) chan_close(h, l, &l->sdp);

    /* HID channels: control, then interrupt. */
    chan_tick(h, l, &l->ctrl, now);
    chan_tick(h, l, &l->intr, now);
    if (l->ctrl.st == CH_CLOSED && now - l->t_secure >= T_SELF_CHANNELS)
        chan_connect(h, l, &l->ctrl);
    if (l->ctrl.st == CH_OPEN && l->intr.st == CH_CLOSED &&
        now - l->ctrl.t_state >= T_INTR_AFTER)
        chan_connect(h, l, &l->intr);

    if (!l->ready) {
        if (l->ctrl.st == CH_OPEN && l->intr.st == CH_OPEN) link_ready(h, l);
        return;
    }

    init_tick(h, l, now);
    if (l->prof->rumble_refresh_ms && (l->out.strong || l->out.weak) &&
        now - l->t_out >= l->prof->rumble_refresh_ms)
        send_output(h, l);
}

/* ---- pumping ---------------------------------------------------------------- */

static void pump(host_t *h, int timeout_ms)
{
    unsigned char buf[HCI_PKT_MAX];
    int n;

    if (h->hci.ops->pump(h->hci.ctx, timeout_ms) < 0) h->dead = 1;
    if (h->ev.idle) h->ev.idle(h->ev.ud);
    while ((n = h->hci.ops->next_event(h->hci.ctx, buf, (int)sizeof buf)) > 0) {
        h->last_rx = now_ms();
        on_event(h, buf, n);
    }
    while ((n = h->hci.ops->next_acl(h->hci.ctx, buf, (int)sizeof buf)) > 0) {
        h->last_rx = now_ms();
        on_acl(h, buf, n);
    }
}

/* AnyController: opens every event read and makes sure they are being served.
 * Reads are served in the order they were queued, so after a time without ours
 * the system's come first: the next few events, the reply to our own command
 * among them, would be theirs. A harmless question is repeated until its answer
 * comes here. Returns 0 if the events are being left to the system on purpose. */
static int reads_full(host_t *h)
{
    int i;

    if (yielding(h, now_ms())) return 0;
    if (h->reads_now >= HOST_EV_READS || !h->hci.ops->event_reads) return 1;
    h->full_reads_until = now_ms() + T_FULL_READS;
    reads_for(h, HOST_EV_READS);
    for (i = 0; i < 8 && !h->dead; i++) {
        long deadline = now_ms() + 15;     /* the first one is often the system's */

        h->cc_op = 0;
        if (!h->hci.ops->cmd(h->hci.ctx, OP_READ_BUFFER_SIZE, NULL, 0)) break;
        while (h->cc_op != OP_READ_BUFFER_SIZE && now_ms() < wait_until(deadline)) pump(h, 5);
        if (h->cc_op == OP_READ_BUFFER_SIZE) break;
    }
    h->full_reads_until = now_ms() + T_FULL_READS;
    return 1;
}

static void start_inquiry(host_t *h)
{
    /* General inquiry, ~10 s, unlimited responses. */
    static const unsigned char inq[5] = { 0x33, 0x8B, 0x9E, INQUIRY_LEN, 0x00 };

    if (send_cmd(h, OP_INQUIRY, inq, 5)) {
        long now = now_ms();
        h->inquiring = 1;
        h->inq_started = now;
        h->inq_fresh = now >= h->inq_ours_until;
        h->inq_ours_until = now + INQUIRY_LEN * 1280L + T_INQ_STRAY;
    } else {
        static int fails;
        if (fails++ < 5) log_line("inquiry: the command could not be sent");
    }
}

/* Pairing in progress: a search window open, a call to repeat, or a pad
 * being linked. */
static int pairing_busy(const host_t *h, long now)
{
    int i;

    if (now < h->pair_until || h->repage_at) return 1;
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && (h->links[i].off_at || (h->links[i].pairing && !h->links[i].ready))) return 1;
    return 0;
}

/* AnyController: whether events are needed here now. The rest of the time they
 * are all left to the system. */
static int reads_wanted(host_t *h, long now)
{
    int i;

    if (pairing_busy(h, now) || now < h->full_reads_until || h->inquiring || h->le_scanning || h->listen_end) return 1;
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && (!h->links[i].ready || h->links[i].disconnecting || h->links[i].off_at)) return 1;
    return 0;
}

int host_search(host_t *h, int ms)
{
    long now = now_ms();

    if (h->dead || pairing_busy(h, now) || yielding(h, now) || h->aside_due || h->search_at || h->listen_end) return 0;
    h->collision_blocked = 0;
    h->turned_down = 0;
    h->fresh_left = FRESH_LINK_TRIES;
    h->reject_pending = 0;
    h->search_ms = ms;
    h->search_at = now;         /* or as soon as the door has been shut for long enough */
    return 1;
}

/* Test versions: how the input of each pad arrives, and what went on during the
 * longest gap. */
static void stats(host_t *h, long now)
{
    int i, why = 0;

    if (!log_testing()) return;
    if (h->inquiring) why |= WHY_SEARCH;
    if (now < h->acl_hold_until) why |= WHY_PAUSE;
    if (h->listen_end) why |= WHY_LISTEN;
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && !h->links[i].ready) why |= WHY_LINKING;
    for (i = 0; i < HOST_MAX_PADS; i++) h->links[i].why |= why;
    if (now < h->stats_at) return;
    for (i = 0; i < HOST_MAX_PADS && h->stats_at; i++) {
        link_t *l = &h->links[i];
        if (!l->used || !l->ready || !l->n_rx) continue;
        log_line("input of slot %d: %u a second, %u gaps of 100 ms or more, the longest %ld ms%s%s%s%s", i,
                 l->n_rx * 1000 / T_STATS, l->n_late, l->gap, l->gap_why & WHY_SEARCH ? ", searching" : "",
                 l->gap_why & WHY_PAUSE ? ", paused" : "", l->gap_why & WHY_LISTEN ? ", listening" : "",
                 l->gap_why & WHY_LINKING ? ", another one connecting" : "");
        l->n_rx = l->n_late = 0;
        l->gap = 0;
    }
    if (h->sys_packets || h->n_owed || h->n_given)
        log_line("of the PS5's controllers: %u packets and %u reports read here, %u given back", h->sys_packets,
                 h->n_owed, h->n_given);
    h->sys_packets = h->n_owed = h->n_given = 0;
    h->stats_at = now + T_STATS;
}

void host_poll(host_t *h, int timeout_ms)
{
    long now;
    int i, linking = 0, busy = 0;

    if (!h) return;                     /* no Bluetooth: nothing to do */

    pump(h, timeout_ms);
    now = now_ms();
    stats(h, now);
    /* Event reads: all of them while pairing or waiting for a reply, none
     * while idle. */
    if (!h->dead) {
        if (reads_wanted(h, now)) reads_full(h);
        else reads_for(h, 0);
        if (h->hci.ops->acl_reads) h->hci.ops->acl_reads(h->hci.ctx, data_reads(h, now));
        now = now_ms();
    }
    if (!h->dead) settle(h, now);
    for (i = 0; i < HOST_MAX_PADS; i++) {
        if (!h->links[i].used) continue;
        link_step(h, &h->links[i], now);
        /* An inquiry takes the air from a pad being started, and from the
         * command that switches one off. */
        if (h->links[i].used && (h->links[i].off_at || (!h->links[i].ready &&
            (h->links[i].le ? h->links[i].connected : h->links[i].pairing)))) linking = 1;
    }
    le_poll(h, now);

    /* A controller that stopped answering (rest mode can leave the USB
     * device open but deaf) is probed, and given up if still silent. */
    /* While the events are left to the system on purpose (see yield), the
     * silence is ours: no probing, or the controller would be declared lost
     * and Bluetooth reopened in the middle of a search. */
    if (h->yield_until && now < h->yield_until + T_PROBE_IDLE) {
        h->probes = 0;
    } else if (now - h->last_rx > T_PROBE_IDLE) {
        if (h->probes >= PROBE_TRIES && now - h->probe_at > T_PROBE_WAIT) {
            if (!h->dead) log_line("controller silent after %d probes: transport lost", h->probes);
            h->dead = 1;
        } else if (h->probes < PROBE_TRIES && now - h->probe_at > T_PROBE_WAIT) {
            reads_full(h);
            h->full_reads_until = now_ms() + T_FULL_READS;
            send_cmd(h, OP_READ_BUFFER_SIZE, NULL, 0);     /* any reply will do */
            h->probe_at = now;
            h->probes++;
        }
    } else {
        h->probes = 0;
    }

    /* Keep searching through the pairing window, one pad at a time.
     * The end-of-inquiry event can be lost on the way (another reader of the
     * chip's events takes a piece of it): an inquiry lasts about 10 s, so one
     * that has gone on for 14 s is over, and the search must carry on. */
    if (h->inquiring && now - h->inq_started > (long)INQUIRY_LEN * 1280 + 4000) stop_inquiry(h);
    if (h->defer_at && !linking && now - h->defer_at >= T_EIR_WAIT) {
        unsigned char rec[14];
        memcpy(rec, h->defer_rec, sizeof rec);
        h->defer_at = 0;
        log_line("found gamepad %s; no complete answer came in time, calling it anyway (%ld ms of search)",
                 addr_str(rec), now - h->search_started);
        pair_with(h, rec);
        /* pair_with may allocate a link: do not start another inquiry in
         * this same poll with the stale value of linking. */
        for (i = 0; i < HOST_MAX_PADS; i++)
            if (h->links[i].used && h->links[i].pairing && !h->links[i].ready &&
                !h->links[i].le) linking = 1;
    }
    if (h->repage_at && now >= h->repage_at) {
        unsigned char rec[14];
        memcpy(rec, h->last_call, sizeof rec);
        h->repage_at = 0;
        h->reject_pending = 0;
        h->in_repage = 1;
        pair_with(h, rec);
        h->in_repage = 0;
        for (i = 0; i < HOST_MAX_PADS; i++)
            if (h->links[i].used && h->links[i].pairing && !h->links[i].ready &&
                !h->links[i].le) linking = 1;
    }
    if (h->aside_due) {
        go_aside(h);
        return;
    }
    if (h->cut_due) {
        h->cut_due = 0;
        cut_system_link(h, h->check_link);
        h->check_link = -1;
        return;
    }
    if (h->call_until && now >= h->call_until) {
        call_failed(h);
        return;
    }
    for (i = 0; i < HOST_MAX_PADS; i++)
        busy |= h->links[i].used && (!h->links[i].ready || h->links[i].disconnecting || h->links[i].off_at);
    if (busy && h->door == DOOR_OURS) {         /* one at a time */
        h->listen_end = 0;
        h->le_listen = 0;
        door(h, DOOR_SHUT);
    } else if (!busy && !h->dead && !yielding(h, now)) {
        if (h->search_at) {
            if (h->door != DOOR_SHUT) door(h, DOOR_SHUT);
            now = now_ms();
            if (now >= h->quiet_until) {
                h->search_at = 0;
                h->search_started = now;
                h->pair_until = now + h->search_ms;
            }
        } else if (now >= h->pair_until && !h->repage_at && !h->defer_at && !h->inquiring) {
            mind_the_door(h, now);
        }
        now = now_ms();
    }
    if (now < h->pair_until && !h->inquiring && !linking && !h->repage_at) start_inquiry(h);
    if (h->inquiring && (now >= h->pair_until || linking)) stop_inquiry(h);
}

void host_power_off(host_t *h, int slot)
{
    unsigned char buf[32];
    link_t *l;
    int i, n = 0, others = 0;

    if (slot < 0 || slot >= HOST_MAX_PADS) return;
    l = &h->links[slot];
    if (!l->used || l->disconnecting || l->off_at) return;
    /* The search for more pads takes the whole radio: while it went on, both
     * Joy-Con 2 missed this command six times in a row. */
    h->pair_until = now_ms();
    stop_inquiry(h);
    le_scan_stop(h);
    for (i = 0; i < HOST_MAX_PADS; i++)
        others |= &h->links[i] != l && h->links[i].used && !h->links[i].off_at && !h->links[i].disconnecting;
    if (!others) finish_data(h, 60);
    if (!l->used || l->disconnecting) return;
    if (l->le) {                        /* it may go on advertising for a moment */
        memcpy(h->le_off[h->le_off_next].addr, l->addr, 6);
        h->le_off[h->le_off_next].until = now_ms() + T_LE_OFF;
        h->le_off[h->le_off_next].since = now_ms();
        h->le_off[h->le_off_next].done = 0;
        h->le_off_next = (h->le_off_next + 1) % HOST_MAX_PADS;
    }
    if (l->connected && l->ready && !l->le_s.ns2)
        n = profile_power_off(l->prof, l->pctx.bytes, buf + 1, (int)sizeof buf - 1);
    if (n > 0 ? send_report(h, l, buf, n) : l->connected && l->le_s.ns2 && ns2_power_off(h, l)) {
        /* The link is not ended at once: that could drop the command before
         * it is on the air. link_step() ends it if the pad does not. */
        log_line("pad %s: told to switch off", addr_str(l->addr));
        l->off_at = l->off_again = now_ms();
        l->off_told = 1;
        return;
    }
    link_disconnect(h, l, "switched off");
}

int host_transport_lost(const host_t *h) { return h->dead; }

/* ---- controller setup ----------------------------------------------------- */

/* Sends a command and waits for its Command Complete. The reply can go to
 * the system's driver, so the command is sent again; those used here are
 * safe to repeat. */
int hci_sync(host_t *h, unsigned op, const void *p, int plen)
{
    int attempt;

    if (!reads_full(h)) return 0;
    for (attempt = 1; attempt <= 3; attempt++) {
        long deadline = now_ms() + (attempt == 3 ? 3000 : 1000);

        h->cc_op = 0;
        if (!send_cmd(h, op, p, plen)) return 0;
        while (h->cc_op != op && now_ms() < wait_until(deadline)) pump(h, 20);
        if (h->cc_op == op) return h->cc_len > 5 && h->cc[5] == 0;
        if (stop_limit && now_ms() >= stop_limit) return 0;
    }
    log_line("command %#06x: no reply", op);
    return 0;
}

/* Prepares the controller, changing as little of it as it can. The
 * controller is shared with the system's driver, so:
 *   - no reset, no name, no class of device, no inquiry mode;
 *   - the event mask: needed, as Secure Simple Pairing events (IO
 *     capability, user confirmation) are off in the default mask. There is
 *     no command to read it back, so it is left as set;
 *   - Simple Pairing mode: only written if off. It cannot be turned off
 *     again once on, by specification;
 *   - page scan: needed for paired pads to reconnect by themselves. The
 *     value found is kept and put back on close, unless someone else has
 *     changed it meanwhile. */
static int setup(host_t *h)
{
    /* Connection Request included. Leaving it out is not known to hand the call
     * to the system, and could keep a DualSense from reconnecting. */
    static const unsigned char mask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F };
    static const unsigned char one[1] = { 1 };
    h->reads_now = 0;
    if (h->hci.ops->event_len) h->hci.ops->event_len(h->hci.ctx, HCI_PKT_MAX);
    if (!hci_sync(h, OP_READ_BUFFER_SIZE, NULL, 0) || h->cc_len < 13) return 0;
    h->acl_mtu = le16(h->cc + 6);
    h->br.credits = h->br.max = (int)le16(h->cc + 9);
    log_line("controller: %d ACL buffers of %u bytes", h->br.max, h->acl_mtu);

    if (!hci_sync(h, OP_SET_EVENT_MASK, mask, 8)) return 0;
    if (!hci_sync(h, OP_READ_SSP_MODE, NULL, 0) || h->cc_len < 7 || h->cc[6] != 1) {
        if (!hci_sync(h, OP_WRITE_SSP_MODE, one, 1)) return 0;
        log_line("controller: Simple Pairing turned on");
    }
    if (!hci_sync(h, OP_READ_SCAN_ENABLE, NULL, 0) || h->cc_len < 7) return 0;
    h->scan_orig = h->cc[6];
    /* Off, or with our own timing, it was left so by a run that was cut off. */
    h->scan_orig |= 0x02;
    h->ps_orig_iv = PS_SYS_INTERVAL;
    h->ps_orig_win = PS_SYS_WINDOW;
    if (hci_sync(h, OP_READ_PAGE_SCAN_ACT, NULL, 0) && h->cc_len >= 10 && le16(h->cc + 8) * 8 > le16(h->cc + 6)) {
        h->ps_orig_iv = le16(h->cc + 6);
        h->ps_orig_win = le16(h->cc + 8);
    }
    /* Interlaced: a call is heard within one interval instead of up to 1.28 s. */
    h->ps_type_orig = -1;
    if (hci_sync(h, OP_READ_PAGE_SCAN_TYPE, NULL, 0) && h->cc_len >= 7 && h->cc[6] != 1) {
        h->ps_type_orig = h->cc[6];
        if (!hci_sync(h, OP_WRITE_PAGE_SCAN_TYPE, one, 1)) h->ps_type_orig = -1;
    }
    h->check_link = -1;
    h->door = DOOR_SYSTEM;
    h->ps_ours = 0;

    if (hci_sync(h, OP_READ_BD_ADDR, NULL, 0) && h->cc_len >= 12) memcpy(h->bdaddr, h->cc + 6, 6);
    log_line("controller address %s", addr_str(h->bdaddr));
    le_setup(h);
    return 1;
}

/* Puts back what setup() changed and nobody has changed since. */
static void restore(host_t *h)
{
    unsigned char type = (unsigned char)h->ps_type_orig;

    le_shutdown(h);
    if (h->ps_type_orig >= 0) ask(h, OP_WRITE_PAGE_SCAN_TYPE, &type, 1);
    door(h, DOOR_SYSTEM);
    /* What was read here of the PS5's goes back before the end: see "the PS5's buffers". */
    if (read_nothing(h)) {
        long end = now_ms() + 80;
        h->call_until = 0;
        while (!h->dead && now_ms() < end) {
            int i, owed = 0;
            for (i = 0; i < SYS_HANDLES; i++) owed += h->owed[i];
            if (!owed) break;
            settle(h, now_ms());
            pump(h, 1);
        }
    }
    log_line("radio: calls are the system's again");
}

host_t *host_open(hci_t hci, const char *db_path, const host_events *ev)
{
    host_t *h = calloc(1, sizeof *h);

    if (!h) return NULL;
    h->hci = hci;
    if (ev) h->ev = *ev;
    snprintf(h->db_path, sizeof h->db_path, "%s", db_path);
    {
        const char *slash = strrchr(db_path, '/');
        int dir = slash ? (int)(slash - db_path) : 1;
        snprintf(h->map_dir, sizeof h->map_dir, "%.*s/maps", dir, slash ? db_path : ".");
    }
    {
        const char *slash = strrchr(db_path, '/');
        int dir = slash ? (int)(slash - db_path) : 1;
        snprintf(h->ban_path, sizeof h->ban_path, "%.*s/ban.txt", dir, slash ? db_path : ".");
    }
    db_load(h);
    ban_load(h);
    if (h->ndb) h->away_since = now_ms();       /* AnyController: they may call at any moment */
    h->last_rx = h->opened_at = now_ms();
    if (!setup(h)) {
        free(h);
        return NULL;
    }
    /* An earlier run that was cut off may have left a search going on the
     * chip, which then refuses ours ("command disallowed") for a while. Ending
     * a search that is not running is harmless. */
    send_cmd(h, OP_INQUIRY_CANCEL, NULL, 0);
    h->inq_ours_until = now_ms() + T_INQ_STRAY;
    g_host = h;
    return h;
}

void host_close(host_t *h)
{
    int i;
    long deadline;

    if (!h) return;
    if (!h->dead && yielding(h, now_ms())) {    /* else nothing could be put back below */
        h->yield_until = 0;
        h->hci.ops->yield(h->hci.ctx, 0);
    }
    if (!h->dead) {                     /* AnyController: pads are switched off, not just let go */
        int waiting = 0;
        /* When nothing is going on the system reads the events, and got the
         * pads' confirmation that they are off: this waited for it in vain. */
        for (i = 0; i < HOST_MAX_PADS && !h->links[i].used; i++) {}
        if (i < HOST_MAX_PADS) reads_full(h);
        le_shutdown(h);         /* before the links are let go: it cancels a call in progress */
        for (i = 0; i < HOST_MAX_PADS; i++) {
            if (!h->links[i].used || !h->links[i].ready) continue;
            host_power_off(h, i);
            waiting |= h->links[i].off_at != 0;
        }
        deadline = now_ms() + T_POWER_OFF;
        while (waiting && !h->dead && now_ms() < deadline &&
               !(stop_limit && now_ms() >= stop_limit - T_RESTORE)) {
            pump(h, 20);
            for (i = 0; i < HOST_MAX_PADS; i++)
                if (h->links[i].used) off_again(h, &h->links[i], now_ms());
            waiting = 0;
            for (i = 0; i < HOST_MAX_PADS; i++) waiting |= h->links[i].used && h->links[i].off_at != 0;
        }
    }
    for (i = 0; i < HOST_MAX_PADS; i++) {
        if (!h->links[i].used) continue;
        if (h->dead) link_free(h, &h->links[i]);    /* nothing to tell the pad */
        else link_disconnect(h, &h->links[i], "closing");    /* the pad keeps its key: it reconnects next time */
    }
    deadline = now_ms() + 2000;
    for (;;) {
        int any = 0;
        for (i = 0; i < HOST_MAX_PADS; i++) any |= h->links[i].used;
        /* When stopping, leaves time to put the chip's settings back. */
        if (!any || now_ms() >= deadline || (stop_limit && now_ms() >= stop_limit - T_RESTORE)) break;
        pump(h, 20);
    }
    if (!h->dead) stop_inquiry(h);      /* leave no search running */
    if (!h->dead) restore(h);
    g_host = NULL;
    if (h->hci.ops->close) h->hci.ops->close(h->hci.ctx);
    free(h);
}

void host_set_player(host_t *h, int slot, int player)
{
    unsigned char buf[1 + 64];
    uint8_t strong, weak;
    link_t *l;
    int n;

    if (slot < 0 || slot >= HOST_MAX_PADS || player < 0 || player > 4) return;
    l = &h->links[slot];
    if (!l->used) return;
    strong = l->out.strong;
    weak = l->out.weak;
    if (player) l->out = k_player_colours[player - 1];
    l->out.player = (uint8_t)player;
    l->out.strong = strong;
    l->out.weak = weak;
    if (!l->ready || l->le_s.ns2) return;       /* sent with its start-up; or by ns2_step() */
    n = profile_lights(l->prof, l->pctx.bytes, player, buf + 1, (int)sizeof buf - 1);
    if (n > 0) send_report(h, l, buf, n);
    else send_output(h, l);
}
