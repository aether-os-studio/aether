#pragma once
#include <sys/ioccom.h>
struct winsize {
    unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel;
};
#define TIOCGWINSZ 1
#define TIOCSWINSZ 2
#define TIOCSCTTY 3
#define TIOCGPTPEER 4
#define FIONREAD 0x541B
int ioctl(int, unsigned long, ...);
