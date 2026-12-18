// wmt_resp.c - minimal userspace responder for MTK /dev/stpwmt (WMT/STP).
//
// Replaces the stock 6620_launcher service for the 360 N4 (MT6797M) Debian
// bring-up: performs the launcher startup ioctl sequence, then poll()/read()s
// commands from the WMT kernel driver and answers "ok" (exact 2 bytes, no
// newline: WMT_write does strncasecmp(buf, "ok", 0xff) against "ok\0").
//
// For "srh_patch" it reproduces the stock launcher handler (0x3d60 in
// build/6620_launcher, cross-checked against WMT_unlocked_ioctl in the kernel):
//   chipid  = ioctl(fd, 0x8004a00c, 0)   (arg0 -> wmt_lib_get_icinfo(0))
//   fwver   = ioctl(fd, 0x8004a00c, 2)   (arg2 -> wmt_lib_get_icinfo(3))
//   scan <dir> for files whose name starts with "<prefix>_patch"
//   read file[0x16] (high byte) and file[0x17] (low byte) as big-endian patchVer
//   match if ((patchVer ^ fwver) & 0xff) == 0
//   read 4 bytes patch info at file[0x18]: info[0] high nibble = patch count,
//   low nibble = 1-based index (gdwonseq)
//   first match: ioctl(fd, 0x4004a00e, count)
//   each match:  ioctl(fd, 0x4008a00f, &0x108-byte patch_info)
//   then always write(fd, "ok", 2)
//
// ioctl map (kernel WMT_unlocked_ioctl):
//   0x4008a004  set patch name (0xff bytes from user; launcher passes zeroed .bss)
//   0x4004a005  set hif (launcher arg = (stpmode & 0xf) | 0x20, stpmode=3 -> 0x23)
//   0x4004a00d  set stp_wmt_last_close (0)
//   0x4004a007  func_on(9) if arg&1 else func_off(9); 0 = ok, -0xe = fail
//   0x8004a00c  icinfo query (arg 0/1 chipid, arg 2 fwVersion)
//   0x4004a00e  patch count (1..10), kernel kmallocs count*0x108
//   0x4008a00f  patch info, 0x108 bytes; slot = (index-1)*0x108 (1-based!)
//   0x8004a01c  not implemented in this kernel -> returns -EINVAL (non-zero)
//
// Notes / deviations from the stock launcher (all logged to stderr):
//   * Power-on (0x4004a007 arg 1) is done in a forked helper, like the
//     launcher's power-on thread. It must NOT run inline before the poll
//     loop: func_on(9) can synchronously enter mtk_wcn_soc_sw_init ->
//     wmt_ctrl_patch_search -> wmt_ctrl_ul_cmd("srh_patch") and block for up
//     to 2s waiting for a userspace "ok". --no-poweron disables the helper.
//   * The kernel's 0x4008a00f handler does NOT bounds-check the index. We
//     refuse to submit an index outside 1..count (index 0 would write at
//     base-0x108 and corrupt the heap).
//
// Build:
//   zig cc -target aarch64-linux-musl -static -Os -s -o wmt_resp wmt_resp.c
//   gzip -9 -k -f wmt_resp
//
// Usage: wmt_resp [--no-poweron] [-p|--dir <firmware_dir>]
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEV_NODE         "/dev/stpwmt"
#define DEFAULT_FW_DIR   "/system/etc/firmware/"

#define IO_PATCH_NAME    0x4008a004UL
#define IO_HIF_SET       0x4004a005UL
#define IO_POWER_ON      0x4004a007UL
#define IO_LAST_CLOSE    0x4004a00dUL
#define IO_ICINFO        0x8004a00cUL
#define IO_PATCH_COUNT   0x4004a00eUL
#define IO_PATCH_INFO    0x4008a00fUL
#define IO_UNDOC_1C      0x8004a01cUL

#define HIF_ARG          0x23UL
#define PATCH_INFO_SIZE  0x108
#define NAME_LEN         0xff
#define MAX_PATCHES      10
#define POWERON_RETRIES  20

struct patch_info {
    int32_t seq;             /* offset 0x000: 1-based slot index (gdwonseq) */
    uint8_t addr[4];         /* offset 0x004: patch info, low byte forced 0 */
    char    name[NAME_LEN];  /* offset 0x008: full path, strncpy'd */
    uint8_t pad;             /* offset 0x107: forced 0 */
} __attribute__((packed));
_Static_assert(sizeof(struct patch_info) == PATCH_INFO_SIZE,
               "patch_info must be 0x108 bytes");

