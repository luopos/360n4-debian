// wmtsafe.c - single-ioctl, read-only probe of /dev/wmtdetect.
//
// Usage: wmtsafe <hex-request> [argmode]
//   argmode: null (default) | int:<hex> | ptr
//
// One ioctl per process, so a crash cannot be attributed to the wrong request
// and cannot leave the fd in a bad state for the next probe.
//
// Build: zig cc -target aarch64-linux-musl -static -Os -s -o wmtsafe wmtsafe.c
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <hex-req> [null|int:HEX|ptr]\n", argv[0]);
        return 2;
    }
    unsigned long req = strtoul(argv[1], NULL, 16);
    const char *mode = (argc > 2) ? argv[2] : "null";

    int buf = 0;
    void *arg = NULL;
    if (!strncmp(mode, "int:", 4)) {
        buf = (int)strtoul(mode + 4, NULL, 16);
        arg = (void *)(long)buf;      /* value passed in the register */
    } else if (!strcmp(mode, "ptr")) {
        arg = &buf;                    /* pointer to 4-byte storage */
    }

    int fd = open("/dev/wmtdetect", O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open: %s\n", strerror(errno));
        return 1;
    }

    errno = 0;
    long r = ioctl(fd, req, arg);
    int e = errno;
    printf("req=0x%08lx mode=%-10s ret=%ld errno=%d%s buf=0x%x\n",
           req, mode, r, e, e ? strerror(e) : "", buf);
    close(fd);
    return 0;
}
