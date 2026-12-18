// fbscreen.c - framebuffer status screen for 360 N4 (MT6797M) Linux.
//
// This kernel has NO VT/fbcon (no /dev/tty0, no fbcon symbols), so there is no
// kernel text console on the panel.  This program draws a status page directly
// into /dev/fb0 and handles screen-off/wake via the backlight LED class and the
// fb blank sysfs attribute.
//
//   - content : wlan0 IPv4, SSH port, uptime/loadavg/CPU%, memory, disk,
//               SoC/battery temperature, battery charge %, battery voltage/status,
//               time
//   - wake    : power key (mtk-kpd -> /dev/input/event2, EV_KEY press)
//   - power   : single press (after the 900 ms triple-click window) blanks or
//               wakes the screen; three presses inside 900 ms launch the
//               on-demand Chinese landscape LXQt desktop (/root/desktop/
//               desktop_start.sh), which holds /tmp/desktop.lock while alive.
//               While the desktop lock is alive this daemon pauses drawing and
//               drains its input devices; when the lock disappears it repaints
//               the status page and resumes the single-press blank/wake logic.
//   - blank   : after IDLE seconds (default 30) without key/touch activity:
//               backlight brightness = 0 + fb blank = 1
//
// Usage: fbscreen [--idle N] [--bright N] [--draw] [--blank] [--unblank]
//   (no args)   run daemon: draw, wake on power key, auto-blank after idle
//   --draw      draw one frame and exit (does not change backlight/blank)
//   --blank     blank now (backlight 0, fb blank 1) and exit
//   --unblank   unblank now (fb blank 0, backlight bright) and exit
//
// Build: zig cc -target aarch64-linux-musl -static -Os -s -o fbscreen fbscreen.c
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "font16x32.h"

#define FBDEV       "/dev/fb0"
#define BL_PATH     "/sys/class/leds/lcd-backlight/brightness"
#define BL_MAX_PATH "/sys/class/leds/lcd-backlight/max_brightness"
#define FB_BLANK    "/sys/class/graphics/fb0/blank"
#define KPD_EVENT   "/dev/input/event2"   /* mtk-kpd: power/volume keys */
#define TOUCH_EVENT "/dev/input/event22"  /* mtk-tpd: touch panel */
#define WIFI_LOCK   "/tmp/wifigui.lock"   /* wifigui owns the panel while present */
#define DESKTOP_LOCK "/tmp/desktop.lock"  /* LXQt desktop owns the panel while present */

#define DEF_IDLE    30
#define DEF_BRIGHT  180
#define POWER_TRIPLE_GAP_MS 900  /* max gap between presses of a triple-click */

/* colours: fb is 32bpp with byte order B,G,R,X (alpha byte 0xff) */
#define C_BG     0xFF0B1220u
#define C_BAR    0xFF16233Au
#define C_FG     0xFFE6EDF3u
#define C_DIM    0xFF8B98A9u
#define C_ACC    0xFF4CC2FFu
#define C_OK     0xFF3FB950u
#define C_WARN   0xFFD29922u

static int fb_fd = -1;
static uint8_t *fb_mem = NULL;
static struct fb_var_screeninfo vinfo;
static struct fb_fix_screeninfo finfo;
static size_t fb_size = 0;

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }
static int g_idle = DEF_IDLE;

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Check a process's command line (NUL-separated) for a substring. */
static int pid_cmdline_has(int pid, const char *needle)
{
    char path[64], buf[512];
    snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    for (ssize_t i = 0; i < n - 1; i++) if (!buf[i]) buf[i] = ' ';
    return strstr(buf, needle) != NULL;
}

/* A lock file contains the owner's pid. Treat a lock whose pid is gone as
 * stale (important because /tmp is on persistent rootfs for this kernel).
 * The desktop lock is only honoured if that pid is really desktop_start.sh,
 * otherwise a recycled pid after a reboot could keep fbscreen paused. */
