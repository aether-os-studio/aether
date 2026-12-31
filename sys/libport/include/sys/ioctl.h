#pragma once
#include <sys/ioccom.h>
struct winsize {
    unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel;
};
#define TIOCGWINSZ 1
#define TIOCSWINSZ 2
int ioctl(int, unsigned long, ...);
