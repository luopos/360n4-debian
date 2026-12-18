// deskpowerd.c - 360 N4 Linux desktop power-key + idle-screen daemon.
//
// Runs while the LXQt desktop is up (started by desktop_start.sh). It does
// two jobs for the on-demand desktop:
//
//  1. Power-key watcher. Reads KEY_POWER from the MTK keypad device
//     (/dev/input/event2) directly and counts presses: three presses inside a
//     sliding window (default 900 ms per gap) tell desktop_stop.sh to leave
//     the desktop and return to the framebuffer status screen.
//     Why a daemon and not an Openbox keybind: Openbox's Execute action
//     throttles repeated launches of the same command (~0.5 s), so a fast
//     triple press lost the third invocation (3 KeyPress events on the X input
//     stream, only 2 script starts). Reading evdev directly has no such
//     throttle and no shell-per-press latency.
//
//  2. Idle screen-off + wake. After IDLE seconds (default 30) without an
//     accepted key press or touch contact it blanks the panel through the
//     same sysfs files fbscreen uses:
//         /sys/class/leds/lcd-backlight/brightness = 0
//         /sys/class/graphics/fb0/blank            = 1
//     The brightness to restore is read from sysfs right before blanking
//     (--bright N pins another value); it is never hardcoded to 180. The next
//     key press (power or any other keypad key) or touch contact on
//     /dev/input/event22 unblanks fb0 and writes the saved brightness back.
//     While blanked the touch device is grabbed with EVIOCGRAB so the wake tap
//     is consumed here instead of clicking the first LXQt widget under the
//     finger; the grab is kept through a touch wake until the finger lifts and
//     is dropped at once when woken by a key.
//
// The two jobs share the same press stream without interfering:
//   * every accepted key press / touch contact (down, drag, up) refreshes the
//     idle timestamp; releases never wake the panel;
//   * a KEY_POWER press wakes the panel AND still counts as press 1 of the
//     triple (press 2 and 3 then exit the desktop as before);
//   * only KEY_POWER presses touch the triple-click counter; any other key
//     only wakes/resets the idle timer;
//   * bounces/duplicates filtered by the 40 ms debounce and the 100 ms refire
//     window are ignored exactly as before.
//
// On SIGTERM/SIGINT/SIGHUP, when the desktop lock disappears (desktop_stop
// ran, supervisor cleanup, lxqt-session exited) or right after a triple press
// triggered desktop_stop.sh, the daemon drops the touch grab and restores the
// panel (fb unblank + saved brightness) before exiting, so the status screen
// comes back lit.
//
// usage: deskpowerd [--gap MS] [--idle SEC] [--bright N] [--keydev DEV]
//                   [--touchdev DEV] [--fbblank FILE] [--backlight FILE]
//                   [--lock FILE] [--stop FILE] [--log FILE]
//   --idle 0 disables timed blanking;  --touchdev none disables touch input;
//   --bright 0 (default) restores the brightness read from sysfs.
// Exits on its own when the desktop lock disappears.
//
// Build (aarch64 Debian root, static musl):
//   zig cc -target aarch64-linux-musl -static -Os -s -o deskpowerd deskpowerd.c
//
// Test hook: with -DDESKPOWERD_TEST only the thin OS glue declared below
// (mono_ms, fd_*, wait_fds, touch_grab, path_exists, sysfs_*, spawn_stop,
// os_install_signals, log_line) is omitted from this file, so a host harness
// can drive the real event loop with synthetic evdev frames and a fake clock.

#include <errno.h>
#include <linux/input.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DESKPOWERD_TEST
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#define DEF_GAP_MS   900
#define DEF_IDLE_SEC 30
#define DEF_BRIGHT   180    /* only if the sysfs brightness is unreadable */
#define DEF_DEBOUNCE 40     /* duplicate events for one physical press */
#define REFIRE_MS    100    /* earliest next accepted press after a trigger */

#define DEF_KEYDEV   "/dev/input/event2"
#define DEF_TOUCHDEV "/dev/input/event22"
#define DEF_FBBLANK  "/sys/class/graphics/fb0/blank"
#define DEF_BL_PATH  "/sys/class/leds/lcd-backlight/brightness"
#define DEF_LOCK     "/tmp/desktop.lock"
#define DEF_STOP     "/root/desktop/desktop_stop.sh"
#define DEF_LOG      "/root/logs/desktop.log"