static int lock_active(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    char b[64];
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return 1;             /* just created, owner may not have written yet */
    b[n] = 0;
    int pid = atoi(b);
    if (pid <= 0) return 1;
    if (kill(pid, 0) != 0 && errno != EPERM) {
        unlink(path);                  /* stale lock from a crash/reboot */
        return 0;
    }
    if (!strcmp(path, DESKTOP_LOCK) && !pid_cmdline_has(pid, "desktop_start")) {
        unlink(path);                  /* pid got recycled by an unrelated process */
        return 0;
    }
    return 1;
}

static void drain_events(int fd)
{
    struct input_event ev;
    if (fd < 0) return;
    while (read(fd, &ev, sizeof ev) == (ssize_t)sizeof ev) { /* discard */ }
}

/* Start the desktop supervisor in a detached session and reap the short-lived
 * intermediate child so fbscreen never accumulates zombies. */
static void launch_desktop(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        pid_t p2 = fork();
        if (p2 == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
                if (dn > 2) close(dn);
            }
            execl("/root/desktop/desktop_start.sh", "desktop_start.sh", (char *)0);
            _exit(127);
        }
        _exit(p2 < 0 ? 1 : 0);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

/* ------------------------------------------------------------------ sysfs */
static int write_file(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, val, strlen(val));
    int e = errno;
    close(fd);
    if (n != (ssize_t)strlen(val)) return -(e ? e : EIO);
    return 0;
}

static int read_line(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) { buf[0] = 0; return -1; }
    ssize_t r = read(fd, buf, n - 1);
    close(fd);
    if (r < 0) r = 0;
    buf[r] = 0;
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r')) buf[--r] = 0;
    return 0;
}

static int read_int(const char *path, long *out)
{
    char b[64];
    if (read_line(path, b, sizeof b) < 0 || !b[0]) return -1;
    *out = strtol(b, NULL, 10);
    return 0;
}

/* Battery state of charge in percent (0..100), or -1 when no source is
 * usable.  The MTK battery driver exposes BatteryPercent but reports -1 while
 * the fuel gauge has no valid SOC; capacity_smb and the battery_meter
 * voltage-mode estimate are the fallbacks (power_supply "capacity" itself is
 * -1 on this kernel). */
static int battery_pct(void)
{
    static const char *paths[] = {
        "/sys/devices/platform/battery/BatteryPercent",
        "/sys/class/power_supply/battery/capacity_smb",
        "/sys/devices/platform/battery_meter/FG_g_fg_dbg_percentage_voltmode",
        "/sys/class/power_supply/battery/capacity",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        long v = -1;
        if (read_int(paths[i], &v) == 0 && v >= 0 && v <= 100) return (int)v;
    }
    return -1;
}

static int set_brightness(int v)
{
    char b[16];
    snprintf(b, sizeof b, "%d", v);
    int rc = write_file(BL_PATH, b);
    if (rc < 0) fprintf(stderr, "fbscreen: set_brightness(%d) failed: %s\n", v, strerror(-rc));
    return rc;
}

static int set_fb_blank(int v)
{
    int rc = write_file(FB_BLANK, v ? "1" : "0");
    if (rc < 0) fprintf(stderr, "fbscreen: set_fb_blank(%d) failed: %s\n", v, strerror(-rc));
    return rc;
}

static int get_max_brightness(void)
{
    long v = 255;
    if (read_int(BL_MAX_PATH, &v) < 0 || v <= 0) v = 255;
    return (int)v;
}

/* ------------------------------------------------------------- framebuffer */
static int fb_open(void)
{
    fb_fd = open(FBDEV, O_RDWR);
    if (fb_fd < 0) { perror("open " FBDEV); return -1; }
    if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vinfo) < 0) { perror("FBIOGET_VSCREENINFO"); return -1; }
    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &finfo) < 0) { perror("FBIOGET_FSCREENINFO"); return -1; }
    fb_size = finfo.smem_len;
    if (!fb_size)
        fb_size = (size_t)finfo.line_length * vinfo.yres_virtual;
    fb_mem = mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (fb_mem == MAP_FAILED) { perror("mmap fb"); fb_mem = NULL; return -1; }
    return 0;
}

