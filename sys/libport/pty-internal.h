#pragma once
#include <aether/lock.h>
#include <aether/tty.h>
#include <poll.h>
#include <pty.h>

struct pty_queue {
    size_t head, length, ready;
};

/* Offsets are relative to the mapping, which can move on dup or exec. */
struct port_pty {
    struct ulock lock;
    _Atomic uint32_t master_closed, slave_closed, changed;
    struct tty_events events;
    struct termios attrs;
    struct winsize size;
    bool stopped, resized;
    struct pty_queue input, output;
    uint16_t data[];
};

void port_pty_init(struct port_pty *pty, const struct termios *attrs,
                   const struct winsize *size);
int port_pty_configure(struct port_pty *pty, int action,
                       const struct termios *attrs);
void port_pty_arm(struct port_pty *pty, bool master, size_t length,
                  struct pollfd *fd, struct aether_futex_wait *words);
ssize_t port_pty_transfer(struct port_pty *pty, bool master, size_t length,
                          void *data, size_t bytes, bool writing, int flags);