/* ------------------------------------------------------------------- OS glue
 * The POSIX/Linux implementation lives at the bottom of this file inside
 * #ifndef DESKPOWERD_TEST. A host-side simulation harness compiles with
 * -DDESKPOWERD_TEST and supplies its own definitions of these functions. */
struct dp_pollfd { int fd; short revents; };
#define DP_POLLIN  0x001
#define DP_POLLERR 0x002

static long long mono_ms(void);
static int  fd_open_ro(const char *path);
static int  fd_read_event(int fd, struct input_event *ev); /* 1 event, 0 would block, -1 lost */
static void fd_close(int fd);
static int  wait_fds(struct dp_pollfd *fds, int n, int timeout_ms);
static int  touch_grab(int fd, int on);
static int  path_exists(const char *path);
static int  sysfs_write(const char *path, const char *val);
static int  sysfs_read_int(const char *path, int *out);
static void spawn_stop(const char *script);
static int  os_install_signals(void);
static void log_line(const char *path, const char *line);

/* ------------------------------------------------------------------- state */
static volatile sig_atomic_t g_stop = 0;

static const char *g_blank_path = DEF_FBBLANK;
static const char *g_bl_path = DEF_BL_PATH;
static const char *g_lock_path = DEF_LOCK;
static const char *g_stop_script = DEF_STOP;
static char g_log_path[512] = DEF_LOG;

static int g_gap_ms = DEF_GAP_MS;
static int g_idle_sec = DEF_IDLE_SEC;
static int g_bright_override = 0;  /* 0 = restore brightness read from sysfs */
static int g_max_bright = 0;       /* 0 = unknown */
static int g_saved_bright = 0;     /* brightness to restore on wake; 0 = unknown */

static int g_blanked = 0;
static int g_grab_held = 0;
static int g_grab_warned = 0;
static int g_tfd = -1;             /* touch event fd, -1 when unavailable */
static long long g_last_activity = 0;

/* triple-click counter (unchanged semantics from the power-only daemon) */
static int g_power_count = 0;
static long long g_power_last_press = 0;
static long long g_power_last_raw = 0;
static long long g_power_last_fire = 0;

/* touch contact tracking (mtk-tpd: protocol B tracking ids and/or BTN_TOUCH) */
#define TOUCH_SLOTS 10
struct touch_state {
    int btn;                  /* BTN_TOUCH state */
    int slot;                 /* current ABS_MT_SLOT */
    int active[TOUCH_SLOTS];  /* per-slot contact flag (tracking id >= 0) */
    int down;                 /* contact present, committed on SYN_REPORT */
};
static struct touch_state g_touch;

/* ------------------------------------------------------------------ helpers */
static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log_line(g_log_path, line);
}

static void usage(FILE *out)
{
    fprintf(out,
        "usage: deskpowerd [--gap MS] [--idle SEC] [--bright N] [--keydev DEV]\n"
        "                  [--touchdev DEV] [--fbblank FILE] [--backlight FILE]\n"
        "                  [--lock FILE] [--stop FILE] [--log FILE]\n");
}

static int clamp_bright(int v)
{
    if (v > 0 && g_max_bright > 0 && v > g_max_bright) v = g_max_bright;
    return v;
}

/* "/sys/.../lcd-backlight/brightness" -> "/sys/.../lcd-backlight/max_brightness" */
static int derive_max_path(const char *bl_path, char *buf, size_t n)
{
    static const char suffix[] = "/max_brightness";
    const char *slash = strrchr(bl_path, '/');
    if (!slash) return -1;
    size_t dlen = (size_t)(slash - bl_path);
    if (dlen + sizeof suffix > n) return -1;
    memcpy(buf, bl_path, dlen);
    memcpy(buf + dlen, suffix, sizeof suffix);
    return 0;
}

