#ifndef AETHER_TTY_H
#define AETHER_TTY_H

#include <aether/libdevice.h>
#include <stdatomic.h>

#define TTY_PROTOCOL UINT32_C(0x54545901)
#define TTY_INPUT 1U
#define TTY_OUTPUT 2U
#define TTY_SETTINGS 4U
#define TTY_EVENTS 8U

struct tty_events {
    _Atomic uint32_t interrupt;
};

#define TTY_CANONICAL 1U
#define TTY_ECHO 2U
#define TTY_CRLF 4U
#define TTY_SIGNALS 8U
#define TTY_ICRNL 16U
#define TTY_FOCUS_HIDDEN 1U
#define TTY_DEFAULT                                                            \
    (TTY_CANONICAL | TTY_ECHO | TTY_CRLF | TTY_SIGNALS | TTY_ICRNL)

enum tty_method {
    /* Returns mode, columns, rows. */
    TTY_DESCRIBE = DEVICE_FIRST_METHOD,
    TTY_CONFIGURE,
    /* Request one line in canonical mode or one burst in raw mode.
     * The input lane carries ^D for EOF and ^C for interruption. */
    TTY_FOCUS,
    /* Commit all output published before this call. */
    TTY_FLUSH,
    /* Cancel this session's outstanding input request. */
    TTY_RELEASE,
    /* A foreground command may never read stdin. During its lifetime route
     * interrupts to the waiting session's event window without taking focus. */
    TTY_WATCH,
    TTY_SET_OWNER
};

/* Backends speak the same bulk protocol but do no line editing. */
#define CONSOLE_PROTOCOL UINT32_C(0x434f0002)
enum console_method { CONSOLE_GEOMETRY = DEVICE_FIRST_METHOD };
#endif
