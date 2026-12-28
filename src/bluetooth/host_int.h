/* The host's internals, shared by the Classic (host.c) and LE (le.c) halves
 * of the stack. Not for use outside them. */
#ifndef PH_HOST_INT_H
#define PH_HOST_INT_H

#include "host.h"
#include "profiles.h"

#include <stdint.h>

/* ---- protocol constants ------------------------------------------------- */

/* HCI opcodes: OGF << 10 | OCF. */
#define OP_INQUIRY              0x0401
#define OP_INQUIRY_CANCEL       0x0402
#define OP_CREATE_CONNECTION    0x0405
#define OP_DISCONNECT           0x0406
#define OP_ACCEPT_CONNECTION    0x0409
#define OP_REJECT_CONNECTION    0x040A
#define OP_READ_PAGE_SCAN_TYPE  0x0C46
#define OP_WRITE_PAGE_SCAN_TYPE 0x0C47
#define OP_LINK_KEY_REPLY       0x040B
#define OP_LINK_KEY_NEG_REPLY   0x040C
#define OP_PIN_CODE_REPLY       0x040D
#define OP_AUTH_REQUESTED       0x0411
#define OP_SET_ENCRYPTION       0x0413
#define OP_IO_CAP_REPLY         0x042B
#define OP_USER_CONFIRM_REPLY   0x042C
#define OP_SET_EVENT_MASK       0x0C01
#define OP_WRITE_SCAN_ENABLE    0x0C1A
#define OP_READ_PAGE_SCAN_ACT   0x0C1B
#define OP_WRITE_PAGE_SCAN_ACT  0x0C1C
#define OP_WRITE_SSP_MODE       0x0C56
#define OP_READ_BUFFER_SIZE     0x1005
#define OP_READ_BD_ADDR         0x1009
#define OP_READ_RSSI            0x1405
#define OP_READ_ENC_KEY_SIZE    0x1408
#define OP_READ_SCAN_ENABLE     0x0C19
#define OP_READ_SSP_MODE        0x0C55

#define CID_SIGNALING   0x0001
#define PSM_SDP         0x0001
#define PSM_HID_CTRL    0x0011
#define PSM_HID_INTR    0x0013

/* Our ends of a link's channels (CIDs are per link). */
#define CID_SDP         0x0040
#define CID_CTRL        0x0041
#define CID_INTR        0x0042

/* L2CAP signaling codes. */
#define SIG_REJECT      0x01
#define SIG_CONN_REQ    0x02
#define SIG_CONN_RSP    0x03
#define SIG_CFG_REQ     0x04
#define SIG_CFG_RSP     0x05
#define SIG_DISC_REQ    0x06
#define SIG_DISC_RSP    0x07
#define SIG_ECHO_REQ    0x08
#define SIG_ECHO_RSP    0x09
#define SIG_INFO_REQ    0x0A
#define SIG_INFO_RSP    0x0B

/* HID transaction headers. */
#define HID_DATA_INPUT  0xA1
#define HID_DATA_OUTPUT 0xA2
#define HID_CONTROL_UNPLUG 0x15

/* ---- timing (ms) -------------------------------------------------------- */

#define T_SELF_AUTH      800    /* a reconnecting pad may authenticate itself */
#define T_SELF_ENCRYPT  1500    /* ... and start encryption itself */
#define T_SELF_CHANNELS 1200    /* ... and open its own HID channels */
#define T_INTR_AFTER     500    /* interrupt channel after control */
#define T_CONN_TIMEOUT 20000    /* paging a pad */
#define T_SETUP_TIMEOUT 15000   /* connection to ready */
#define T_YIELD         45000   /* events left to the system after a call that is not ours: longer than two
                                 * of a DualSense's attempts, some 20 s apart, so its next one reaches the system */