static inline void put_pixel(int x, int y, uint32_t c)
{
    if (x < 0 || y < 0 || x >= (int)vinfo.xres || y >= (int)vinfo.yres) return;
    size_t off = (size_t)(y + vinfo.yoffset) * finfo.line_length +
                 (size_t)(x + vinfo.xoffset) * (vinfo.bits_per_pixel / 8);
    if (off + 4 <= fb_size) *(uint32_t *)(fb_mem + off) = c;
}

static void fill_rect(int x, int y, int w, int h, uint32_t c)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            put_pixel(x + i, y + j, c);
}

static void clear_screen(uint32_t c)
{
    for (int y = 0; y < (int)vinfo.yres; y++)
        for (int x = 0; x < (int)vinfo.xres; x++)
            put_pixel(x, y, c);
}

static void draw_char(int x, int y, int ch, uint32_t c, int scale)
{
    if (ch < FONT_FIRST || ch > FONT_LAST) ch = '?';
    const unsigned char *g = font_bits[ch - FONT_FIRST];
    for (int row = 0; row < FONT_H; row++) {
        unsigned int bits = ((unsigned int)g[row * 2] << 8) | g[row * 2 + 1];
        for (int col = 0; col < FONT_W; col++) {
            if (bits & (1u << (FONT_W - 1 - col)))
                fill_rect(x + col * scale, y + row * scale, scale, scale, c);
        }
    }
}

/* 32x32 CJK cell, table is sorted by codepoint */
static void draw_cjk(int x, int y, unsigned int cp, uint32_t c, int scale)
{
    int lo = 0, hi = CJK_COUNT - 1, hit = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (cjk_cp[mid] == cp) { hit = mid; break; }
        if (cjk_cp[mid] < cp) lo = mid + 1; else hi = mid - 1;
    }
    if (hit < 0) { draw_char(x, y, '?', c, scale); return; }
    const unsigned char *g = cjk_bits[hit];
    for (int row = 0; row < CJK_H; row++) {
        unsigned int bits = 0;
        for (int k = 0; k < 4; k++) bits = (bits << 8) | g[row * 4 + k];
        for (int col = 0; col < CJK_W; col++) {
            if (bits & (1u << (CJK_W - 1 - col)))
                fill_rect(x + col * scale, y + row * scale, scale, scale, c);
        }
    }
}

