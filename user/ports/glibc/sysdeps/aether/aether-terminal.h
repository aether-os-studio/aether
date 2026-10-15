/* The terminal, between the calls and the wire.

   `aether-terminal.c` keeps the two things every terminal entry point needs:
   the request that carries a `struct aether_terminal` and the translation
   between that block and a `struct termios`. What is here is the interface to
   them, and the two files that use it are `tcgetattr.c` and `tcsetattr.c`. */

#ifndef _AETHER_TERMINAL_H
#define _AETHER_TERMINAL_H 1

#include <stdint.h>
#include <termios.h>

#include <aether/posix.h>
#include <aether/terminal.h>

/* One `AETHER_POSIX_PTY_TERMINAL` request: the block is the question and the
   answer both. Zero on success, or an errno code -- `ENOTTY` for a descriptor
   the server does not answer a terminal for. */
int __aether_terminal_block(int descriptor,
                            struct aether_terminal *block) attribute_hidden;

/* One `AETHER_POSIX_TERMINAL` request: the foreground group, the session, or
   a change to the first. `answer` receives what the request answers with,
   which is a process group for the two questions. */
int __aether_terminal_group(int descriptor, uint64_t operation, uint32_t group,
                            uint32_t *answer) attribute_hidden;

/* The block as a `struct termios`. Anything the terminal has no meaning for
   arrives as its own name's default, and a bit the wire does not know is a
   server this port cannot read: `EPROTO`. */
int __aether_terminal_from_block(const struct aether_terminal *block,
                                 struct termios *attributes) attribute_hidden;

/* The other direction, with the action the setting carries. A bit of the
   caller's that the terminal cannot hold is `ENOTSUP`, and nothing is set. */
int __aether_terminal_to_block(const struct termios *attributes,
                               uint32_t action,
                               struct aether_terminal *block) attribute_hidden;

#endif /* _AETHER_TERMINAL_H */