#define T_LEAVING        5000   /* ... and while the PS5 disconnects one of its controllers */
#define T_HANDED         8000   /* a call handed to the PS5 (see "one press" in host.c) has worked by then */
#define T_TOLD_AGAIN     2500   /* ... and a DualSense turned down does not call again by itself after that */
#define SYS_HANDLE_FIRST 0x32   /* the chip numbers its Classic links from here, */
#define SYS_HANDLES        12   /* and this many are looked at */
#define T_ASIDE_PLAYING 20000   /* the PS5 is searching while pads of ours are connected: they pause this long */
#define T_FINISH_DATA     600   /* our reads of data are given this long to finish before a call is handed over */
#define T_ASIDE_TOLD    12000   /* a DualSense told to call again calls the PS5 itself: our pads pause this long */
#define T_REFUSED       60000   /* ... which is done if the PS5 did not take a call handed over this recently */
#define T_CUT            1000   /* nothing is read this long after a link of the PS5's was ended for it */
/* Who may call (see "the door" in host.c). */
#define T_QUIET          2400   /* a connection to the system that has begun is set up by then */
#define T_LISTEN          450   /* we listen for this long... */
#define T_LISTEN_EVERY   2500   /* ... this often */
#define T_LISTEN_PLAYING 3500   /* ... and this often while pads of ours are connected */
#define T_SHARE_SYSTEM   1800   /* only LE pads are awaited: the system may be called for this long... */
#define T_SHARE_LISTEN    700   /* ... and after T_QUIET we listen for them */
#define T_START_CLASSIC 60000   /* Classic pads of an earlier session are awaited this long */
#define T_CHECK          6000   /* the PS5 checks a new DualSense, which takes it 2 s: nothing is read meanwhile */
#define T_CHECKED         100   /* ... nor this soon after */
#define T_ASIDE_PAIRING 60000   /* AnyController: ... and while a controller is paired with the system */
#define T_ASIDE_GAP     10000   /* between two of those, so that ours are looked for now and then */
#define T_INQ_STRAY      3000   /* results of our own search still come this long after its end */
#define T_CHAN_CONNECT  2500
#define T_SEC_STALL      800    /* AnyController: a step of the encryption not heard of by then is asked about */
#define T_AUTH_STALL    3000    /* ... and an authentication started again */
#define T_LINKED_WAIT   2500    /* ... and a pad that the chip says is linked already called again */
#define HOST_MINE          8
#define T_CFG_RESEND    1200
#define CFG_TRIES          6
#define T_CFG_TIMEOUT   4000    /* the pad's own request may have been lost */
#define T_SDP_RESEND    2000
#define SDP_TRIES          3
#define T_INIT_STEP       60    /* between wake-up reports */
#define T_INIT_RETRY     800    /* before repeating an unanswered sequence */
#define INIT_ROUNDS        5
#define T_INIT_SLOW     3000    /* after INIT_ROUNDS: keep asking, more slowly, until it switches */

#define SDP_Q_IDS          1    /* Device ID: vendor and product */
#define SDP_Q_DESC         2    /* HID report descriptor, for the generic profile */
#define SDP_RECORDS        8    /* service records looked at when asking in two steps */
#define T_PROBE_IDLE   60000    /* nothing heard for this long: probe */
#define T_SSP_STALL      3000   /* pairing step answered but the next event never came: answer the next step anyway */
#define REPAGE_TRIES        2   /* extra calls to a pad that did not answer the first one (page timeout) */
#define T_REPAGE_WAIT     500   /* between a failed call and the next */
#define PS_OURS_INTERVAL 0x0080 /* listening for calls ourselves: 11 ms every 80 */
#define PS_OURS_WINDOW   0x0012
#define PS_PLAY_INTERVAL 0x0100 /* ... every 160 while pads of ours are connected */
#define T_STATS         30000   /* test versions: how the input arrives, this often */
#define PS_SYS_INTERVAL     668 /* the system's own setting, if it cannot be told any more */
#define PS_SYS_WINDOW       334
#define INQUIRY_LEN         8   /* in units of 1.28 s */
#define HOST_EV_READS      24   /* event reads the USB transport keeps (all of them) */
#define TURNDOWN_TRIES      3   /* calls of the pad itself turned down in one search, to call it instead */
#define T_TURNDOWN_WAIT  2000   /* between turning its call down and calling it (0.6.19: 700 was too soon for the 8BitDo) */
#define FRESH_LINK_TRIES    1   /* links dropped and made again in one search when the pad has no resources for a channel */
#define T_FRESH_LINK     3000   /* between dropping such a link and calling again */
#define T_EIR_WAIT     20000    /* a pad found with an empty answer: wait this long for a complete one before calling it */
#define T_POWER_OFF      600    /* AnyController: a pad told to switch off gets this long to end the link itself */
#define T_OFF_AGAIN      100    /* ... a Switch 2 pad is told again this often: it does not always do it */
#define T_RESTORE        250    /* AnyController: kept for the chip's settings when the payload stops */
#define T_OFF_LOST      2000    /* ... and its Disconnection Complete this long to arrive */
#define T_FULL_READS     200    /* AnyController: all event reads are kept this long after a command */
#define HOST_ACL_READS     20   /* if no DualSense sends its input the same way */
/* The system keeps one read. Reads are served in turn, so with n of ours a
 * DualSense keeps 1 of n + 1 of its inputs, some 380 a second, and our pads n. With
 * 20 one was left with 18 a second and could not be used. */