static void dbg(const char *fmt, ...)
{
    va_list ap;
    fputs("[wmt_resp] ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static long xioctl(int fd, unsigned long req, unsigned long arg, const char *what)
{
    long r;
    int e;

    errno = 0;
    r = ioctl(fd, req, arg);
    e = errno;
    if (e)
        dbg("ioctl %-18s req=0x%08lx arg=0x%lx -> ret=%ld errno=%d (%s)",
            what, req, arg, r, e, strerror(e));
    else
        dbg("ioctl %-18s req=0x%08lx arg=0x%lx -> ret=%ld (0x%lx)",
            what, req, arg, r, (unsigned long)r);
    return r;
}

/* Stock launcher power-on thread (0x3608): try func_on(9); on failure call
 * func_off(9), wait 1s, retry, up to 20 attempts. Runs in a forked child so
 * the parent can keep serving "srh_patch" on the same /dev/stpwmt fd. */
static void poweron_helper(int fd)
{
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() == 1)
        _exit(1);

    for (int attempt = 1; attempt <= POWERON_RETRIES; attempt++) {
        long r = xioctl(fd, IO_POWER_ON, 1, "POWER_ON(1)");
        if (r == 0) {
            dbg("power-on succeeded on attempt %d/%d", attempt, POWERON_RETRIES);
            _exit(0);
        }
        xioctl(fd, IO_POWER_ON, 0, "POWER_ON(0)");
        dbg("power-on attempt %d/%d failed, retrying in 1s", attempt, POWERON_RETRIES);
        usleep(1000000);
    }
    dbg("power-on giving up after %d attempts", POWERON_RETRIES);
    _exit(1);
}

static void handle_srh_patch(int fd, const char *dir)
{
    long r;
    unsigned raw_chip, chip;
    const char *conv = NULL;
    const char *prefix = NULL;
    char model[16];
    char path[512];
    DIR *d;
    struct dirent *de;
    int first_match = 1;
    int gpatchnum = -1;
    int count_ok = 0;
    int matched = 0, submitted = 0, skipped = 0;
    size_t plen;

    /* chipid: arg 0 -> wmt_lib_get_icinfo(0) -> chipid field */
    r = xioctl(fd, IO_ICINFO, 0, "ICINFO(chipid)");
    if (r < 0) {
        dbg("ICINFO(chipid) failed; skipping patch search");
        return;
    }
    raw_chip = (unsigned)r;
    if ((raw_chip & ~2u) == 0x335u) {
        chip = 0x6735; conv = "denali";
    } else if (raw_chip == 0x321u) {
        chip = 0x6735; conv = "denali";
    } else if (raw_chip == 0x326u) {
        chip = 0x6755; conv = "jade";
    } else if (raw_chip == 0x279u) {
        chip = 0x6797; conv = "everest";
    } else {
        chip = raw_chip;
    }
    if (conv)
        dbg("chipid raw=0x%04x -> %s convert -> 0x%04x", raw_chip, conv, chip);
    else
        dbg("chipid=0x%04x (no conversion)", raw_chip);

    snprintf(model, sizeof(model), "mt%04x", chip);
    if (chip == 0x6797u) {
        prefix = "ROMv3_patch";
    } else if (chip == 0x8127u || chip == 0x6571u) {
        prefix = "ROMv2_patch";
    } else if (chip == 0x6755u || chip == 0x6752u || chip == 0x6735u ||
               chip == 0x8163u || chip == 0x6580u) {
        prefix = "ROMv2_lm_patch";
    } else if (chip == 0x6620u || chip == 0x6628u || chip == 0x6630u ||
               chip == 0x6572u || chip == 0x6582u || chip == 0x6592u) {
        prefix = "ROMv1_patch";
    }
    if (!prefix) {
        dbg("model %s not in launcher table; skipping patch search", model);
        return;
    }

    /* fwVersion: arg 2 -> kernel routes to wmt_lib_get_icinfo(3) */
    r = xioctl(fd, IO_ICINFO, 2, "ICINFO(fwver)");
    unsigned fwver = (unsigned)r & 0xffffu;
    dbg("model=%s prefix=\"%s\" fwVersion=0x%04x (low byte 0x%02x)",
        model, prefix, fwver, fwver & 0xffu);

    d = opendir(dir);
    if (!d) {
        dbg("opendir(\"%s\") failed: %s", dir, strerror(errno));
        return;
    }

    plen = strlen(prefix);
    while ((de = readdir(d)) != NULL) {
        size_t dl, nl;
        int pfd;
        uint8_t pv[2];
        uint8_t info[4];
        ssize_t n1, n2, n3;
        unsigned patchver;
        int seq;
        struct patch_info pi;

        if (strncmp(de->d_name, prefix, plen) != 0)
            continue;
        dbg("candidate: %s", de->d_name);

        /* launcher builds dir + "/" + d_name (dir keeps its trailing slash) */
        dl = strlen(dir);
        nl = strlen(de->d_name);
        if (dl + 1 + nl + 1 > sizeof(path)) {
            dbg("  path too long, skip");
            skipped++;
            continue;
        }
        memcpy(path, dir, dl);
        path[dl] = '/';
        memcpy(path + dl + 1, de->d_name, nl + 1);
        dbg("  path: %s", path);

        pfd = open(path, O_RDONLY);
        if (pfd < 0) {
            dbg("  open patch file failed: %s", strerror(errno));
            skipped++;
            continue;
        }

        if (lseek(pfd, 0x16, SEEK_SET) == (off_t)-1) {
            dbg("  lseek(0x16) failed: %s", strerror(errno));
            close(pfd);
            skipped++;
            continue;
        }

        /* launcher reads file[0x16] into buf[1] then file[0x17] into buf[0],
         * and loads the little-endian u32: patchVer = file[0x17] | file[0x16]<<8 */
        pv[0] = 0;
        pv[1] = 0;
        n1 = read(pfd, &pv[1], 1);
        if (n1 != 1) {
            dbg("  read patchVer1 (file[0x16]) failed: ret=%zd errno=%d (%s)",
                n1, errno, strerror(errno));
            close(pfd);
            skipped++;
            continue;
        }
        n2 = read(pfd, &pv[0], 1);
        if (n2 != 1) {
            dbg("  read patchVer0 (file[0x17]) failed: ret=%zd errno=%d (%s)",
                n2, errno, strerror(errno));
            close(pfd);
            skipped++;
            continue;
        }
        patchver = (unsigned)pv[0] | ((unsigned)pv[1] << 8);
        dbg("  fw Ver in patch: 0x%04x (file[0x16]=0x%02x file[0x17]=0x%02x)",
            patchver, pv[1], pv[0]);

        if (((patchver ^ fwver) & 0xffu) != 0) {
            dbg("  patchVer mismatch: (0x%04x ^ 0x%04x) & 0xff = 0x%02x != 0",
                patchver, fwver, (patchver ^ fwver) & 0xffu);
            close(pfd);
            continue;
        }

        memset(info, 0, sizeof(info));
        n3 = read(pfd, info, 4);
        close(pfd);
        if (n3 != 4) {
            dbg("  read patchInfo failed: ret=%zd errno=%d (%s)",
                n3, errno, strerror(errno));
            skipped++;
            continue;
        }

        matched++;
        dbg("  MATCH: read patch info:0x%02x,0x%02x,0x%02x,0x%02x",
            info[0], info[1], info[2], info[3]);

        if (first_match) {
            long cr;
            first_match = 0;
            gpatchnum = (info[0] >> 4) & 0xf;
            dbg("  gpatchnum = [%d]", gpatchnum);
            cr = xioctl(fd, IO_PATCH_COUNT, (unsigned long)gpatchnum,
                        "PATCH_COUNT");
            if (cr == 0 && gpatchnum >= 1 && gpatchnum <= MAX_PATCHES)
                count_ok = 1;
            else
                dbg("  ERROR: PATCH_COUNT failed or count=%d invalid (1..%d); "
                    "no patch info will be submitted",
                    gpatchnum, MAX_PATCHES);
        }

        seq = info[0] & 0xf;
        dbg("  gdwonseq = [%d]", seq);
        if (!count_ok) {
            dbg("  skip PATCH_INFO: kernel patch buffer is not set up");
            skipped++;
            continue;
        }
        if (seq < 1 || seq > gpatchnum) {
            dbg("  ERROR: index %d outside 1..%d; refusing PATCH_INFO "
                "(kernel does no bounds check)", seq, gpatchnum);
            skipped++;
            continue;
        }

        memset(&pi, 0, sizeof(pi));
        pi.seq = seq;
        pi.addr[0] = 0; /* launcher forces the low byte of the info dword to 0 */
        pi.addr[1] = info[1];
        pi.addr[2] = info[2];
        pi.addr[3] = info[3];
        strncpy(pi.name, path, sizeof(pi.name));
        pi.pad = 0;

        dbg("  PATCH_INFO: index=%d addr={0x%02x,0x%02x,0x%02x,0x%02x} "
            "slot_off=0x%x name=\"%s\"",
            pi.seq, pi.addr[0], pi.addr[1], pi.addr[2], pi.addr[3],
            (pi.seq - 1) * PATCH_INFO_SIZE, pi.name);
        xioctl(fd, IO_PATCH_INFO, (unsigned long)(uintptr_t)&pi, "PATCH_INFO");
        submitted++;
    }
    closedir(d);

    dbg("patch search done: matched=%d submitted=%d skipped=%d gpatchnum=%d",
        matched, submitted, skipped, gpatchnum);
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--no-poweron] [-p|--dir <firmware_dir>]\n"
            "  responds to /dev/stpwmt commands (\"srh_patch\" -> ROMv*_patch search + patch info)\n"
            "  default firmware_dir: %s\n"
            "  power-on helper (forked, ioctl 0x4004a007 arg 1): on by default\n",
            argv0, DEFAULT_FW_DIR);
}