/* -------------------------------------------------------------- panel control */
static void grab_release(const char *why)
{
    if (g_tfd < 0 || !g_grab_held) return;
    touch_grab(g_tfd, 0);
    g_grab_held = 0;
    logmsg("deskpower: touch grab released (%s)", why);
}

static void panel_blank(void)
{
    if (g_blanked) return;

    /* Capture what the panel is showing at right now. sysfs reads 0 once we
     * blank, so this is the only moment the "original" brightness exists. */
    if (g_bright_override > 0) {
        g_saved_bright = clamp_bright(g_bright_override);
    } else {
        int cur = 0;
        if (sysfs_read_int(g_bl_path, &cur) == 0 && cur > 0)
            g_saved_bright = clamp_bright(cur);
    }
    if (g_saved_bright <= 0) {
        g_saved_bright = DEF_BRIGHT;
        logmsg("deskpower: brightness unreadable -> fallback %d", g_saved_bright);
    }

    int rc_bl = sysfs_write(g_bl_path, "0");
    int rc_fb = sysfs_write(g_blank_path, "1");
    g_blanked = 1;
    logmsg("deskpower: idle %ds -> blank saved_bright=%d bl_rc=%d blank_rc=%d",
           g_idle_sec, g_saved_bright, rc_bl, rc_fb);

    /* Own the touch panel while blanked: the kernel then delivers touch
     * events only to this fd, so the tap that wakes the screen cannot also
     * press a widget in Xorg/LXQt underneath. */
    if (g_tfd >= 0 && !g_grab_held) {
        if (touch_grab(g_tfd, 1) == 0) {
            g_grab_held = 1;
            logmsg("deskpower: touch grab on (blanked)");
        } else if (!g_grab_warned) {
            int e = errno;
            g_grab_warned = 1;
            logmsg("deskpower: touch grab failed: %s (wake taps may click through)", strerror(e));
        }
    }
}

static void panel_unblank(const char *why)
{
    if (!g_blanked) return;
    int b = clamp_bright(g_saved_bright > 0 ? g_saved_bright : DEF_BRIGHT);
    int rc_fb = sysfs_write(g_blank_path, "0");
    char buf[16];
    snprintf(buf, sizeof buf, "%d", b);
    int rc_bl = sysfs_write(g_bl_path, buf);
    g_blanked = 0;
    logmsg("deskpower: wake (%s) -> unblank bright=%d blank_rc=%d bl_rc=%d",
           why, b, rc_fb, rc_bl);
}

static void mark_activity(void)
{
    g_last_activity = mono_ms();
}

/* Key wake path. Only the idle timer and panel state are touched here; the
 * triple-click counter is owned exclusively by key_event(). */
static void wake_for_key(const char *why)
{
    mark_activity();
    if (!g_blanked) return;
    panel_unblank(why);
    /* Woken by a key: no gesture is in flight, let Xorg have the touch
     * device back immediately. */
    if (!g_touch.down) grab_release("key-wake");
}

/* -------------------------------------------------------------------- touch */
static int touch_contacts_down(const struct touch_state *t)
{
    if (t->btn) return 1;
    for (int i = 0; i < TOUCH_SLOTS; i++)
        if (t->active[i]) return 1;
    return 0;
}

/* Commit one SYN_REPORT frame of touch state. */
static void on_touch_frame(void)
{
    int down = touch_contacts_down(&g_touch);
    if (down && !g_touch.down) {
        /* finger down: activity + wake. A grab taken at blank time is kept
         * until the finger lifts, so the whole tap stays out of Xorg. */
        g_touch.down = 1;
        mark_activity();
        if (g_blanked) panel_unblank("touch");
    } else if (!down && g_touch.down) {
        g_touch.down = 0;
        mark_activity();
        if (!g_blanked) grab_release("touch-up");
    } else if (down) {
        /* move / extra finger while touching: activity, never re-wakes */
        mark_activity();
        if (g_blanked) panel_unblank("touch");
    }
}