#define ACL_READS_SHARED    3   /* it keeps about 95 a second, and a Pro Controller 50 of its 66 */
/* ... on average: one more or less, changed every few ms. Reads are served strictly in
 * turn and the controllers send at fixed times, so with always 3 the PS5's read can
 * meet the same controller again and again: a Joy-Con was left with 11 inputs a second
 * of 66, with gaps of up to 0.7 s, while the others had 50. */
#define T_VARY              4   /* at least this long, */
#define T_VARY_MORE         8   /* and up to this much longer */
#define ACL_READS_LINKING   8   /* while a pad of ours is set up: a packet lost costs a second there */
#define T_SHARED        10000   /* until none of its input has come for this long */
#define T_GIVE_BACK         5   /* between two packets that give a lost report back */
#define T_NO_ANSWER      3500   /* the PS5 did not get on with a call handed to it: it may be out of buffers */
#define PS5_BUFFERS         8
#define T_KNOWN_LINKS   20000   /* the PS5's links are counted this often */
#define T_SILENT_STREAM  800    /* AnyController: a pad that streams all the time went silent: is its link up? */
#define T_SILENT        3000    /* ... and one that only reports changes */
#define T_AWAY_CLASSIC 600000   /* a paired pad switched off is waited for this long (it can still be paired anew) */
#define T_AWAY_LE       60000   /* ... an LE one: waiting means scanning, which costs the other pads air time */
#define T_LE_OFF         5000   /* an LE pad switched off is not taken back for this long, */
#define T_LE_LOST        600    /* AnyController: a call not answered by then may have been, unseen */
#define T_LE_LOST_MORE  1500    /* ... asked again this often */
#define LE_FAST             6   /* a Switch 2 pad is asked for its input every 7.5 ms, */
#define LE_SHARED          12   /* ... or every 15 with CROWD Classic controllers around: a pair of Joy-Cons */
#define CROWD               2   /* at 7.5 takes up to half of the air, and the others lag behind */
#define T_INTERVAL      10000   /* changed no more often than this */
#define LE_HANDLE_FIRST 0x200   /* the PS5's chip numbers its LE links from here */
#define LE_HANDLES         8
#define OP_LE_READ_CHANNEL_MAP 0x2015
#define T_LE_OFF_MORE    3000   /* ... nor until it has been quiet for this long */
#define T_LE_OFF_MAX    15000   /* ... but for this long at most: its owner may be pressing its buttons */
#define T_LE_OFF_DONE    1500   /* the same for one that did switch off: a button brings it back at once */
#define T_AWAY_LE_SLOW 600000   /* a Switch 2 pad is waited for this long, after T_AWAY_LE with little air time */
#define T_OWN_LATE      10000   /* the end of a link of ours, already given up on, may still come */
#define T_PROBE_WAIT    2000    /* between probes */
#define PROBE_TRIES        3

