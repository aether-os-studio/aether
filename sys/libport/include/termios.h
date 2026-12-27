#pragma once
#include <sys/types.h>
typedef uint32_t tcflag_t;
typedef uint8_t cc_t;
enum { VINTR, VEOF, VERASE, VKILL, VMIN, VTIME, NCCS };
struct termios {
    tcflag_t c_iflag, c_oflag, c_cflag, c_lflag;
    cc_t c_cc[NCCS];
};

#define ICRNL 1U
#define INLCR 2U
#define ISTRIP 4U
#define OPOST 1U
#define ONLCR 2U
#define CS8 1U
#define PARENB 2U
#define ECHO 1U
#define ICANON 2U
#define ISIG 4U
#define ECHOK 8U
#define ECHONL 16U
#define IEXTEN 32U
#define TCSANOW 0
#define TCSADRAIN 1
#define TCSAFLUSH 2
int tcgetattr(int, struct termios *);
int tcsetattr(int, int, const struct termios *);