static void touch_event(const struct input_event *ev)
{
    if (ev->type == EV_ABS) {
        switch (ev->code) {
        case ABS_MT_SLOT:
            if (ev->value >= 0 && ev->value < TOUCH_SLOTS) g_touch.slot = ev->value;
            break;
        case ABS_MT_TRACKING_ID:
            g_touch.active[g_touch.slot] = ev->value >= 0 ? 1 : 0;
            break;
        default:
            break;
        }
    } else if (ev->type == EV_KEY && ev->code == BTN_TOUCH) {
        if (ev->value == 1) g_touch.btn = 1;
        else if (ev->value == 0) g_touch.btn = 0;
    } else if (ev->type == EV_SYN) {
        if (ev->code == SYN_REPORT) {
            on_touch_frame();
        } else if (ev->code == SYN_DROPPED) {
            /* kernel lost part of the stream: forget contacts and treat it
             * as a lift so a stale "down" can never pin the panel awake */
            memset(&g_touch, 0, sizeof g_touch);
            on_touch_frame();
        }
    }
}

/* ---------------------------------------------------------------- key input */
/* Returns 1 when this event completed a triple press and desktop_stop.sh has
 * been spawned. */
static int key_event(const struct input_event *ev)
{
    if (ev->type != EV_KEY) return 0;

    if (ev->code == KEY_POWER) {
        if (ev->value != 1) return 0;                 /* presses only */
        long long t = mono_ms();
        if (t - g_power_last_raw < DEF_DEBOUNCE) return 0;      /* bounce / duplicate */
        g_power_last_raw = t;
        if (t - g_power_last_fire < REFIRE_MS) return 0;        /* tail of last triple */
        if (g_power_count > 0 && t - g_power_last_press > g_gap_ms) g_power_count = 0;
        g_power_last_press = t;
        g_power_count++;
        if (g_power_count >= 3) {
            g_power_count = 0;
            g_power_last_fire = t;
            logmsg("deskpower: triple power -> exit desktop");
            spawn_stop(g_stop_script);
            return 1;
        }
        logmsg("deskpower: press %d", g_power_count);
        /* The press that wakes the panel still counts above; waking only
         * changes panel/idle state and never touches the counter. */
        wake_for_key("power");
        return 0;
    }

    /* any other keypad key: activity + wake, never the power counter */
    if (ev->value == 1 || ev->value == 2) wake_for_key("key");
    return 0;
}