/* ACL flow control on the shared controller: a few Number Of Completed
 * Packets reports go to the system's driver, so a packet without a report
 * after INFLIGHT_MS is taken as sent. */
#define INFLIGHT_MAX      64
#define INFLIGHT_MS       60

#define DB_MAX            16
#define DB_REC            64    /* one record in the store file */
#define DB_MAGIC     "WHATEVERPAD02"

/* ---- state -------------------------------------------------------------- */

typedef enum { CH_CLOSED, CH_CONNECTING, CH_CONFIG, CH_OPEN } chan_state;

typedef struct {
    unsigned psm, scid, dcid;
    chan_state st;
    int cfg_ours_ok;        /* the pad accepted our configuration */
    int cfg_theirs_ok;      /* we accepted the pad's */
    int cfg_tries;
    unsigned char early_cfg_id;
    int early_cfg; /* default configuration received before connection response */
    long t_state, t_cfg;
    unsigned refused;
    long retry_at;
} chan;

/* A paired pad. Classic pads keep a link key; LE pads a long-term key
 * (with its EDIV and Rand under legacy pairing) and possibly an identity
 * resolving key, to recognise them behind private addresses. */
typedef struct {
    unsigned char addr[6], key[16], type;
    uint16_t vid, pid;
    uint8_t le, addr_type;
    uint16_t ediv;
    uint8_t rand[8], irk[16], has_irk;
    int seen;                   /* AnyController: connected since this run began; not stored */
} db_rec;

typedef struct {
    int credits, max;
    long inflight[INFLIGHT_MAX];
    int head, count;
} acl_pool;

#define LE_MAX_CHARS 24

typedef struct {
    uint16_t decl, value, end, uuid;
    uint8_t props;
    uint8_t rid, rtype;             /* from its Report Reference */
    uint16_t ref, cccd;             /* descriptor handles, 0 if none */
} gatt_char;

/* An LE pad's pairing (SMP) and GATT discovery. Crypto values are kept
 * most significant byte first, as the specification writes them. */
typedef struct {
    uint8_t addr_type;

    int smp;                        /* SMP_* */
    int sc;                         /* LE Secure Connections */
    uint8_t preq[7], pres[7];       /* the pairing commands, as sent */
    uint8_t na[16], nb[16], cb[16];
    uint8_t pkb[64];                /* the pad's public key, as sent */
    uint8_t dhkey[32];              /* least significant byte first */
    int have_pkb, have_cb, have_nb, have_dhkey, dhkey_asked;
    uint8_t ltk[16];                /* the key the link is encrypted with */
    uint8_t keys_expected, keys_got;
    uint8_t dist_ltk[16], dist_rand[8], dist_irk[16], id_addr[6], id_type;
    uint16_t dist_ediv;
    int enc_sent, bonded;
    int identity_sent;              /* our identity (IRK and address) handed to the pad */
    int suspend_off;                /* HID Control Point: Exit Suspend written */
    int create_out;                 /* our LE Create Connection awaits its status */
    int refused;                    /* times it was refused as busy (0x0c) */
    long t_lost;                    /* AnyController: when it was looked for among the open links */
    long retry_at;                  /* when to ask again after a cancel, 0 if not */
    long t_smp, t_enc;

    int gatt;                       /* G_* */
    uint16_t mtu;
    uint8_t req[32];
    int req_len, req_tries;
    long t_req;
    uint16_t svc_start, svc_end, cursor;
    gatt_char ch[LE_MAX_CHARS];
    int nch, idx;
    uint16_t map_handle;
    uint8_t map[1024];
    int map_len;

    /* AnyController: a Nintendo Switch 2 controller, see ns2.c. */
    int interval;                   /* asked for, in 1.25 ms */
    long t_interval;
    int ns2, ns2_sync;              /* it is one; it was in pairing mode */
    int ns2_state, ns2_cmd, ns2_tries;
    long ns2_t;
    uint8_t ns2_wait[2];            /* the command whose reply is awaited */
    uint16_t ns2_input, ns2_command, ns2_reply, ns2_own;    /* handles */
    int ns2_try, ns2_way;           /* packet size and start-up in use */
    int ns2_mutes;                  /* times it was found silent */
    int ns2_sent, ns2_answers;      /* commands */
    int ns2_long;                   /* longest answer, bytes */
    int ns2_switch_is;              /* what turns its input on, read back; an error is negative */
    int ns2_buzz, ns2_count;
    int ns2_light;                  /* player shown by its lights, -1: not set yet */
    int ns2_reports, ns2_early;     /* input received; of it, from its first piece alone */
    uint16_t ns2_odd;               /* another handle that sent something */
} le_link;

