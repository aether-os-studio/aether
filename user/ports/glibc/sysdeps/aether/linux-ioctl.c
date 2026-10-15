#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>

#include "aether-posix.h"
#include "aether-linux-syscall.h"

/* The Linux ioctl ABI has 19 control characters, while libc's termios has
   32 plus speed fields. Passing the raw caller's buffer to libc would write
   past its end. TCGETS2 remains ENOTTY, allowing callers to use TCGETS. */
struct linux_termios {
    uint32_t input, output, control, local;
    uint8_t line, characters[19];
};

long __aether_linux_ioctl(int descriptor, unsigned long request,
                          void *argument) {
    if (request != TCGETS && request != TCSETS && request != TCSETSW &&
        request != TCSETSF)
        return ioctl(descriptor, request, argument);
    if (argument == NULL)
        return __aether_finish(EFAULT);
    struct termios value = {0};
    struct linux_termios *raw = argument;
    if (request != TCGETS) {
        value.c_iflag = raw->input;
        value.c_oflag = raw->output;
        value.c_cflag = raw->control;
        value.c_lflag = raw->local;
        value.c_line = raw->line;
        memcpy(value.c_cc, raw->characters, sizeof(raw->characters));
    }
    int result = ioctl(descriptor, request, &value);
    if (result == 0 && request == TCGETS) {
        *raw = (struct linux_termios){.input = value.c_iflag,
                                      .output = value.c_oflag,
                                      .control = value.c_cflag,
                                      .local = value.c_lflag,
                                      .line = value.c_line};
        memcpy(raw->characters, value.c_cc, sizeof(raw->characters));
    }
    return result;
}
