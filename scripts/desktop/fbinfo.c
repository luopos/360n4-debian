#include <stdio.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <unistd.h>
int main(void){
    int fd=open("/dev/fb0",O_RDONLY);
    if(fd<0){perror("open");return 1;}
    struct fb_var_screeninfo v; struct fb_fix_screeninfo f;
    if(ioctl(fd,FBIOGET_VSCREENINFO,&v)<0){perror("var");return 1;}
    ioctl(fd,FBIOGET_FSCREENINFO,&f);
    printf("xres=%u yres=%u xres_v=%u yres_v=%u bpp=%u stride=%u rotate=%u\n", v.xres,v.yres,v.xres_virtual,v.yres_virtual,v.bits_per_pixel,f.line_length,v.rotate);
    printf("red  off=%u len=%u msb=%u\n", v.red.offset,v.red.length,v.red.msb_right);
    printf("green off=%u len=%u\n", v.green.offset,v.green.length);
    printf("blue off=%u len=%u\n", v.blue.offset,v.blue.length);
    printf("transp off=%u len=%u\n", v.transp.offset,v.transp.length);
    close(fd);return 0;
}
