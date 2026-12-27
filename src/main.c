/*
 * AnyController — main entry point.
 *
 * Uses the /dev/hid virtual pad API to register external controllers
 * as DualSense devices at the PS5 system level.
 */

#include "bluetooth/log.h"
#include "bluetooth/util.h"
#include "../include/anycontroller.h"
#include "../include/controller.h"
#include "../include/notice.h"
#include "../include/vpad.h"
#include "../include/transport/usb.h"
#include "../include/transport/bluetooth.h"
#include "bluetooth/ps5_power.h"
#include "bluetooth/suspend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <time.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/klog.h>

#define PID_FILE        "/data/anycontroller.pid"
/* What process lists such as Payload Manager's show; at most 19 characters.
 * Up to 0.3.0 the loader's own name for every payload was kept. */
#define PROCESS_NAME    "anycontroller.elf"
#define OLD_NAME        "payload.elf"
#define SCAN_EVERY_N    3   /* frames between USB rescans (~25ms) */

/* Stopping. Payload Manager asks with SIGTERM and kills the process 1.5 seconds
 * later, so everything has to be over by then: whatever goes on when the signal
 * comes gets STOP_NOTICE_MS to end, the controllers are switched off and the
 * chip is put back by STOP_WORK_MS, and at STOP_MAX_MS the process leaves
 * whatever it is doing. All from the signal. */
#define STOP_NOTICE_MS  250
#define STOP_WORK_MS    1000
#define STOP_MAX_MS     1250

/* How long to wait for a replaced instance to exit. Versions up to 0.4.1-beta.8
 * took up to 10 seconds. */
#define TAKEOVER_MS     12000

static Controller controllers[MAX_CONTROLLERS];
static Vpad      *vpads[MAX_CONTROLLERS];

static volatile bool running = true;
static bool awake = true;

static volatile long stop_asked_ms;     /* 0: not yet */

static void signal_handler(int sig)
{
    const struct itimerval end = { { 0, 0 }, { STOP_MAX_MS / 1000, STOP_MAX_MS % 1000 * 1000 } };

    (void)sig;
    if (stop_asked_ms)
        return;                 /* asked twice: the time is not started again */
    stop_asked_ms = now_ms();
    stop_limit = stop_asked_ms + STOP_NOTICE_MS;
    running = false;
    setitimer(ITIMER_REAL, &end, NULL);
}

static uint64_t get_time_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000;
}

static bool is_payload_process(pid_t pid)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    struct kinfo_proc kp;
    size_t len = sizeof(kp);
    memset(&kp, 0, sizeof(kp));
    /* The PS5 kinfo_proc is larger than the SDK's, so sysctl reports ENOMEM
     * but still fills the leading fields; check those instead of the result. */
    sysctl(mib, 4, &kp, &len, NULL, 0);
    return kp.ki_pid == pid &&
           (strcmp(kp.ki_comm, PROCESS_NAME) == 0 || strcmp(kp.ki_comm, OLD_NAME) == 0);
}

/* The pid in PID_FILE, 0 if there is none. Used in signal handlers. */
static int recorded_pid(void)
{
    char text[16] = {0};
    int pid = 0, fd = open(PID_FILE, O_RDONLY);

    if (fd < 0)
        return 0;
    if (read(fd, text, sizeof(text) - 1) > 0)
        for (const char *p = text; *p >= '0' && *p <= '9'; p++)
            pid = pid * 10 + (*p - '0');
    close(fd);
    return pid;
}

/* Says that the payload stopped, once, whichever way it does. Not when a new
 * copy takes over: that one has a message of its own. */
static void say_stopped(void)
{
    static volatile bool said;
    int pid = recorded_pid();

    if (said || (pid && pid != getpid()))
        return;
    said = true;
    notice_last("AnyController stopped");
}

/* Record our own pid, then stop a previously deployed instance so two copies
 * don't fight over the same USB device. In this order, so that it can tell that
 * it is being replaced. */
static void take_over_previous_instance(void)
{
    int old = recorded_pid();
    FILE *f = fopen(PID_FILE, "w");

    if (f) {
        fprintf(f, "%d\n", getpid());
        fclose(f);
    }
    if (old > 0 && old != getpid() && is_payload_process(old)) {
        klog_printf("[AnyController] stopping previous instance pid=%d\n", old);
        kill(old, SIGTERM);
        for (int i = 0; running && i < TAKEOVER_MS / 20 && kill(old, 0) == 0; i++)
            usleep(20000);
    }
}

#define RETRY_BACKOFF_US  2000000ULL
#define RESUME_GRACE_US   3000000ULL
#define KEEPALIVE_US      1000000ULL
#define STATS_WINDOW_US   5000000ULL
#define STALL_US          500000ULL

