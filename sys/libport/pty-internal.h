#pragma once
#include <aether/stream.h>
#include <poll.h>
#include <pty.h>

_Static_assert(sizeof(struct termios) ==
                       sizeof(((struct aether_pty *)0)->mode) &&
                   sizeof(struct winsize) ==
                       sizeof(((struct aether_pty *)0)->size) &&
                   OPOST == AETHER_PTY_OPOST && ONLCR == AETHER_PTY_ONLCR,
               "port terminal settings must match the native PTY layout");

void port_pty_init(struct aether_pty *pty, const struct termios *attrs,
                   const struct winsize *size);
int port_pty_configure(struct aether_pty *pty, int action,
                       const struct termios *attrs);
void port_pty_arm(struct aether_pty *pty, bool master, size_t length,
                  struct pollfd *fd, struct aether_futex_wait *words);
ssize_t port_pty_transfer(struct aether_pty *pty, bool master, size_t length,
                          void *data, size_t bytes, bool writing, int flags);
