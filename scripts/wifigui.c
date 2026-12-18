// wifigui.c - touch Wi-Fi setup UI for 360 N4 (MT6797M) Linux.
//
// A standalone framebuffer app (no X11 / no desktop): scans with wpa_cli,
// shows nearby SSIDs, lets the user type the password on a built-in on-screen
// keyboard, connects through wpa_supplicant, runs udhcpc and saves the chosen
// network to /etc/wpa_supplicant/wpa_supplicant.conf so the next boot (n4-boot)
// comes up on the new Wi-Fi automatically.
//
// Input : /dev/input/event22 (mtk-tpd touch), /dev/input/event23 (keys)
// Output: /dev/fb0 (1080x1920, 32bpp)
// Lock  : /tmp/wifigui.lock tells fbscreen to pause while we own the panel.
//
// Build: zig cc -target aarch64-linux-musl -static -Os -s -o wifigui wifigui.c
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
#include <time.h>
#include <unistd.h>

#include "font16x32.h"

#define FBDEV       "/dev/fb0"
#define TOUCH_EVENT "/dev/input/event22"
#define KPD_EVENT   "/dev/input/event2"
#define KPD_EVENT2  "/dev/input/event23"
#define LOCK_PATH   "/tmp/wifigui.lock"
#define WPA_CONF    "/etc/wpa_supplicant/wpa_supplicant.conf"
#define WPA_IFACE   "wlan0"
#define WPA_CLI     "/sbin/wpa_cli"
#define BL_PATH     "/sys/class/leds/lcd-backlight/brightness"
#define FB_BLANK    "/sys/class/graphics/fb0/blank"

#define DEF_BRIGHT  180
#define IDLE_BLANK  30

/* colours: fb is 32bpp, byte order B,G,R,X (0xAARRGGBB) */
#define C_BG     0xFF0B1220u
#define C_BAR    0xFF16233Au
#define C_KEY    0xFF1C2A3Eu
#define C_KEY2   0xFF2A3B55u
#define C_FG     0xFFE6EDF3u
#define C_DIM    0xFF8B98A9u
#define C_ACC    0xFF4CC2FFu
#define C_OK     0xFF3FB950u
#define C_WARN   0xFFD29922u
#define C_ERR    0xFFF85149u

static int fb_fd = -1;
static uint8_t *fb_mem = NULL;
static struct fb_var_screeninfo vinfo;
static struct fb_fix_screeninfo finfo;
static size_t fb_size = 0;
static int W = 1080, H = 1920;

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

/* ------------------------------------------------------------------ sysfs */
static int write_file(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, val, strlen(val));
    int e = errno;
    close(fd);
    return (n == (ssize_t)strlen(val)) ? 0 : -(e ? e : EIO);
}

static void set_brightness(int v)
{
    char b[16];
    snprintf(b, sizeof b, "%d", v);
    write_file(BL_PATH, b);
}

static void set_fb_blank(int v)
{
    write_file(FB_BLANK, v ? "1" : "0");
}

static void do_blank(void)
{
    set_brightness(0);
    set_fb_blank(1);
}