typedef struct {
    uint64_t last_report_us;
    uint64_t last_keepalive_us;
    uint64_t window_start_us;
    uint64_t grace_deadline_us;   /* nonzero: USB gone, vpad kept until then */
    unsigned reports;
    unsigned total_reports;
    unsigned submits_failed;
    bool     stalled;
    bool     ps_down;
} SlotStats;

static SlotStats stats[MAX_CONTROLLERS];
static uint64_t  next_attach_us;
static bool      vpad_failure_notified;

static uint64_t get_time_us(void);

static void release_usb(int i)
{
    Controller *ctrl = &controllers[i];
    if (ctrl->driver && ctrl->driver->cleanup)
        ctrl->driver->cleanup(ctrl);
    usb_close_device(ctrl->fd);
    const ControllerDriver *drv = ctrl->driver;
    memset(ctrl, 0, sizeof(*ctrl));
    ctrl->driver = drv;   /* remembered so a resume only matches the same type */
    ctrl->fd = -1;
    ctrl->state = CTRL_STATE_DISCONNECTED;
}

static void drop_slot(int i, const char *why)
{
    klog_printf("[AnyController] slot %d: %s\n", i, why);
    if (vpads[i]) {
        vpad_destroy(vpads[i]);
        vpads[i] = NULL;
    }
    release_usb(i);
    controllers[i].driver = NULL;
    memset(&stats[i], 0, sizeof(stats[i]));
}

static void submit_neutral(int i)
{
    NormalizedInput idle;
    memset(&idle, 0, sizeof(idle));
    idle.left_stick_x = idle.left_stick_y = 128;
    idle.right_stick_x = idle.right_stick_y = 128;
    vpad_submit_input(vpads[i], &idle);
}

/* USB vanished: keep the virtual DualSense registered for a moment so a
 * short controller re-enumeration doesn't look like an unplug to the PS5. */
static void begin_grace(int i, uint64_t now)
{
    klog_printf("[AnyController] slot %d: USB lost, holding DualSense for %llu ms\n",
                i, (unsigned long long)(RESUME_GRACE_US / 1000));
    release_usb(i);
    submit_neutral(i);
    stats[i].grace_deadline_us = now + RESUME_GRACE_US;
    stats[i].window_start_us = 0;
}

static void expire_grace(uint64_t now)
{
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        if (stats[i].grace_deadline_us && now >= stats[i].grace_deadline_us) {
            const char *name = controllers[i].driver ? controllers[i].driver->name : "Controller";
            notice("%s disconnected", name);
            drop_slot(i, "did not come back");
        }
    }
}

static int pick_slot(const ControllerDriver *drv)
{
    for (int i = 0; i < MAX_CONTROLLERS; i++)
        if (stats[i].grace_deadline_us && controllers[i].driver == drv)
            return i;
    for (int i = 0; i < MAX_CONTROLLERS; i++)
        if (controllers[i].state != CTRL_STATE_CONNECTED &&
            !stats[i].grace_deadline_us && !vpads[i] && vpad_available())
            return i;
    return -1;
}

static void attach_new_controllers(void)
{
    if (get_time_us() < next_attach_us)
        return;

    for (;;) {
        Controller found;
        memset(&found, 0, sizeof(found));
        found.fd = -1;
        if (usb_open_next_controller(&found) != 0)
            return;

        int i = pick_slot(found.driver);
        if (i < 0) {
            klog_printf("[AnyController] no free slot for %s\n", found.driver->name);
            usb_close_device(found.fd);
            next_attach_us = get_time_us() + RETRY_BACKOFF_US;
            return;
        }

        Controller *ctrl = &controllers[i];
        bool resuming = stats[i].grace_deadline_us != 0;
        *ctrl = found;
        ctrl->slot = i;

        if (ctrl->driver->init(ctrl) != 0) {
            release_usb(i);
            if (!resuming)
                ctrl->driver = NULL;
            return;
        }
        if (ctrl->driver->setup && ctrl->driver->setup(ctrl) != 0) {
            klog_printf("[AnyController] slot %d: setup failed, will retry\n", i);
            release_usb(i);
            if (!resuming)
                ctrl->driver = NULL;
            next_attach_us = get_time_us() + RETRY_BACKOFF_US;
            return;
        }

        if (resuming) {
            stats[i].grace_deadline_us = 0;
            ctrl->state = CTRL_STATE_CONNECTED;
            klog_printf("[AnyController] slot %d: %s resumed on vpad handle=%d\n",
                        i, ctrl->driver->name, vpads[i]->handle);
            continue;
        }

        vpads[i] = vpad_create(VPAD_DEFAULT_USER);
        if (!vpads[i]) {
            klog_printf("[AnyController] vpad_create failed errno=%d\n", errno);
            drop_slot(i, "no virtual pad");
            next_attach_us = get_time_us() + RETRY_BACKOFF_US;
            if (!vpad_failure_notified) {
                vpad_failure_notified = true;
                notice("AnyController: could not create virtual DualSense");
            }
            return;
        }

        ctrl->state = CTRL_STATE_CONNECTED;
        klog_printf("[AnyController] slot %d: %s -> vpad handle=%d\n",
                    i, ctrl->driver->name, vpads[i]->handle);
        notice("%s connected as DualSense", ctrl->driver->name);
    }
}

