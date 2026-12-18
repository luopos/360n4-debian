// evtap.c - inject synthetic input events into evdev devices (test helper).
// usage: evtap X Y [device]          synthetic tap (default /dev/input/event22)
//        evtap key [code] [device]   key press+release (default KEY_POWER=116, /dev/input/event2)
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void emit(int fd, int type, int code, int value)
{
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = type; ev.code = code; ev.value = value;
    if (write(fd, &ev, sizeof ev) != (ssize_t)sizeof ev) perror("write");
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: evtap X Y [device] | evtap key [code] [device]\n");
        return 2;
    }
    if (!strcmp(argv[1], "key")) {
        int code = (argc > 2) ? atoi(argv[2]) : KEY_POWER;
        const char *dev = (argc > 3) ? argv[3] : "/dev/input/event2";
        int fd = open(dev, O_RDWR);
        if (fd < 0) { perror("open"); return 1; }
        emit(fd, EV_KEY, code, 1);
        emit(fd, EV_SYN, SYN_REPORT, 0);
        usleep(80000);
        emit(fd, EV_KEY, code, 0);
        emit(fd, EV_SYN, SYN_REPORT, 0);
        close(fd);
        return 0;
    }
    int x = atoi(argv[1]), y = atoi(argv[2]);
    /* The input core drops ABS events whose value did not change, so an
     * identical repeat tap would deliver no POSITION event at all.  Add a
     * tiny per-invocation jitter (a real finger never lands twice on the
     * exact same pixel). */
    {
        unsigned int j = (unsigned int)getpid() * 2654435761u;
        x += (int)(j % 7) - 3;
        y += (int)((j >> 8) % 7) - 3;
    }
    const char *dev = (argc > 3) ? argv[3] : "/dev/input/event22";
    int fd = open(dev, O_RDWR);
    if (fd < 0) { perror("open"); return 1; }
    emit(fd, EV_ABS, ABS_MT_SLOT, 0);
    emit(fd, EV_ABS, ABS_MT_TRACKING_ID, 1);
    emit(fd, EV_ABS, ABS_MT_POSITION_X, x);
    emit(fd, EV_ABS, ABS_MT_POSITION_Y, y);
    emit(fd, EV_ABS, ABS_X, x);
    emit(fd, EV_ABS, ABS_Y, y);
    emit(fd, EV_KEY, BTN_TOUCH, 1);
    emit(fd, EV_SYN, SYN_REPORT, 0);
    usleep(60000);
    emit(fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
    emit(fd, EV_KEY, BTN_TOUCH, 0);
    emit(fd, EV_SYN, SYN_REPORT, 0);
    close(fd);
    return 0;
}