typedef struct {
    int used;
    unsigned char addr[6];
    int connected;          /* the ACL link is up */
    unsigned handle;
    int pairing;            /* we found it in pairing mode */
    long t_create, t_conn;

    int auth_sent, auth_ok, enc_sent, enc_on;
    int ssp_stage;                  /* pairing steps we answered: 1 key refused, 2 capabilities given, 3 confirmed */
    long t_ssp;                     /* when the last one was answered */
    long t_auth_ok, t_secure;
    long t_key, t_auth, t_enc;      /* AnyController: key agreed, authentication and encryption asked for */

    int ids_known;
    uint16_t vid, pid;
    const pad_profile *prof;

    int sdp_query;                  /* SDP_Q_* being asked, 0: none */
    int sdp_sent, sdp_tries;
    unsigned sdp_tid;
    long t_sdp;
    unsigned char sdp_cont[16];     /* continuation of a long answer */
    int sdp_cont_len;
    unsigned char sdp_buf[1024];    /* attribute lists gathered so far */
    int sdp_len;
    /* Pads that do not answer the one-step query (search and attributes at
     * once) are asked in two: which records match, then each one's attributes. */
    int sdp_two_step;               /* this pad needs it (decided once per link) */
    int sdp_have_records;           /* the record handles are known */
    uint32_t sdp_rec[SDP_RECORDS];
    int sdp_nrec, sdp_irec;         /* handles known, the one being read */

    chan sdp, ctrl, intr;
    int ready, disconnecting;
    unsigned n_rx, n_late;          /* test versions: inputs, and those after a gap of 100 ms or more */
    long gap;                       /* the longest gap, ms, */
    int gap_why, why;               /* and what went on during it, since the last input: WHY_* */
    long t_rx, t_asked;             /* AnyController: last input, last "still there?" */
    long off_at;                    /* AnyController: told to switch off then, 0 if not */
    long off_again;             /* AnyController: when it was last told */
    int  off_told;              /* ... and how often */

    unsigned char rx[1024];
    int rx_len, rx_need;

    pad_state st;
    pad_output out;
    long t_out;

    /* The profile's own memory, and its wake-up sequence. */
    union { unsigned char bytes[PROFILE_CTX_MAX]; uint64_t align; } pctx;
    int init_step, init_rounds, init_done, full;
    long t_init;

    int le;                         /* a Bluetooth LE link */
    le_link le_s;

    char name[32];                  /* the name it gave in the search (EIR), "" if none */
    uint32_t cod;                   /* its class of device, 0 if not known */
    int announced;                  /* its virtual DualSense exists: created at its first input */
    unsigned char seen_id[4];       /* the report ids it has sent, for the log */
    int seen_n[4];
    int pin_zero;                   /* "0000" was its PIN (legacy pairing) */
} link_t;

enum { WHY_SEARCH = 1, WHY_PAUSE = 2, WHY_LISTEN = 4, WHY_LINKING = 8 };

struct host {
    hci_t hci;
    host_events ev;
    char db_path[256];
    char map_dir[256];
    char ban_path[256];             /* ban.txt: addresses the search must never look at */
    unsigned char ban[16][6];
    int n_ban;
    unsigned char collision_addr[6];
    int collision_blocked;          /* retry only on an explicit new search */
    unsigned char mine[HOST_MINE][6];   /* AnyController: pads found by a search, so not the system's */
    int n_mine;
    db_rec db[DB_MAX];
    int ndb;