static void do_unblank(void)
{
    set_fb_blank(0);
    set_brightness(DEF_BRIGHT);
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
    W = (int)vinfo.xres;
    H = (int)vinfo.yres;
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
    fill_rect(0, 0, W, H, c);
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
    if (p[1] && (cp & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        cp = ((cp & 0x1F) << 6) | (p[1] & 0x3F);
        *pp = p + 2; return cp;
    }
    if (p[1] && p[2] && (cp & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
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

/* draw at most maxw pixels of text (UTF-8 aware) */
static void draw_text_fit(int x, int y, const char *s, uint32_t c, int scale, int maxw)
{
    int used = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned int cp = utf8_next(&p);
        int w = glyph_w(cp, scale);
        if (used + w > maxw) break;
        if (cp < 0x80) draw_char(x, y, (int)cp, c, scale);
        else draw_cjk(x, y, cp, c, scale);
        x += w;
        used += w;
    }
}

static void draw_text_center(int cx, int y, const char *s, uint32_t c, int scale)
{
    draw_text(cx - text_width(s, scale) / 2, y, s, c, scale);
}

static void draw_button(int x, int y, int w, int h, const char *label, uint32_t bg, uint32_t fg, int scale)
{
    fill_rect(x, y, w, h, bg);
    int tw = text_width(label, scale);
    int th = FONT_H * scale;
    draw_text(x + (w - tw) / 2, y + (h - th) / 2, label, fg, scale);
}

static int in_rect(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

/* --------------------------------------------------------------- network */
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

struct net {
    char ssid[64];
    int sig;
    int secure;
};

struct wpa_status {
    char state[32];
    char ssid[128];
    char ip[64];
    int id;
};

static int run_cmd(const char *cmd, char *out, size_t outn)
{
    if (outn) out[0] = 0;
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    size_t used = 0;
    char tmp[512];
    while (fgets(tmp, sizeof tmp, fp)) {
        size_t l = strlen(tmp);
        if (used + l + 1 < outn) {
            memcpy(out + used, tmp, l);
            used += l;
            out[used] = 0;
        }
    }
    return pclose(fp);
}

static int sh_quote(const char *s, char *out, size_t n)
{
    size_t j = 0;
    if (j + 2 >= n) return -1;
    out[j++] = '\'';
    for (const char *p = s; *p; p++) {
        if (*p == '\'') {
            if (j + 5 >= n) break;
            memcpy(out + j, "'\\''", 4);
            j += 4;
        } else {
            if (j + 2 >= n) break;
            out[j++] = *p;
        }
    }
    out[j++] = '\'';
    out[j] = 0;
    return 0;
}

static int wpa_run(int argc, char **argv, char *out, size_t outn)
{
    char cmd[2048];
    size_t pos = (size_t)snprintf(cmd, sizeof cmd, "%s -i %s", WPA_CLI, WPA_IFACE);
    for (int i = 0; i < argc && pos < sizeof cmd - 64; i++) {
        char q[512];
        if (sh_quote(argv[i], q, sizeof q) < 0) continue;
        pos += (size_t)snprintf(cmd + pos, sizeof cmd - pos, " %s", q);
    }
    return run_cmd(cmd, out, outn);
}

static void get_status(struct wpa_status *st)
{
    memset(st, 0, sizeof *st);
    st->id = -1;
    char buf[2048];
    char *av[] = { "status", NULL };
    wpa_run(1, av, buf, sizeof buf);
    char *p = buf;
    while (*p) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if (!strncmp(p, "wpa_state=", 10))
            snprintf(st->state, sizeof st->state, "%s", p + 10);
        else if (!strncmp(p, "ssid=", 5))
            snprintf(st->ssid, sizeof st->ssid, "%s", p + 5);
        else if (!strncmp(p, "ip_address=", 11))
            snprintf(st->ip, sizeof st->ip, "%s", p + 11);
        else if (!strncmp(p, "id=", 3))
            st->id = atoi(p + 3);
        if (!e) break;
        p = e + 1;
    }
}

static int list_networks(int *ids, int max)
{
    char buf[4096];
    char *av[] = { "list_networks", NULL };
    wpa_run(1, av, buf, sizeof buf);
    int n = 0;
    char *p = buf;
    while (*p) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if (p[0] >= '0' && p[0] <= '9') {
            if (n < max) ids[n++] = atoi(p);
        }
        if (!e) break;
        p = e + 1;
    }
    return n;
}

/* value sent to wpa_cli as a quoted wpa_supplicant string: "..." */
static void wpa_value(const char *s, char *out, size_t n)
{
    size_t j = 0;
    if (j + 1 < n) out[j++] = '"';
    for (const char *p = s; *p && j + 3 < n; p++) {
        if (*p == '"' || *p == '\\') out[j++] = '\\';
        out[j++] = *p;
    }
    if (j + 1 < n) out[j++] = '"';
    out[j] = 0;
}

/* escape a value for the wpa_supplicant.conf file */
static void file_escape(const char *s, char *out, size_t n)
{
    size_t j = 0;
    for (const char *p = s; *p && j + 3 < n; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\n' || ch == '\r') continue;
        if (ch == '"' || ch == '\\') out[j++] = '\\';
        out[j++] = (char)ch;
    }
    out[j] = 0;
}

static int write_wpa_conf(const char *ssid, const char *pass)
{
    char es[160], ep[160], tmp[256];
    file_escape(ssid, es, sizeof es);
    file_escape(pass ? pass : "", ep, sizeof ep);
    snprintf(tmp, sizeof tmp, "%s.tmp", WPA_CONF);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "ctrl_interface=/var/run/wpa_supplicant\n");
    fprintf(f, "update_config=0\n\n");
    fprintf(f, "network={\n");
    fprintf(f, "    ssid=\"%s\"\n", es);
    if (pass && pass[0])
        fprintf(f, "    psk=\"%s\"\n    key_mgmt=WPA-PSK\n", ep);
    else
        fprintf(f, "    key_mgmt=NONE\n");
    fprintf(f, "}\n");
    fclose(f);
    chmod(tmp, 0600);
    return rename(tmp, WPA_CONF);
}

/* decode wpa_cli's \xNN / \\ escapes into raw bytes */
static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void wpa_unescape(const char *in, char *out, size_t n)
{
    size_t j = 0;
    for (const char *p = in; *p && j + 1 < n; p++) {
        if (p[0] == '\\' && p[1] == 'x' && p[2] && p[3]) {
            int hi = hexval(p[2]), lo = hexval(p[3]);
            if (hi >= 0 && lo >= 0) {
                out[j++] = (char)((hi << 4) | lo);
                p += 3;
                continue;
            }
        }
        if (p[0] == '\\' && p[1]) { p++; out[j++] = *p; continue; }
        out[j++] = *p;
    }
    out[j] = 0;
}

/* scan and return deduped list sorted by signal strength (best first) */
static int do_scan(struct net *out, int max)
{
    char tmp[256];
    char *av[] = { "scan", NULL };
    wpa_run(1, av, tmp, sizeof tmp);
    sleep(4);
    static char buf[65536];
    char *av2[] = { "scan_results", NULL };
    wpa_run(1, av2, buf, sizeof buf);
    int n = 0;
    char *p = buf;
    while (*p) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if (strncmp(p, "bssid", 5) != 0 && strchr(p, '\t')) {
            char *f1 = strchr(p, '\t');
            if (f1) {
                *f1 = 0;
                char *f2 = strchr(f1 + 1, '\t');
                if (f2) {
                    *f2 = 0;
                    char *f3 = strchr(f2 + 1, '\t');
                    if (f3) {
                        *f3 = 0;
                        char *f4 = strchr(f3 + 1, '\t');
                        if (f4) {
                            *f4 = 0;
                            int sig = atoi(f2 + 1);
                            char *flags = f3 + 1;
                            char ssid[96];
                            wpa_unescape(f4 + 1, ssid, sizeof ssid);
                            if (ssid[0] && sig != 0 && !strstr(ssid, "NVRAM WARNING")) {
                                int secure = (strstr(flags, "WPA") || strstr(flags, "WEP") ||
                                              strstr(flags, "SAE") || strstr(flags, "RSN")) ? 1 : 0;
                                int found = -1;
                                for (int i = 0; i < n; i++)
                                    if (!strcmp(out[i].ssid, ssid)) { found = i; break; }
                                if (found >= 0) {
                                    if (sig > out[found].sig) out[found].sig = sig;
                                } else if (n < max) {
                                    snprintf(out[n].ssid, sizeof out[n].ssid, "%s", ssid);
                                    out[n].sig = sig;
                                    out[n].secure = secure;
                                    n++;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!e) break;
        p = e + 1;
    }
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++)
            if (out[j].sig > out[i].sig) {
                struct net t = out[i]; out[i] = out[j]; out[j] = t;
            }
    return n;
}

/* connect to ssid/pass; on success persists WPA_CONF and removes old networks.
 * returns 0 ok, -1 failed (old networks restored), -2 associated but no DHCP */
static int connect_net(const char *ssid, const char *pass, char *msg, size_t msgn)
{
    int olds[32];
    int nold = list_networks(olds, 32);
    char out[2048], ids[16], quoted[256];
    char *av[6];

    av[0] = "add_network"; av[1] = NULL;
    wpa_run(1, av, out, sizeof out);
    int nid = atoi(out);
    if (strstr(out, "FAIL") || nid < 0) {
        snprintf(msg, msgn, "添加网络失败。\nwpa_supplicant 返回：%s", out);
        return -1;
    }
    snprintf(ids, sizeof ids, "%d", nid);

    wpa_value(ssid, quoted, sizeof quoted);
    av[0] = "set_network"; av[1] = ids; av[2] = "ssid"; av[3] = quoted; av[4] = NULL;
    wpa_run(4, av, out, sizeof out);
    if (strstr(out, "FAIL")) {
        snprintf(msg, msgn, "设置 SSID 失败。\n%s", out);
        goto fail_rm;
    }

    if (pass && pass[0]) {
        wpa_value(pass, quoted, sizeof quoted);
        av[0] = "set_network"; av[1] = ids; av[2] = "psk"; av[3] = quoted; av[4] = NULL;
        wpa_run(4, av, out, sizeof out);
        if (strstr(out, "FAIL")) {
            snprintf(msg, msgn, "密码不合法。\nWPA 需要 8-63 个字符。");
            goto fail_rm;
        }
    } else {
        av[0] = "set_network"; av[1] = ids; av[2] = "key_mgmt"; av[3] = "NONE"; av[4] = NULL;
        wpa_run(4, av, out, sizeof out);
    }

    av[0] = "select_network"; av[1] = ids; av[2] = NULL;
    wpa_run(2, av, out, sizeof out);

    int ok = 0;
    for (int i = 0; i < 44; i++) {      /* up to ~22 s */
        usleep(500000);
        struct wpa_status st;
        get_status(&st);
        if (!strcmp(st.state, "COMPLETED")) { ok = 1; break; }
    }
    if (!ok) {
        snprintf(msg, msgn, "连不上 %s。\n请检查密码和信号强度后重试。", ssid);
        goto fail_restore;
    }

    /* DHCP client-id = option 61 prefix 01 + ASCII "360N4". */
    system("kill $(pidof udhcpc) 2>/dev/null");
    char dhcp[1024];
    run_cmd("udhcpc -i wlan0 -q -n -t 12 -T 2 -x 0x3d:01:33:36:30:4e:34 -x lease:604800 2>&1", dhcp, sizeof dhcp);
    char ip[64] = "";
    get_ip("wlan0", ip, sizeof ip);
    if (!ip[0]) {
        snprintf(msg, msgn, "Wi-Fi 关联成功，但没拿到 IP。\nSSID：%s\n请检查路由器或重试。", ssid);
        write_wpa_conf(ssid, pass);
        for (int i = 0; i < nold; i++) {
            if (olds[i] == nid) continue;
            char b[16];
            snprintf(b, sizeof b, "%d", olds[i]);
            av[0] = "remove_network"; av[1] = b; av[2] = NULL;
            wpa_run(2, av, out, sizeof out);
        }
        return -2;
    }

    write_wpa_conf(ssid, pass);
    for (int i = 0; i < nold; i++) {
        if (olds[i] == nid) continue;
        char b[16];
        snprintf(b, sizeof b, "%d", olds[i]);
        av[0] = "remove_network"; av[1] = b; av[2] = NULL;
        wpa_run(2, av, out, sizeof out);
    }
    snprintf(msg, msgn, "网络：%s\nIP：  %s\n已保存，下次开机自动连接。", ssid, ip);
    return 0;

fail_rm:
    av[0] = "remove_network"; av[1] = ids; av[2] = NULL;
    wpa_run(2, av, out, sizeof out);
fail_restore:
    av[0] = "remove_network"; av[1] = ids; av[2] = NULL;
    wpa_run(2, av, out, sizeof out);
    for (int i = 0; i < nold; i++) {
        char b[16];
        snprintf(b, sizeof b, "%d", olds[i]);
        av[0] = "enable_network"; av[1] = b; av[2] = NULL;
        wpa_run(2, av, out, sizeof out);
    }
    av[0] = "reconnect"; av[1] = NULL;
    wpa_run(1, av, out, sizeof out);
    return -1;
}

/* --------------------------------------------------------------- UI state */
enum { S_MAIN, S_PASS, S_CONNECTING, S_RESULT };

#define ROW_H   100
#define LIST_Y  280
#define VIS     13

static int screen = S_MAIN;
static struct net nets[64];
static int nnets = -1;          /* -1 = scanning */
static int nsel = -1;
static int list_top = 0;
static char cur_ssid[64];
static char cur_pass[64];
static int kb_page = 0;         /* 0 = letters, 1 = symbols */
static int kb_shift = 0;
static char result_msg[512];
static int result_ok = 0;
static int g_blanked = 0;
static long long g_last_act_ms = 0;

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

enum { K_CHAR, K_SHIFT, K_DEL, K_PAGE, K_SPACE, K_CANCEL, K_CONNECT };

typedef struct {
    int x, y, w, h;
    char label[12];
    char code[4];
    int kind;
} Key;

static void add_key(Key *K, int *n, int x, int y, int w, int h, const char *label,
                    const char *code, int kind)
{
    if (*n >= 64) return;
    Key *k = &K[(*n)++];
    k->x = x; k->y = y; k->w = w; k->h = h;
    snprintf(k->label, sizeof k->label, "%s", label);
    snprintf(k->code, sizeof k->code, "%s", code ? code : "");
    k->kind = kind;
}

static int build_keys(Key *K)
{
    int n = 0;
    const int KH = 170, GAP = 16;
    int y = 420;
    if (kb_page == 0) {
        const char *r1 = "qwertyuiop";
        const char *r2 = "asdfghjkl";
        const char *r3 = "zxcvbnm";
        const int kw = 95, g = 10;
        for (int i = 0; r1[i]; i++) {
            char lab[2] = { (char)(kb_shift ? r1[i] - 32 : r1[i]), 0 };
            add_key(K, &n, 20 + i * (kw + g), y, kw, KH, lab, lab, K_CHAR);
        }
        y += KH + GAP;
        for (int i = 0; r2[i]; i++) {
            char lab[2] = { (char)(kb_shift ? r2[i] - 32 : r2[i]), 0 };
            add_key(K, &n, 72 + i * (kw + g), y, kw, KH, lab, lab, K_CHAR);
        }
        y += KH + GAP;
        int x = 12;
        add_key(K, &n, x, y, 150, KH, kb_shift ? "大写" : "小写", "", K_SHIFT);
        x += 150 + g;
        for (int i = 0; r3[i]; i++) {
            char lab[2] = { (char)(kb_shift ? r3[i] - 32 : r3[i]), 0 };
            add_key(K, &n, x, y, kw, KH, lab, lab, K_CHAR);
            x += kw + g;
        }
        add_key(K, &n, x, y, 150, KH, "退格", "", K_DEL);
        y += KH + GAP;
        x = 100;
        add_key(K, &n, x, y, 150, KH, "123", "", K_PAGE); x += 150 + g;
        add_key(K, &n, x, y, kw, KH, "@", "@", K_CHAR); x += kw + g;
        add_key(K, &n, x, y, kw, KH, ".", ".", K_CHAR); x += kw + g;
        add_key(K, &n, x, y, kw, KH, "_", "_", K_CHAR); x += kw + g;
        add_key(K, &n, x, y, kw, KH, "-", "-", K_CHAR); x += kw + g;
        add_key(K, &n, x, y, 300, KH, "空格", " ", K_SPACE);
    } else {
        const char *r1 = "1234567890";
        const char *r2 = "-_=+?~;:,.";
        const char *r3 = "!@#$%^&*()";
        const int kw = 95, g = 10;
        for (int i = 0; r1[i]; i++) {
            char lab[2] = { r1[i], 0 };
            add_key(K, &n, 20 + i * (kw + g), y, kw, KH, lab, lab, K_CHAR);
        }
        y += KH + GAP;
        for (int i = 0; r2[i]; i++) {
            char lab[2] = { r2[i], 0 };
            add_key(K, &n, 20 + i * (kw + g), y, kw, KH, lab, lab, K_CHAR);
        }
        y += KH + GAP;
        for (int i = 0; r3[i]; i++) {
            char lab[2] = { r3[i], 0 };
            add_key(K, &n, 20 + i * (kw + g), y, kw, KH, lab, lab, K_CHAR);
        }
        y += KH + GAP;
        int x = 40;
        add_key(K, &n, x, y, 150, KH, "字母", "", K_PAGE); x += 150 + g;
        add_key(K, &n, x, y, kw, KH, "'", "'", K_CHAR); x += kw + g;
        add_key(K, &n, x, y, kw, KH, "/", "/", K_CHAR); x += kw + g;
        add_key(K, &n, x, y, kw, KH, ",", ",", K_CHAR); x += kw + g;
        add_key(K, &n, x, y, kw, KH, ".", ".", K_CHAR); x += kw + g;
        add_key(K, &n, x, y, 260, KH, "空格", " ", K_SPACE); x += 260 + g;
        add_key(K, &n, x, y, 150, KH, "退格", "", K_DEL);
    }
    y += KH + GAP + 8;
    add_key(K, &n, 32, y, 320, 180, "取消", "", K_CANCEL);
    add_key(K, &n, W - 32 - 560, y, 560, 180, "连接", "", K_CONNECT);
    return n;
}

static void draw_main(void);
static void draw_pass(void);
static void draw_result(void);

static void draw_connecting(const char *ssid)
{
    clear_screen(C_BG);
    fill_rect(0, 0, W, 8, C_ACC);
    draw_text(32, 36, "正在连接", C_ACC, 2);
    char line[256];
    snprintf(line, sizeof line, "网络：%s", ssid);
    draw_text_fit(32, 130, line, C_FG, 1, W - 64);
    draw_text(32, 190, "正在关联并获取 IP，请稍候…", C_DIM, 1);
    draw_text(32, 240, "通常需要 5-20 秒。", C_DIM, 1);
}

static void draw_main(void)
{
    clear_screen(C_BG);
    fill_rect(0, 0, W, 8, C_ACC);
    draw_text(32, 36, "Wi-Fi 设置", C_ACC, 2);

    struct wpa_status st;
    get_status(&st);
    char line[256];
    if (!strcmp(st.state, "COMPLETED") && st.ssid[0]) {
        char ip[64];
        get_ip("wlan0", ip, sizeof ip);
        snprintf(line, sizeof line, "当前：%s   %s", st.ssid, ip[0] ? ip : "(无 IP)");
        draw_text_fit(32, 112, line, C_OK, 1, W - 64);
    } else {
        snprintf(line, sizeof line, "当前：未连接 (%s)", st.state[0] ? st.state : "?");
        draw_text_fit(32, 112, line, C_WARN, 1, W - 64);
    }
    fill_rect(32, 158, W - 64, 2, C_BAR);

    draw_button(32, 176, 260, 84, "重新扫描", C_KEY2, C_FG, 1);
    draw_button(W - 32 - 180, 176, 180, 84, "返回", C_KEY2, C_FG, 1);

    int y = LIST_Y;
    if (nnets < 0) {
        draw_text(48, y + 30, "正在扫描…", C_ACC, 1);
    } else if (nnets == 0) {
        draw_text(48, y + 30, "没找到网络，点「重新扫描」。", C_DIM, 1);
    } else {
        for (int i = 0; i < VIS; i++) {
            int idx = list_top + i;
            if (idx >= nnets) break;
            struct net *n = &nets[idx];
            fill_rect(24, y, W - 48, ROW_H - 8, (idx == nsel) ? C_BAR : C_KEY);
            if (idx == nsel) fill_rect(24, y, 8, ROW_H - 8, C_ACC);
            draw_text_fit(52, y + 26, n->ssid, C_FG, 1, W - 48 - 52 - 380);
            char right[64];
            snprintf(right, sizeof right, "%s  %d dBm", n->secure ? "加密" : "开放", n->sig);
            int rw = (int)strlen(right) * FONT_W;
            draw_text(W - 52 - rw, y + 26, right, n->secure ? C_DIM : C_OK, 1);
            y += ROW_H;
        }
    }

    draw_button(32, 1660, 240, 90, "上一页", C_KEY2, C_FG, 1);
    draw_button(W - 32 - 240, 1660, 240, 90, "下一页", C_KEY2, C_FG, 1);
    if (nnets > 0) {
        int last = list_top + VIS;
        if (last > nnets) last = nnets;
        snprintf(line, sizeof line, "%d-%d / %d", list_top + 1, last, nnets);
        draw_text_center(W / 2, 1688, line, C_DIM, 1);
    }
    draw_text(32, 1800, "点一个网络开始连接", C_DIM, 1);
}

static void draw_pass(void)
{
    clear_screen(C_BG);
    fill_rect(0, 0, W, 8, C_ACC);
    draw_text(32, 36, "Wi-Fi 密码", C_ACC, 2);
    char line[256];
    snprintf(line, sizeof line, "网络：%s", cur_ssid);
    draw_text_fit(32, 112, line, C_FG, 1, W - 64);

    fill_rect(32, 166, W - 64, 96, C_BAR);
    int len = (int)strlen(cur_pass);
    for (int i = 0; i < len && i < 62; i++)
        draw_char(52 + i * FONT_W, 198, '*', C_FG, 1);
    if (len < 62) fill_rect(52 + len * FONT_W, 194, 12, 40, C_ACC);

    draw_text_fit(32, 276, "WPA/WPA2 至少 8 位，输完点「连接」", C_DIM, 1, W - 64);

    Key keys[64];
    int nk = build_keys(keys);
    for (int i = 0; i < nk; i++) {
        Key *k = &keys[i];
        uint32_t bg = C_KEY, fg = C_FG;
        if (k->kind == K_CONNECT) { bg = C_OK; fg = C_BG; }
        else if (k->kind == K_CANCEL) { bg = C_BAR; }
        else if (k->kind != K_CHAR) { bg = C_KEY2; }
        fill_rect(k->x, k->y, k->w, k->h, bg);
        int scale = (k->label[0] && !k->label[1]) ? 2 : 1;   /* single ASCII char -> big */
        int tw = text_width(k->label, scale);
        int th = FONT_H * scale;
        draw_text(k->x + (k->w - tw) / 2, k->y + (k->h - th) / 2, k->label, fg, scale);
    }
}

static void draw_result(void)
{
    clear_screen(C_BG);
    fill_rect(0, 0, W, 8, C_ACC);
    draw_text(32, 36, result_ok ? "连接成功" : "连接失败", result_ok ? C_OK : C_ERR, 2);

    int y = 150;
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", result_msg);
    char *p = tmp;
    while (*p) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        draw_text_fit(32, y, p, result_ok ? C_FG : C_WARN, 1, W - 64);
        y += 48;
        if (!e) break;
        p = e + 1;
    }
    draw_button(W / 2 - 220, 1400, 440, 130, "好的", C_ACC, C_BG, 2);
}

static void do_connect_flow(void)
{
    screen = S_CONNECTING;
    draw_connecting(cur_ssid);
    char msg[512];
    int rc = connect_net(cur_ssid, cur_pass, msg, sizeof msg);
    result_ok = (rc == 0);
    snprintf(result_msg, sizeof result_msg, "%s", msg);
    screen = S_RESULT;
    draw_result();
}

static void start_scan(void)
{
    nnets = -1;
    list_top = 0;
    nsel = -1;
    draw_main();
    int n = do_scan(nets, 64);
    if (n < 0) n = 0;
    nnets = n;
    list_top = 0;
    nsel = (n > 0) ? 0 : -1;
    draw_main();
}

static void clamp_top(void)
{
    if (nnets <= 0) { list_top = 0; return; }
    if (list_top < 0) list_top = 0;
    int max = nnets - VIS;
    if (max < 0) max = 0;
    if (list_top > max) list_top = max;
}

static void main_tap(int x, int y)
{
    if (in_rect(x, y, 32, 176, 260, 84)) { start_scan(); return; }
    if (in_rect(x, y, W - 32 - 180, 176, 180, 84)) { g_stop = 1; return; }
    if (in_rect(x, y, 32, 1660, 240, 90)) {
        list_top -= VIS; clamp_top(); draw_main(); return;
    }
    if (in_rect(x, y, W - 32 - 240, 1660, 240, 90)) {
        list_top += VIS; clamp_top(); draw_main(); return;
    }
    if (nnets > 0 && y >= LIST_Y && y < LIST_Y + VIS * ROW_H) {
        int i = (y - LIST_Y) / ROW_H;
        int idx = list_top + i;
        if (idx < 0 || idx >= nnets) return;
        nsel = idx;
        snprintf(cur_ssid, sizeof cur_ssid, "%s", nets[idx].ssid);
        cur_pass[0] = 0;
        kb_page = 0;
        kb_shift = 0;
        if (nets[idx].secure) {
            screen = S_PASS;
            draw_pass();
        } else {
            do_connect_flow();
        }
    }
}

static void handle_key(Key *k)
{
    switch (k->kind) {
    case K_CHAR:
    case K_SPACE: {
        size_t l = strlen(cur_pass);
        if (l < 62) {
            cur_pass[l] = k->code[0];
            cur_pass[l + 1] = 0;
        }
        draw_pass();
        break;
    }
    case K_DEL: {
        size_t l = strlen(cur_pass);
        if (l > 0) { cur_pass[l - 1] = 0; draw_pass(); }
        break;
    }
    case K_SHIFT:
        kb_shift = !kb_shift;
        draw_pass();
        break;
    case K_PAGE:
        kb_page = kb_page ? 0 : 1;
        draw_pass();
        break;
    case K_CANCEL:
        screen = S_MAIN;
        draw_main();
        break;
    case K_CONNECT:
        do_connect_flow();
        break;
    }
}

static void pass_tap(int x, int y)
{
    Key keys[64];
    int nk = build_keys(keys);
    for (int i = 0; i < nk; i++) {
        Key *k = &keys[i];
        if (in_rect(x, y, k->x, k->y, k->w, k->h)) {
            handle_key(k);
            return;
        }
    }
}

static void result_tap(int x, int y)
{
    if (!in_rect(x, y, W / 2 - 220, 1400, 440, 130)) return;
    screen = S_MAIN;
    if (result_ok) start_scan();
    else draw_main();
}

static void handle_tap(int x, int y)
{
    switch (screen) {
    case S_MAIN: main_tap(x, y); break;
    case S_PASS: pass_tap(x, y); break;
    case S_RESULT: result_tap(x, y); break;
    default: break;
    }
}

static void handle_back(void)
{
    if (screen == S_MAIN) { g_stop = 1; return; }
    if (screen == S_PASS || screen == S_RESULT) {
        screen = S_MAIN;
        draw_main();
    }
}

/* ------------------------------------------------------------ touch input */
static int g_touching = 0, g_down_valid = 0, g_down_x = 0, g_down_y = 0, g_last_x = 0, g_last_y = 0;

static void touch_release(void)
{
    int x = g_last_x, y = g_last_y;
    int dx = g_down_valid ? g_down_x : x;
    int dy = g_down_valid ? g_down_y : y;
    g_down_valid = 0;
    if (abs(x - dx) > 80 || abs(y - dy) > 80) {
        /* swipe scroll on the main list */
        if (screen == S_MAIN && nnets > 0) {
            int d = y - dy;
            if (d < -80) list_top += VIS;
            else if (d > 80) list_top -= VIS;
            clamp_top();
            draw_main();
        }
        return;
    }
    handle_tap(x, y);
}

static void touch_event(const struct input_event *ev)
{
    if (ev->type == EV_ABS) {
        switch (ev->code) {
        case ABS_X:
        case ABS_MT_POSITION_X: g_last_x = ev->value; break;
        case ABS_Y:
        case ABS_MT_POSITION_Y: g_last_y = ev->value; break;
        case ABS_MT_TRACKING_ID:
            if (ev->value >= 0) {
                if (!g_touching) { g_touching = 1; g_down_valid = 0; }
            } else if (g_touching) {
                g_touching = 0;
                touch_release();
            }
            break;
        }
    } else if (ev->type == EV_KEY && ev->code == BTN_TOUCH) {
        if (ev->value == 1) {
            if (!g_touching) { g_touching = 1; g_down_valid = 0; }
        } else if (ev->value == 0 && g_touching) {
            g_touching = 0;
            touch_release();
        }
    } else if (ev->type == EV_SYN) {
        if (g_touching && !g_down_valid) {
            g_down_x = g_last_x;
            g_down_y = g_last_y;
            g_down_valid = 1;
        }
    }
}

/* returns 1 if the caller should toggle blanking (power key) */
static int key_event(const struct input_event *ev)
{
    if (ev->type == EV_KEY && ev->value == 1) {
        if (ev->code == KEY_POWER) return 1;
        if (!g_blanked &&
            (ev->code == KEY_BACK || ev->code == KEY_HOMEPAGE || ev->code == KEY_APPSELECT))
            handle_back();
    }
    return 0;
}

int main(void)
{
    if (fb_open() < 0) return 1;
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    /* tell fbscreen we own the panel */
    int lf = open(LOCK_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (lf >= 0) {
        char b[32];
        int l = snprintf(b, sizeof b, "%d\n", (int)getpid());
        if (write(lf, b, l) < 0) { /* ignore */ }
        close(lf);
    }
    g_blanked = 0;
    do_unblank();

    int touch_fd = open(TOUCH_EVENT, O_RDONLY | O_NONBLOCK);
    if (touch_fd < 0) fprintf(stderr, "wifigui: open %s: %s\n", TOUCH_EVENT, strerror(errno));
    int key_fds[2], nkf = 0;
    int f = open(KPD_EVENT, O_RDONLY | O_NONBLOCK);
    if (f >= 0) key_fds[nkf++] = f;
    f = open(KPD_EVENT2, O_RDONLY | O_NONBLOCK);
    if (f >= 0) key_fds[nkf++] = f;

    g_last_act_ms = now_ms();
    draw_main();
    start_scan();

    while (!g_stop) {
        struct pollfd pfd[4];
        int nf = 0;
        int idx_touch = -1, idx_key[2] = { -1, -1 };
        if (touch_fd >= 0) { idx_touch = nf; pfd[nf].fd = touch_fd; pfd[nf].events = POLLIN; pfd[nf].revents = 0; nf++; }
        for (int i = 0; i < nkf; i++) { idx_key[i] = nf; pfd[nf].fd = key_fds[i]; pfd[nf].events = POLLIN; pfd[nf].revents = 0; nf++; }

        int pr = poll(pfd, nf, 500);
        int had_input = 0, toggled = 0;
        if (pr > 0) {
            if (idx_touch >= 0 && (pfd[idx_touch].revents & POLLIN)) {
                struct input_event ev;
                while (read(touch_fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                    had_input = 1;
                    if (g_blanked) continue;   /* wake only: swallow this touch */
                    touch_event(&ev);
                }
            }
            for (int i = 0; i < nkf; i++) {
                if (idx_key[i] >= 0 && (pfd[idx_key[i]].revents & POLLIN)) {
                    struct input_event ev;
                    while (read(key_fds[i], &ev, sizeof ev) == (ssize_t)sizeof ev) {
                        /* only a press counts as input: a release arriving in
                         * a later poll must not undo the power-key blank */
                        if (ev.type == EV_KEY && ev.value == 1) had_input = 1;
                        if (key_event(&ev)) toggled = 1;   /* power key */
                    }
                }
            }
        }
        if (toggled) {
            /* power key flips the panel; do not let the wake-up path undo it */
            if (g_blanked) { g_blanked = 0; do_unblank(); }
            else { do_blank(); g_blanked = 1; }
            g_last_act_ms = now_ms();
        } else if (had_input) {
            if (g_blanked) {
                g_blanked = 0;
                do_unblank();
                /* repaint whatever screen we are on */
                switch (screen) {
                case S_MAIN: draw_main(); break;
                case S_PASS: draw_pass(); break;
                case S_RESULT: draw_result(); break;
                default: break;
                }
            }
            g_last_act_ms = now_ms();
        }
        if (!g_blanked && IDLE_BLANK > 0 && !g_touching &&
            now_ms() - g_last_act_ms >= (long long)IDLE_BLANK * 1000) {
            do_blank();
            g_blanked = 1;
        }
    }

    unlink(LOCK_PATH);
    if (g_blanked) do_unblank();
    return 0;
}