/* Periodic neutral output report, like SDL/hid-nintendo keep sending. */
static void send_keepalive(Controller *ctrl)
{
    uint8_t out[64];
    if (!ctrl->driver->build_output)
        return;
    int len = ctrl->driver->build_output(ctrl, 0, 0, 0, 0, 0, out, sizeof(out));
    if (len > 0)
        usb_write_report(ctrl->fd, out, len);
}

static void poll_slot(int i, uint64_t now)
{
    Controller *ctrl = &controllers[i];
    SlotStats *st = &stats[i];
    uint8_t buf[64];
    NormalizedInput input;
    bool have_input = false;

    if (st->window_start_us == 0) {
        st->window_start_us = now;
        st->last_report_us = now;
        st->last_keepalive_us = now;
    }

    /* Drain everything queued; the controller can report faster than we poll. */
    for (;;) {
        int n = usb_read_report(ctrl->fd, buf, sizeof(buf));
        if (n < 0) {
            klog_printf("[AnyController] slot %d: read failed errno=%d, %llu ms since last report\n",
                        i, errno, (unsigned long long)((now - st->last_report_us) / 1000));
            begin_grace(i, now);
            return;
        }
        if (n == 0)
            break;
        st->reports++;
        st->last_report_us = now;
        if (st->total_reports++ < 2) {
            char hex[3 * 24 + 1] = {0};
            for (int k = 0; k < n && k < 24; k++)
                snprintf(hex + 3 * k, 4, "%02x ", buf[k]);
            klog_printf("[AnyController] slot %d: raw report (%d bytes): %s\n", i, n, hex);
        }
        if (st->stalled) {
            st->stalled = false;
            klog_printf("[AnyController] slot %d: reports resumed\n", i);
        }
        if (ctrl->driver->parse_input(ctrl, buf, n, &input) == 0)
            have_input = true;
    }

    if (!st->stalled && now - st->last_report_us > STALL_US) {
        st->stalled = true;
        klog_printf("[AnyController] slot %d: no reports for %llu ms\n",
                    i, (unsigned long long)((now - st->last_report_us) / 1000));
    }

    if (have_input) {
        if (input.ps_button != st->ps_down) {
            st->ps_down = input.ps_button;
            klog_printf("[AnyController] slot %d: Home/PS %s\n", i,
                        input.ps_button ? "pressed" : "released");
        }
        input.timestamp_us = now;
        if (vpad_submit_input(vpads[i], &input) != 0 && st->submits_failed++ == 0)
            klog_printf("[AnyController] slot %d: input submit failed errno=%d\n", i, errno);
    }

    if (now - st->last_keepalive_us >= KEEPALIVE_US) {
        st->last_keepalive_us = now;
        send_keepalive(ctrl);
    }

    if (now - st->window_start_us >= STATS_WINDOW_US) {
        klog_printf("[AnyController] slot %d: %u reports/5s, %u submit failures\n",
                    i, st->reports, st->submits_failed);
        st->window_start_us = now;
        st->reports = 0;
        st->submits_failed = 0;
    }
}

/* One round of USB work, at most every POLL_INTERVAL_US. Also called by the
 * Bluetooth host while it waits for the chip. */
static void service_usb(void)
{
    static uint64_t next_us;
    static unsigned frame;

    notice_tick();

    uint64_t now = get_time_us();
    if (!running || !awake || now < next_us)
        return;
    /* A little early, so a sleep of one interval never lands just before it. */
    next_us = now + POLL_INTERVAL_US - 500;

    if (frame++ % SCAN_EVERY_N == 0)
        attach_new_controllers();

    for (int i = 0; i < MAX_CONTROLLERS; i++)
        if (controllers[i].state == CTRL_STATE_CONNECTED)
            poll_slot(i, now);
    expire_grace(now);
}

/* The time to stop is over, whatever still goes on. The virtual pads outlive
 * the process, so they go first; the kernel frees the rest. */
static void stop_timeout(int sig)
{
    (void)sig;
    vpad_shutdown();
    say_stopped();
    _exit(0);
}