    link_t links[HOST_MAX_PADS];
    unsigned char sig_id;

    unsigned cc_op;
    unsigned char cc[HCI_PKT_MAX];
    int cc_len;

    unsigned acl_mtu;
    acl_pool br;                    /* the controller's ACL buffers */

    /* Bluetooth LE (le.c) */
    int le_ok;                      /* the controller does LE */
    int le_separate;                /* LE has its own buffers */
    unsigned le_mtu;
    acl_pool lep;
    unsigned char bdaddr[6];        /* our address */
    unsigned char le_pk[64];        /* our P-256 public key, as sent */
    int le_pk_ok;
    uint8_t le_irk[16];             /* this console's identity key, kept in <db>.irk */
    uint8_t le_rest_addr[6];        /* an LE pad left alone for a while after refusals */
    uint8_t pin_addr[6];            /* a pad that refused "0000": its next PIN is our address */
    int pin_addr_set;
    long le_rest_until;
    int le_irk_ok;
    int le_scanning;
    unsigned le_foreign;        /* AnyController: LE links that were there before us, by bit */
    long t_scan;
    link_t *dhkey_owner;            /* the link a DHKey is being made for */

    long pair_until;
    long yield_until;               /* events are left to the system until then */
    long aside_again;               /* not before then for a pairing with the system */
    long inq_ours_until;            /* inquiry results that come later are the system's */
    int inq_fresh;                  /* none of ours was going on when this one was started */
    struct { unsigned handle; long seen; } sys_link[4];     /* links of the system's that sent data */
    long opened_at;
    long acl_since;                 /* since when data is read: a pad of ours is linked */
    long acl_hold_until;
    int inquiring;
    unsigned char defer_rec[14];    /* a pad found whose extended answer came empty (cut short) */
    long defer_at;                  /* since when it waits for a complete one; 0: none */
    unsigned char last_call[14];    /* the answer the last call was made from */
    int repage_left, in_repage;     /* extra calls still allowed; the one being made is one of them */
    long repage_at;                 /* when the next extra call is due; 0: none */
    long search_started;            /* when the current search really began (to time how long finding a pad takes) */
    long inq_started;               /* when the inquiry in progress began, for the watchdog */
    int dead;               /* the transport is gone */
    int scan_orig;              /* page scan enable as found */
    unsigned ps_orig_iv, ps_orig_win;   /* page scan activity as found */
    int ps_type_orig;           /* page scan type as found, -1: left alone */
    enum { DOOR_SYSTEM, DOOR_SHUT, DOOR_OURS } door;    /* who gets the calls */
    int ps_ours;                /* the page scan activity is ours */
    long quiet_until;           /* not listened before then: the system may be setting a link up */
    long listen_at, listen_end, share_at;
    int le_listen;              /* LE pads are listened for now */
    int search_ms;              /* a search that starts at search_at */
    long search_at;
    int aside_due;              /* host_poll() is to stand aside, for aside_ms */
    long aside_ms;
    host_system_news aside_why;
    /* One press: a call for the PS5 that came here. */
    unsigned char call_addr[6];
    int call_held;              /* it is still unanswered */
    int call_handed;            /* it was handed to the PS5, or else turned down */
    long call_until;            /* the PS5 has it by then, or it has not worked; 0: no call */
    long refused_at;            /* when the PS5 last did not take one that was handed over */
    int call_link;              /* its link, among the SYS_HANDLES, or -1 if not known */
    long call_at;
    int call_helped;
    unsigned known_links;       /* the PS5's links, by bit, */
    long known_at;              /* when they were looked up; 0: not yet, or out of date */
    int system_pads;            /* controllers of its own that the PS5 has */
    int system_full;            /* the PS5 has as many controllers as it takes */
    int check_link;             /* the link of the controller that the PS5 got last, or -1 if not known */
    int cut_due;                /* host_poll() is to end it */
    int owed[SYS_HANDLES];      /* "packets sent" reports of the PS5's that were read here */
    long gave_at;
    unsigned n_owed, n_given;   /* for the log */
    int reads_vary;             /* see T_VARY */
    long vary_at;
    long sys_data_at;           /* the last input of a DualSense that was read here */
    unsigned sys_packets;       /* data of the system's read here, for the log */
    long stats_at;
    int reads_now;           /* event reads the transport keeps now */
    long full_reads_until;   /* a command was sent: all reads until its reply can come */
    int turned_down;         /* calls of the pad itself turned down in this search */
    int fresh_left;          /* links that may still be made again in this search */
    int reject_pending;      /* one of them was just turned down: is it really a call? */
    unsigned char reject_addr[6];
    long last_rx, probe_at; /* liveness: anything heard, last probe */
    int probes;