/* --------------------------------------------------------------------- main */
int main(int argc, char **argv)
{
    const char *keydev = DEF_KEYDEV;
    const char *touchdev = DEF_TOUCHDEV;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--gap") && i + 1 < argc) g_gap_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--idle") && i + 1 < argc) g_idle_sec = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bright") && i + 1 < argc) g_bright_override = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--keydev") && i + 1 < argc) keydev = argv[++i];
        else if (!strcmp(argv[i], "--touchdev") && i + 1 < argc) touchdev = argv[++i];
        else if (!strcmp(argv[i], "--fbblank") && i + 1 < argc) g_blank_path = argv[++i];
        else if (!strcmp(argv[i], "--backlight") && i + 1 < argc) g_bl_path = argv[++i];
        else if (!strcmp(argv[i], "--lock") && i + 1 < argc) g_lock_path = argv[++i];
        else if (!strcmp(argv[i], "--stop") && i + 1 < argc) g_stop_script = argv[++i];
        else if (!strcmp(argv[i], "--log") && i + 1 < argc)
            snprintf(g_log_path, sizeof g_log_path, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(stdout); return 0; }
        else { usage(stderr); return 2; }
    }
    if (g_gap_ms < 200) g_gap_ms = 200;
    if (g_idle_sec < 0) g_idle_sec = 0;
    if (g_idle_sec > 86400) g_idle_sec = 86400;
    if (g_bright_override < 0) g_bright_override = 0;

    /* Remember the panel's current brightness. max_brightness lets us clamp
     * saved/override values the way the LED class driver expects. */
    {
        char maxpath[600];
        if (derive_max_path(g_bl_path, maxpath, sizeof maxpath) == 0) {
            int m = 0;
            if (sysfs_read_int(maxpath, &m) == 0 && m > 0) g_max_bright = m;
        }
        int cur = 0;
        if (sysfs_read_int(g_bl_path, &cur) == 0 && cur > 0)
            g_saved_bright = clamp_bright(cur);
        if (g_bright_override > 0) g_saved_bright = clamp_bright(g_bright_override);
    }

    os_install_signals();

    int kfd = fd_open_ro(keydev);
    if (kfd < 0) {
        int e = errno;
        perror("deskpowerd: open keydev");
        logmsg("deskpowerd: open keydev %s failed: %s", keydev, strerror(e));
        return 1;
    }
    g_tfd = -1;
    if (touchdev && touchdev[0] && strcmp(touchdev, "none") != 0) {
        g_tfd = fd_open_ro(touchdev);
        if (g_tfd < 0) {
            int e = errno;
            logmsg("deskpowerd: open touchdev %s failed: %s (touch wake disabled)",
                   touchdev, strerror(e));
        }
    }

    fprintf(stderr, "deskpowerd: start gap=%dms idle=%ds dev=%s touch=%s\n",
            g_gap_ms, g_idle_sec, keydev, g_tfd >= 0 ? touchdev : "off");
    logmsg("deskpowerd: start gap=%dms idle=%ds bright=%s%d saved=%d max=%d keydev=%s touchdev=%s",
           g_gap_ms, g_idle_sec, g_bright_override > 0 ? "fixed " : "auto ",
           g_bright_override, g_saved_bright, g_max_bright, keydev,
           g_tfd >= 0 ? touchdev : "off");

    g_last_activity = mono_ms();
    int exit_triple = 0, exit_pollerr = 0;

    while (!g_stop) {
        if (!path_exists(g_lock_path)) break;

        struct dp_pollfd pfds[2];
        int nf = 0, key_idx = -1, touch_idx = -1;
        if (kfd >= 0) { key_idx = nf; pfds[nf].fd = kfd; pfds[nf].revents = 0; nf++; }
        if (g_tfd >= 0) { touch_idx = nf; pfds[nf].fd = g_tfd; pfds[nf].revents = 0; nf++; }

        /* 200 ms slice: input wakes poll immediately; the timeout drives the
         * 30 s idle deadline and the desktop-lock check. */
        int pr = wait_fds(pfds, nf, 200);
        if (pr < 0 && errno != EINTR) {
            logmsg("deskpowerd: poll failed: %s", strerror(errno));
            exit_pollerr = 1;
            break;
        }
        if (pr > 0) {
            if (key_idx >= 0 && (pfds[key_idx].revents & DP_POLLIN)) {
                struct input_event ev;
                int r = 0;
                while (!g_stop && (r = fd_read_event(kfd, &ev)) == 1) {
                    if (key_event(&ev)) { exit_triple = 1; break; }
                }
                if (exit_triple) break;
                if (r < 0) {
                    int e = errno;
                    logmsg("deskpowerd: keydev %s lost: %s", keydev, strerror(e));
                    fd_close(kfd);
                    kfd = -1;
                }
            }
            if (g_tfd >= 0 && touch_idx >= 0 && (pfds[touch_idx].revents & DP_POLLIN)) {
                struct input_event ev;
                int r = 0;
                while ((r = fd_read_event(g_tfd, &ev)) == 1) touch_event(&ev);
                if (r < 0) {
                    int e = errno;
                    logmsg("deskpowerd: touchdev %s lost: %s", touchdev, strerror(e));
                    g_grab_held = 0;    /* the grab goes away with the closed fd */
                    fd_close(g_tfd);
                    g_tfd = -1;
                }
            }
            if (kfd >= 0 && key_idx >= 0 && (pfds[key_idx].revents & DP_POLLERR)) {
                logmsg("deskpowerd: keydev %s poll error", keydev);
                fd_close(kfd);
                kfd = -1;
            }
            if (g_tfd >= 0 && touch_idx >= 0 && (pfds[touch_idx].revents & DP_POLLERR)) {
                logmsg("deskpowerd: touchdev %s poll error", touchdev);
                g_grab_held = 0;
                fd_close(g_tfd);
                g_tfd = -1;
            }
        }
        if (g_stop) break;

        long long now = mono_ms();
        /* Do not blank while a finger is still on the glass: Xorg would be
         * left with half a gesture and its release would then be swallowed. */
        if (g_idle_sec > 0 && !g_blanked && !g_touch.down &&
            now - g_last_activity >= (long long)g_idle_sec * 1000) {
            panel_blank();
        }
    }

    const char *why = exit_triple ? "triple" :
                      g_stop ? "signal" :
                      exit_pollerr ? "poll-error" : "lock-gone";
    grab_release("exit");
    if (g_blanked) panel_unblank("exit");
    if (kfd >= 0) fd_close(kfd);
    if (g_tfd >= 0) fd_close(g_tfd);
    logmsg("deskpowerd: exit (%s)", why);
    return 0;
}