/* Controllers are only served while the console is awake. On the way to rest
 * mode everything is let go of, and picked up again once it has been awake for
 * a moment. A console whose state cannot be read counts as awake. */
static bool console_awake(void)
{
    static suspend_t power = { SUS_ACTIVE, 0 };
    static uint64_t next_us;

    uint64_t now = get_time_us();
    if (now >= next_us) {
        next_us = now + (uint64_t)suspend_poll_ms(&power) * 1000;
        switch (suspend_step(&power, power_state(), (long)(now / 1000))) {
        case SUS_DO_SUSPEND:
            klog_printf("[AnyController] rest mode: letting go of every controller\n");
            awake = false;      /* before bt_sleep, which calls service_usb while it waits */
            for (int i = 0; i < MAX_CONTROLLERS; i++)
                if (controllers[i].state == CTRL_STATE_CONNECTED || vpads[i])
                    drop_slot(i, "rest mode");
            bt_sleep();
            break;
        case SUS_DO_RESUME:
            klog_printf("[AnyController] awake again\n");
            bt_wake();
            break;
        default:
            break;
        }
    }
    awake = power.state == SUS_ACTIVE;
    return awake;
}

/* Says on the screen that the payload crashed, and in test versions where. */
static void on_crash(int sig)
{
    signal(sig, SIG_DFL);
    vpad_shutdown();
    if (ANYCONTROLLER_DEBUG)
        notice_last("AnyController crashed (signal %d) after: %s", sig, log_last_shown());
    else
        notice_last("AnyController crashed (signal %d). Send it again", sig);
    raise(sig);
}

int main(void)
{
    /* On the PS5 the main thread's name is the process's. */
    if (syscall(SYS_thr_set_name, -1, PROCESS_NAME) != 0)
        klog_printf("[AnyController] could not set the process name, errno=%d\n", errno);

    signal(SIGALRM, stop_timeout);
    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGQUIT, signal_handler);
    /* These would end the process without a word when the connection that the
     * payload was sent through goes away. */
    signal(SIGHUP,  SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    const int crashes[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGSYS };
    for (size_t i = 0; i < sizeof(crashes) / sizeof(crashes[0]); i++)
        signal(crashes[i], on_crash);

    klog_printf("[AnyController] === Starting v%d.%d.%d%s (pid %d) ===\n",
                ANYCONTROLLER_VERSION_MAJOR, ANYCONTROLLER_VERSION_MINOR,
                ANYCONTROLLER_VERSION_PATCH, ANYCONTROLLER_VERSION_SUFFIX, getpid());

    take_over_previous_instance();
    controller_drivers_init();

    if (vpad_init() != 0) {
        klog_printf("[AnyController] /dev/hid open failed errno=%d\n", errno);
        notice_last("AnyController cannot start: /dev/hid failed");
        unlink(PID_FILE);
        return 1;
    }

    usb_init();
    memset(controllers, 0, sizeof(controllers));
    for (int i = 0; i < MAX_CONTROLLERS; i++)
        controllers[i].fd = -1;

    if (running)
        notice("AnyController v%d.%d.%d%s running - plug in a controller or put it in pairing mode",
               ANYCONTROLLER_VERSION_MAJOR, ANYCONTROLLER_VERSION_MINOR,
               ANYCONTROLLER_VERSION_PATCH, ANYCONTROLLER_VERSION_SUFFIX);

    const BtHooks bt_hooks = { notice, notice_debug, service_usb };
    bt_init(&bt_hooks);

    while (running) {
        uint64_t frame_start = get_time_us();

        notice_tick();
        if (!console_awake()) {
            usleep(100000);
            continue;
        }
        service_usb();
        if (bt_poll(4))
            continue;
        uint64_t elapsed = get_time_us() - frame_start;
        if (elapsed < POLL_INTERVAL_US)
            usleep(POLL_INTERVAL_US - elapsed);
    }

    klog_printf("[AnyController] shutting down\n");
    stop_limit = stop_asked_ms + STOP_WORK_MS;
    if (notice_quiet())
        say_stopped();          /* else at the end: too close to the last message, it could be dropped */
    for (int i = 0; i < MAX_CONTROLLERS; i++)
        if (controllers[i].state == CTRL_STATE_CONNECTED || vpads[i])
            drop_slot(i, "shutdown");
    bt_shutdown();
    vpad_shutdown();
    usb_shutdown();
    while (!notice_quiet() && now_ms() < stop_asked_ms + STOP_WORK_MS)
        usleep(10000);
    say_stopped();
    if (recorded_pid() == getpid())
        unlink(PID_FILE);
    return 0;
}