/* decode one UTF-8 codepoint, advance *pp, return the codepoint */
static unsigned int utf8_next(const unsigned char **pp)
{
    const unsigned char *p = *pp;
    unsigned int cp = *p;
    if (cp < 0x80) { *pp = p + 1; return cp; }
    if ((cp & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        cp = ((cp & 0x1F) << 6) | (p[1] & 0x3F);
        *pp = p + 2; return cp;
    }
    if ((cp & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        cp = ((cp & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        *pp = p + 3; return cp;
    }
    *pp = p + 1;
    return '?';
}

static int glyph_w(unsigned int cp, int scale)
{
    return (cp < 0x80 ? FONT_W : CJK_W) * scale;
}

static int text_width(const char *s, int scale)
{
    int w = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) w += glyph_w(utf8_next(&p), scale);
    return w;
}

static void draw_text(int x, int y, const char *s, uint32_t c, int scale)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned int cp = utf8_next(&p);
        if (cp < 0x80) draw_char(x, y, (int)cp, c, scale);
        else draw_cjk(x, y, cp, c, scale);
        x += glyph_w(cp, scale);
    }
}

static void draw_text_center(int cx, int y, const char *s, uint32_t c, int scale)
{
    draw_text(cx - text_width(s, scale) / 2, y, s, c, scale);
}

/* --------------------------------------------------------------- data bits */
static void get_ip(const char *ifname, char *out, size_t n)
{
    out[0] = 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    if (ioctl(s, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
        inet_ntop(AF_INET, &sin->sin_addr, out, n);
    }
    close(s);
}

/* CPU usage between two /proc/stat samples */
static int cpu_usage_pct(void)
{
    static unsigned long long prev_total = 0, prev_idle = 0;
    static int have_prev = 0;
    char buf[512];
    int fd = open("/proc/stat", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (r <= 0) return -1;
    buf[r] = 0;
    char *p = buf;
    if (strncmp(p, "cpu ", 4) != 0) return -1;
    p += 4;
    unsigned long long v[10] = {0};
    for (int i = 0; i < 10 && *p; i++) {
        while (*p == ' ') p++;
        if (*p == '\n' || !*p) break;
        v[i] = strtoull(p, &p, 10);
    }
    unsigned long long idle = v[3] + v[4];
    unsigned long long total = 0;
    for (int i = 0; i < 8; i++) total += v[i];
    if (!have_prev) { prev_total = total; prev_idle = idle; have_prev = 1; return -1; }
    unsigned long long dt = total - prev_total, di = idle - prev_idle;
    prev_total = total; prev_idle = idle;
    if (!dt) return -1;
    int pct = (int)((dt - di) * 100 / dt);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

static void fmt_uptime(char *out, size_t n)
{
    char b[64];
    read_line("/proc/uptime", b, sizeof b);
    double up = strtod(b, NULL);
    long s = (long)up;
    int d = s / 86400, h = (s % 86400) / 3600, m = (s % 3600) / 60, sec = s % 60;
    if (d) snprintf(out, n, "%dd %02d:%02d:%02d", d, h, m, sec);
    else   snprintf(out, n, "%02d:%02d:%02d", h, m, sec);
}

/* ------------------------------------------------------------------ layout */
static void draw_status(void)
{
    char ip[64], line[256], up[32];
    int W = (int)vinfo.xres;
    int x0 = 48;
    int y = 90;

    clear_screen(C_BG);

    /* title bar */
    fill_rect(0, 0, W, 8, C_ACC);
    draw_text(x0, y, "360 N4 Linux", C_ACC, 2);
    y += FONT_H * 2 + 6;
    draw_text(x0, y, "360 N4 / MTK6797M", C_DIM, 1);
    y += FONT_H + 14;
    fill_rect(x0, y, W - 2 * x0, 2, C_BAR);
    y += 24;

    /* network */
    get_ip("wlan0", ip, sizeof ip);
    draw_text(x0, y, "网络", C_ACC, 1);
    y += FONT_H + 4;
    if (ip[0]) {
        snprintf(line, sizeof line, "wlan0  %s/24", ip);
        draw_text(x0, y, line, C_FG, 1); y += FONT_H;
        snprintf(line, sizeof line, "SSH    root@%s  port 22", ip);
        draw_text(x0, y, line, C_OK, 1); y += FONT_H;
    } else {
        draw_text(x0, y, "wlan0  (无 IPv4)", C_WARN, 1); y += FONT_H;
        draw_text(x0, y, "SSH    端口 22", C_DIM, 1); y += FONT_H;
    }
    y += 12;
    fill_rect(x0, y, W - 2 * x0, 2, C_BAR);
    y += 20;

    /* load / system */
    draw_text(x0, y, "负载", C_ACC, 1);
    y += FONT_H + 4;

    fmt_uptime(up, sizeof up);
    snprintf(line, sizeof line, "运行 %s", up);
    draw_text(x0, y, line, C_FG, 1); y += FONT_H;

    char la[64] = "?";
    read_line("/proc/loadavg", la, sizeof la);
    char *sp = strchr(la, ' ');          /* cut at 4th field (running/total) */
    if (sp) { char *s2 = strchr(sp + 1, ' '); if (s2) { char *s3 = strchr(s2 + 1, ' '); if (s3) *s3 = 0; } }
    snprintf(line, sizeof line, "负载 %s", la);
    draw_text(x0, y, line, C_FG, 1); y += FONT_H;

    int cpu = cpu_usage_pct();
    if (cpu >= 0) snprintf(line, sizeof line, "CPU  %d%%", cpu);
    else snprintf(line, sizeof line, "CPU  --%%");
    draw_text(x0, y, line, (cpu >= 80) ? C_WARN : C_FG, 1); y += FONT_H;

    y += 12;
    fill_rect(x0, y, W - 2 * x0, 2, C_BAR);
    y += 20;

    /* resources */
    draw_text(x0, y, "资源", C_ACC, 1);
    y += FONT_H + 4;

    /* memory */
    {
        long total = 0, avail = 0;
        char b[128];
        if (read_line("/proc/meminfo", b, sizeof b) == 0) {
            /* first line: MemTotal:  N kB */
            total = strtol(strchr(b, ':') + 1, NULL, 10);
        }
        int fd = open("/proc/meminfo", O_RDONLY);
        if (fd >= 0) {
            char buf[4096];
            ssize_t r = read(fd, buf, sizeof buf - 1);
            close(fd);
            if (r > 0) {
                buf[r] = 0;
                char *m = strstr(buf, "MemAvailable:");
                if (m) avail = strtol(strchr(m, ':') + 1, NULL, 10);
            }
        }
        if (total > 0) {
            long used = total - avail;
            snprintf(line, sizeof line, "内存 %ld / %ld MB  %ld%%",
                     used / 1024, total / 1024, used * 100 / total);
        } else snprintf(line, sizeof line, "内存 n/a");
        draw_text(x0, y, line, C_FG, 1); y += FONT_H;
    }

    /* disk (rootfs) */
    {
        struct statvfs st;
        if (statvfs("/", &st) == 0) {
            unsigned long long tot = (unsigned long long)st.f_blocks * st.f_frsize / (1024 * 1024);
            unsigned long long fre = (unsigned long long)st.f_bavail * st.f_frsize / (1024 * 1024);
            unsigned long long used = tot - fre;
            snprintf(line, sizeof line, "磁盘 %llu / %llu MB  %d%%",
                     used, tot, tot ? (int)(used * 100 / tot) : 0);
        } else snprintf(line, sizeof line, "磁盘 n/a");
        draw_text(x0, y, line, C_FG, 1); y += FONT_H;
    }

    /* temperatures */
    {
        long cpu_t = -999, bat_t = -999;
        read_int("/sys/class/thermal/thermal_zone1/temp", &cpu_t); /* mtktscpu  */
        read_int("/sys/class/thermal/thermal_zone0/temp", &bat_t); /* mtktsbattery */
        snprintf(line, sizeof line, "温度 CPU %ld.%ldC  电池 %ld.%ldC",
                 cpu_t / 1000, (cpu_t % 1000) / 100, bat_t / 1000, (bat_t % 1000) / 100);
        draw_text(x0, y, line, (cpu_t >= 60000) ? C_WARN : C_FG, 1); y += FONT_H;
    }

    /* battery */
    {
        long mv = 0;
        char status[64] = "";
        int pct = battery_pct();
        read_int("/sys/class/power_supply/battery/batt_vol", &mv);
        read_line("/sys/class/power_supply/battery/status", status, sizeof status);
        /* sysfs gives English ("Charging"/"Discharging"/"Full"/"Not charging") */
        const char *st_cn = "未知";
        if (strstr(status, "Charging") && !strstr(status, "Not")) st_cn = "充电中";
        else if (strstr(status, "Discharging")) st_cn = "放电中";
        else if (strstr(status, "Full"))        st_cn = "已充满";
        else if (strstr(status, "Not charging")) st_cn = "未充电";
        if (pct >= 0)
            snprintf(line, sizeof line, "电池 %d%%  %ld.%02ld V  %s",
                     pct, mv / 1000, (mv % 1000) / 10, st_cn);
        else
            snprintf(line, sizeof line, "电池 --%%  %ld.%02ld V  %s",
                     mv / 1000, (mv % 1000) / 10, st_cn);
        draw_text(x0, y, line, (pct >= 0 && pct < 20) ? C_WARN : C_FG, 1);
        y += FONT_H;
    }

    y += 16;
    fill_rect(x0, y, W - 2 * x0, 2, C_BAR);
    y += 20;

    /* clock */
    time_t t = time(NULL);
    struct tm tmv;
    setenv("TZ", "CST-8", 1);
    tzset();
    localtime_r(&t, &tmv);
    strftime(line, sizeof line, "%Y-%m-%d %H:%M:%S", &tmv);
    draw_text(x0, y, line, C_FG, 1); y += FONT_H;

    snprintf(line, sizeof line, "单击 息屏/唤醒 | 连按3次 进桌面 | 空闲 %ds 秒熄屏", g_idle);
    draw_text(x0, y, line, C_DIM, 1);

    /* touch button: opens the Wi-Fi setup tool (wifigui) */
    int by = 1640;
    fill_rect(x0, by, W - 2 * x0, 140, C_BAR);
    fill_rect(x0, by, W - 2 * x0, 4, C_ACC);
    fill_rect(x0, by + 136, W - 2 * x0, 4, C_ACC);
    draw_text_center(W / 2, by + 38, "Wi-Fi 设置  (点这里)", C_ACC, 2);
}

/* ------------------------------------------------------------------- modes */
static int do_blank(void)
{
    int rc1 = set_brightness(0);
    int rc2 = set_fb_blank(1);
    fprintf(stderr, "fbscreen: BLANK bl_rc=%d blank_rc=%d\n", rc1, rc2);
    return rc1 | rc2;
}

static int do_unblank(int bright)
{
    int rc1 = set_fb_blank(0);
    int rc2 = set_brightness(bright);
    fprintf(stderr, "fbscreen: UNBLANK blank_rc=%d bl_rc=%d bright=%d\n", rc1, rc2, bright);
    return rc1 | rc2;
}

static int t_touching = 0, t_down_valid = 0, t_dx = 0, t_dy = 0, t_lx = 0, t_ly = 0;

/* feed one evdev event from the touch panel; returns 1 when a finger lifts */
static int touch_feed(const struct input_event *ev)
{
    if (ev->type == EV_ABS) {
        switch (ev->code) {
        case ABS_X:
        case ABS_MT_POSITION_X: t_lx = ev->value; break;
        case ABS_Y:
        case ABS_MT_POSITION_Y: t_ly = ev->value; break;
        case ABS_MT_TRACKING_ID:
            if (ev->value >= 0) {
                if (!t_touching) { t_touching = 1; t_down_valid = 0; }
            } else if (t_touching) {
                t_touching = 0;
                return 1;
            }
            break;
        }
    } else if (ev->type == EV_KEY && ev->code == BTN_TOUCH) {
        if (ev->value == 1) {
            if (!t_touching) { t_touching = 1; t_down_valid = 0; }
        } else if (ev->value == 0 && t_touching) {
            t_touching = 0;
            return 1;
        }
    } else if (ev->type == EV_SYN) {
        if (t_touching && !t_down_valid) {
            t_dx = t_lx;
            t_dy = t_ly;
            t_down_valid = 1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    int idle = DEF_IDLE;
    int bright = DEF_BRIGHT;
    int mode = 0; /* 0 = daemon, 1 = draw once, 2 = blank, 3 = unblank */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--draw")) mode = 1;
        else if (!strcmp(argv[i], "--blank")) mode = 2;
        else if (!strcmp(argv[i], "--unblank")) mode = 3;
        else if (!strcmp(argv[i], "--idle") && i + 1 < argc) idle = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bright") && i + 1 < argc) bright = atoi(argv[++i]);
    }
    if (bright <= 0) bright = DEF_BRIGHT;
    g_idle = idle;
    int maxb = get_max_brightness();
    if (bright > maxb) bright = maxb;

    if (mode == 2) { do_blank(); return 0; }
    if (mode == 3) { do_unblank(bright); return 0; }

    if (fb_open() < 0) return 1;

    if (mode == 1) { draw_status(); return 0; }

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    /* open key devices: mtk-kpd (event2) + mtk-tpd-kpd (event23, if present) */
    static const char *keydevs[] = { KPD_EVENT, "/dev/input/event23", NULL };
    int kfds[4];
    int nk = 0;
    for (int i = 0; keydevs[i] && nk < 4; i++) {
        int fd = open(keydevs[i], O_RDONLY | O_NONBLOCK);
        if (fd >= 0) kfds[nk++] = fd;
        else fprintf(stderr, "fbscreen: open %s: %s\n", keydevs[i], strerror(errno));
    }
    if (!nk) fprintf(stderr, "fbscreen: WARNING no key device (no wake key)\n");

    int tfd = open(TOUCH_EVENT, O_RDONLY | O_NONBLOCK);
    if (tfd < 0) fprintf(stderr, "fbscreen: open %s: %s (no touch)\n", TOUCH_EVENT, strerror(errno));

    /* initial: screen on + draw */
    do_unblank(bright);
    draw_status();
    long long last_activity_ms = now_ms();
    long long last_draw_ms = last_activity_ms;
    int blanked = 0;
    int power_count = 0;
    int power_woke = 0;
    int desk_was_locked = 0;
    int wifi_was_locked = 0;
    long long last_power_ms = 0;
    long long last_raw_press_ms = 0;
    fprintf(stderr, "fbscreen: daemon start idle=%ds bright=%d kfds=%d touch=%d\n",
            idle, bright, nk, tfd >= 0);

    while (!g_stop) {
        struct pollfd pfd[6];
        for (int i = 0; i < nk; i++) { pfd[i].fd = kfds[i]; pfd[i].events = POLLIN; pfd[i].revents = 0; }
        int nt = nk;
        if (tfd >= 0) { pfd[nt].fd = tfd; pfd[nt].events = POLLIN; pfd[nt].revents = 0; nt++; }
        int pr = poll(pfd, nt, 300);   /* 300ms slice so the triple-click window expires */

        /* wifigui owns the panel: pause drawing / blanking */
        if (lock_active(WIFI_LOCK)) {
            wifi_was_locked = 1;
            desk_was_locked = 0;
            last_activity_ms = now_ms();
            last_draw_ms = last_activity_ms;
            power_count = 0;
            continue;
        }
        if (wifi_was_locked) {
            /* wifigui crashed or exited without unblanking: take the panel back
             * with the light on and repaint the status page. */
            wifi_was_locked = 0;
            do_unblank(bright);
            blanked = 0;
            draw_status();
            last_draw_ms = last_activity_ms = now_ms();
            last_raw_press_ms = now_ms();
            continue;
        }

        /* desktop owns the panel: just drain input and wait for its exit */
        if (lock_active(DESKTOP_LOCK)) {
            desk_was_locked = 1;
            for (int i = 0; i < nk; i++) drain_events(kfds[i]);
            drain_events(tfd);
            last_activity_ms = now_ms();
            last_draw_ms = last_activity_ms;
            power_count = 0;
            power_woke = 0;
            blanked = 0; /* desktop power daemon owns the backlight while locked */
            continue;
        }
        if (desk_was_locked) {
            /* the desktop supervisor exited and removed its lock: repaint the status page */
            desk_was_locked = 0;
            for (int i = 0; i < nk; i++) drain_events(kfds[i]);
            drain_events(tfd);
            power_count = 0;
            power_woke = 0;
            last_raw_press_ms = now_ms();
            do_unblank(bright);
            blanked = 0;
            draw_status();
            last_draw_ms = last_activity_ms = now_ms();
        }

        if (pr > 0) {
            for (int i = 0; i < nk; i++) {
                if (!(pfd[i].revents & POLLIN)) continue;
                struct input_event ev;
                while (read(kfds[i], &ev, sizeof ev) == (ssize_t)sizeof ev) {
                    if (ev.type == EV_KEY && ev.value == 1) { /* key press */
                        last_activity_ms = now_ms();
                        if (ev.code == KEY_POWER) {
                            long long nowm = now_ms();
                            /* the same physical key can appear on event2 + event23 with
                             * near-identical timestamps; count it only once */
                            if (nowm - last_raw_press_ms < 30) continue;
                            last_raw_press_ms = nowm;
                            if (power_count > 0 && nowm - last_power_ms > POWER_TRIPLE_GAP_MS)
                                power_count = 0;
                            last_power_ms = nowm;
                            power_count++;
                            /* wake on any press; single-click blank is decided after the gap */
                            if (blanked) {
                                do_unblank(bright);
                                blanked = 0;
                                power_woke = 1;
                                draw_status();
                                last_draw_ms = last_activity_ms;
                            }
                            if (power_count == 3) {
                                /* triple click: start the Chinese desktop (runs in background,
                                 * desktop_start.sh sets /tmp/desktop.lock so we pause meanwhile) */
                                power_count = 0;
                                power_woke = 0;
                                fprintf(stderr, "fbscreen: triple power -> launching desktop\n");
                                draw_text(48, 1480, "正在启动中文桌面...", C_ACC, 1);
                                launch_desktop();
                                /* wait until the supervisor has taken the lock so a stray
                                 * key press during startup cannot blank the screen */
                                for (int w = 0; w < 40; w++) {
                                    if (lock_active(DESKTOP_LOCK)) { desk_was_locked = 1; break; }
                                    usleep(100000);
                                }
                                last_activity_ms = now_ms();
                            }
                            continue;
                        }
                        if (blanked) {
                            do_unblank(bright);
                            blanked = 0;
                            draw_status();
                            last_draw_ms = last_activity_ms;
                        }
                    }
                }
            }
            if (tfd >= 0 && nk < nt && (pfd[nk].revents & POLLIN)) {
                struct input_event ev;
                int got_tap = 0;
                while (read(tfd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                    if ((ev.type == EV_ABS &&
                         (ev.code == ABS_MT_TRACKING_ID || ev.code == ABS_MT_POSITION_X ||
                          ev.code == ABS_MT_POSITION_Y || ev.code == ABS_X || ev.code == ABS_Y)) ||
                        (ev.type == EV_KEY && ev.code == BTN_TOUCH))
                        last_activity_ms = now_ms();
                    if (touch_feed(&ev)) got_tap = 1;
                }
                if (got_tap) {
                    power_count = 0;
                    power_woke = 0;
                    if (blanked) {
                        do_unblank(bright);
                        blanked = 0;
                        draw_status();
                        last_draw_ms = last_activity_ms;
                    } else if (abs(t_lx - t_dx) <= 80 && abs(t_ly - t_dy) <= 80 &&
                               t_lx >= 48 && t_lx < (int)vinfo.xres - 48 &&
                               t_ly >= 1640 && t_ly < 1780) {
                        fprintf(stderr, "fbscreen: launching wifigui\n");
                        int rc = system("/root/wifigui");
                        fprintf(stderr, "fbscreen: wifigui rc=%d\n", rc);
                        while (read(tfd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                            touch_feed(&ev);
                        }
                        do_unblank(bright);
                        blanked = 0;
                        draw_status();
                        last_draw_ms = last_activity_ms = now_ms();
                    }
                }
            }
        }
        long long nowm = now_ms();
        if (power_count > 0 && nowm - last_power_ms > POWER_TRIPLE_GAP_MS) {
            if (power_count == 1 && !blanked && !power_woke) {
                /* a single press blanks the screen after the triple-click window expires */
                do_blank();
                blanked = 1;
            }
            /* power_count == 2: two presses do nothing */
            power_count = 0;
            power_woke = 0;
        }
        if (!blanked && idle > 0 && !t_touching &&
            nowm - last_activity_ms >= (long long)idle * 1000) {
            do_blank();
            blanked = 1;
        }
        if (!blanked && nowm - last_draw_ms >= 5000) {
            draw_status();
            last_draw_ms = nowm;
        }
    }

    if (blanked) do_unblank(bright);
    return 0;
}