#ifndef DESKPOWERD_TEST
/* ---------------------------------------------------------------------------
 * OS glue: real POSIX/Linux implementation.
 * (A simulation harness built with -DDESKPOWERD_TEST replaces this block.)
 * --------------------------------------------------------------------------- */
static void on_sig(int s) { (void)s; g_stop = 1; }

static int os_install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;             /* no SA_RESTART: poll returns EINTR at once */
    if (sigaction(SIGTERM, &sa, NULL) < 0) return -1;
    if (sigaction(SIGINT, &sa, NULL) < 0) return -1;
    if (sigaction(SIGHUP, &sa, NULL) < 0) return -1;
    return 0;
}

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int fd_open_ro(const char *path)
{
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static int fd_read_event(int fd, struct input_event *ev)
{
    ssize_t n = read(fd, ev, sizeof *ev);
    if (n == (ssize_t)sizeof *ev) return 1;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (n == 0) errno = ENODEV;
    return -1;
}

static void fd_close(int fd) { close(fd); }

static int wait_fds(struct dp_pollfd *fds, int n, int timeout_ms)
{
    struct pollfd p[2];
    if (n > 2) n = 2;
    for (int i = 0; i < n; i++) {
        p[i].fd = fds[i].fd;
        p[i].events = POLLIN;
        p[i].revents = 0;
        fds[i].revents = 0;
    }
    int r = poll(p, (nfds_t)n, timeout_ms);
    if (r <= 0) return r;
    int out = 0;
    for (int i = 0; i < n; i++) {
        short re = 0;
        if (p[i].revents & POLLIN) re |= DP_POLLIN;
        if (p[i].revents & (POLLERR | POLLHUP | POLLNVAL)) re |= DP_POLLERR;
        fds[i].revents = re;
        if (re) out++;
    }
    return out;
}

/* Exclusive grab of the touch device while the panel is blanked. Xorg's evdev
 * driver does not set GrabDevice for N4Touch (xorg.conf), so the kernel hands
 * touch events only to this fd until the grab is released. */
static int touch_grab(int fd, int on)
{
    return ioctl(fd, EVIOCGRAB, (void *)(long)(on ? 1 : 0));
}

static int path_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int sysfs_write(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    size_t len = strlen(val);
    ssize_t n = write(fd, val, len);
    int e = errno;
    close(fd);
    if (n != (ssize_t)len) return -(e ? e : EIO);
    return 0;
}

static int sysfs_read_int(const char *path, int *out)
{
    char b[64];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    char *end = NULL;
    errno = 0;
    long v = strtol(b, &end, 10);
    if (errno || end == b) return -1;
    while (*end == '\n' || *end == '\r' || *end == ' ' || *end == '\t') end++;
    if (*end || v < 0 || v > 100000000L) return -1;
    *out = (int)v;
    return 0;
}

/* Run the stop script detached (double fork + setsid) so it survives this
 * daemon's exit; reap only the short-lived intermediate child. */
static void spawn_stop(const char *script)
{
    pid_t p = fork();
    if (p == 0) {
        setsid();
        pid_t p2 = fork();
        if (p2 == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
                if (dn > 2) close(dn);
            }
            execl(script, script, (char *)0);
            _exit(127);
        }
        _exit(p2 < 0 ? 1 : 0);
    }
    if (p > 0) waitpid(p, NULL, 0);
}

static void log_line(const char *path, const char *line)
{
    if (!path || !*path) return;
    FILE *f = fopen(path, "a");
    if (!f) return;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(f, "%s %s\n", ts, line);
    fclose(f);
}
#endif /* !DESKPOWERD_TEST */
