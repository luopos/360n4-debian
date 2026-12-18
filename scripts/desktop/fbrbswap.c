// fbrbswap.c - swap red/blue offsets in /dev/fb0 var info so Xorg fbdev
// matches the mtkfb hardware byte order (hardware is BGRA, var claims RGBX).
// usage: fbrbswap swap | restore | show
#include <stdio.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <unistd.h>
int main(int argc, char **argv) {
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) { perror("open /dev/fb0"); return 1; }
    struct fb_var_screeninfo v;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &v) < 0) { perror("FBIOGET_VSCREENINFO"); return 1; }
    printf("current: red.off=%u blue.off=%u bpp=%u\n", v.red.offset, v.blue.offset, v.bits_per_pixel);
    if (argc > 1 && !strcmp(argv[1], "swap")) {
        if (v.red.offset == 0 && v.blue.offset == 16) {
            v.red.offset = 16; v.blue.offset = 0;
            v.activate = FB_ACTIVATE_NOW;
            if (ioctl(fd, FBIOPUT_VSCREENINFO, &v) < 0) { perror("FBIOPUT_VSCREENINFO"); close(fd); return 2; }
            struct fb_var_screeninfo v2;
            ioctl(fd, FBIOGET_VSCREENINFO, &v2);
            printf("after swap: red.off=%u blue.off=%u %s\n", v2.red.offset, v2.blue.offset,
                   (v2.red.offset==16 && v2.blue.offset==0) ? "OK" : "REJECTED");
        } else printf("already swapped or unusual\n");
    } else if (argc > 1 && !strcmp(argv[1], "restore")) {
        if (v.red.offset == 16 && v.blue.offset == 0) {
            v.red.offset = 0; v.blue.offset = 16; v.activate = FB_ACTIVATE_NOW;
            if (ioctl(fd, FBIOPUT_VSCREENINFO, &v) < 0) { perror("FBIOPUT_VSCREENINFO"); close(fd); return 2; }
            printf("restored\n");
        } else printf("already normal\n");
    }
    close(fd); return 0;
}