    /* AnyController: living beside the system's own controllers. */
    long away_since;            /* when a paired pad's link last ended; 0: none is away */
    unsigned own_gone[4];       /* handles of our links that ended, + 1 */
    long own_gone_at[4];
    int own_gone_next;
    struct {                    /* LE pads just switched off: not taken back at once */
        unsigned char addr[6];
        long until, since;
        int done;               /* it ended its link itself: it is off */
    } le_off[HOST_MAX_PADS];
    int le_off_next;
    struct { unsigned char addr[6]; uint8_t used, n; } ns2_tries[HOST_MAX_PADS];    /* see ns2.c */
    link_t *asked;              /* the link a "still there?" question is about */
};


/* ---- shared between host.c and le.c ---- */

const char *addr_str(const unsigned char *a);
int  send_cmd(host_t *h, unsigned op, const void *p, int len);
int  hci_sync(host_t *h, unsigned op, const void *p, int plen);
link_t *link_by_addr(host_t *h, const unsigned char *a);
link_t *link_new(host_t *h, const unsigned char *addr);
void link_free(host_t *h, link_t *l);
void link_disconnect(host_t *h, link_t *l, const char *why);
void link_ready(host_t *h, link_t *l);
void link_input(host_t *h, link_t *l, const unsigned char *rep, int len);
int  l2_send(host_t *h, link_t *l, unsigned cid, const unsigned char *d, int len);
void init_tick(host_t *h, link_t *l, long now);

db_rec *db_find(host_t *h, const unsigned char *addr);
db_rec *db_put(host_t *h, const unsigned char *addr);
void db_save(host_t *h);
void db_forget(host_t *h, const unsigned char *addr);

/* le.c */
void le_setup(host_t *h);
void le_on_meta(host_t *h, const unsigned char *ev, int len);
void le_on_frame(host_t *h, link_t *l, unsigned cid, const unsigned char *d, int len);
void le_on_encryption(host_t *h, link_t *l, int status, int on);
void le_step(host_t *h, link_t *l, long now);
void le_poll(host_t *h, long now);
void le_shutdown(host_t *h);
const uint8_t *link_id_addr(const link_t *l);
void le_scan_stop(host_t *h);
void le_on_create_status(host_t *h, int status);
int  le_send_report(host_t *h, link_t *l, const unsigned char *rep, int len);
void le_att_send(host_t *h, link_t *l, const uint8_t *req, int n);
void le_random(uint8_t *out, int n);

/* ns2.c */
int  ns2_advert(const host_t *h, const uint8_t *d, int n, uint16_t *pid, int *sync);
void ns2_begin(host_t *h, link_t *l, uint16_t pid, int sync);
void ns2_response(host_t *h, link_t *l, const uint8_t *d, int n);
void ns2_notification(host_t *h, link_t *l, uint16_t handle, const uint8_t *d, int n);
void ns2_step(host_t *h, link_t *l, long now);
int  ns2_first_piece(host_t *h, link_t *l);
int  ns2_known(const db_rec *d);        /* a paired pad that is a Switch 2 controller */
const char *pad_label(const link_t *l);     /* host.c: for messages */
int  ns2_power_off(host_t *h, link_t *l);

#endif