int main(int argc, char **argv)
{
    const char *dir = DEFAULT_FW_DIR;
    int do_poweron = 1;
    int fd;
    pid_t helper = -1;
    long r;

    setvbuf(stderr, NULL, _IONBF, 0);

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-poweron")) {
            do_poweron = 0;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "-p") || !strcmp(argv[i], "--dir")) {
            if (++i >= argc) {
                dbg("missing argument for %s", argv[i - 1]);
                return 2;
            }
            dir = argv[i];
        } else if (argv[i][0] == '-') {
            dbg("unknown option: %s", argv[i]);
            usage(argv[0]);
            return 2;
        } else {
            dir = argv[i];
        }
    }

    dbg("start: pid=%d dir=\"%s\" poweron_helper=%s",
        (int)getpid(), dir, do_poweron ? "on" : "off");

    fd = open(DEV_NODE, O_RDWR);
    if (fd < 0) {
        dbg("open %s failed: %s", DEV_NODE, strerror(errno));
        return 1;
    }
    dbg("open %s -> fd=%d", DEV_NODE, fd);

    /* --- launcher main (0x1e8c) startup sequence --- */
    {
        /* launcher passes a zeroed .bss buffer (0x18480), 0xff bytes */
        uint8_t namebuf[0x100];
        memset(namebuf, 0, sizeof(namebuf));
        xioctl(fd, IO_PATCH_NAME, (unsigned long)(uintptr_t)namebuf,
               "PATCH_NAME(zero)");
    }
    xioctl(fd, IO_HIF_SET, HIF_ARG, "HIF_SET");
    xioctl(fd, IO_LAST_CLOSE, 0, "LAST_CLOSE(0)");
    r = xioctl(fd, IO_UNDOC_1C, 0, "UNDOC_1C");
    if (r != 0)
        dbg("0x8004a01c returned non-zero (expected -EINVAL on this kernel); "
            "launcher would start its power-on thread now");

    if (do_poweron) {
        helper = fork();
        if (helper == 0)
            poweron_helper(fd);
        if (helper < 0)
            dbg("fork for power-on helper failed: %s (main loop still answers "
                "srh_patch)", strerror(errno));
        else
            dbg("power-on helper forked, pid=%d", (int)helper);
    }

    /* --- poll/read/respond loop --- */
    for (;;) {
        struct pollfd pfd;
        int pr, pe;
        uint8_t cmdbuf[256];
        ssize_t n, wn;
        int re, we;

        if (helper > 0) {
            int st;
            if (waitpid(helper, &st, WNOHANG) == helper) {
                dbg("power-on helper exited (status=0x%x)", st);
                helper = -1;
            }
        }

        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        errno = 0;
        pr = poll(&pfd, 1, 1000);
        pe = errno;
        if (pr < 0) {
            if (pe == EINTR)
                continue;
            dbg("poll failed: errno=%d (%s)", pe, strerror(pe));
            usleep(100000);
            continue;
        }
        if (pr == 0)
            continue;
        if (!(pfd.revents & POLLIN)) {
            dbg("poll revents=0x%x without POLLIN", pfd.revents);
            usleep(50000);
            continue;
        }

        memset(cmdbuf, 0, sizeof(cmdbuf));
        errno = 0;
        n = read(fd, cmdbuf, 255);
        re = errno;
        if (n < 0) {
            if (re == EINTR)
                continue;
            dbg("read failed: ret=%zd errno=%d (%s)", n, re, strerror(re));
            usleep(100000);
            continue;
        }
        if (n == 0) {
            dbg("read returned 0 (no pending command)");
            continue;
        }
        cmdbuf[n < 255 ? n : 255] = '\0';
        dbg("cmd received (%zd bytes): \"%s\"", n, (char *)cmdbuf);

        if (strcmp((char *)cmdbuf, "srh_patch") == 0)
            handle_srh_patch(fd, dir);
        else
            dbg("unhandled command \"%s\" -> replying \"ok\" anyway",
                (char *)cmdbuf);

        /* WMT_write: strncasecmp(buf, "ok", 0xff) == 0 -> trigger_cmd_signal(0).
         * Must be exactly 2 bytes "ok" with no newline / NUL. */
        errno = 0;
        wn = write(fd, "ok", 2);
        we = errno;
        if (we)
            dbg("write(\"ok\",2) -> ret=%zd errno=%d (%s)", wn, we,
                strerror(we));
        else
            dbg("write(\"ok\",2) -> ret=%zd", wn);
        if (wn != 2)
            dbg("WARNING: write(\"ok\",2) returned %zd (expected 2); "
                "kernel waiter will time out", wn);
    }

    return 0;
}
