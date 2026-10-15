/* The terminal, between the calls and the wire.

   One request and two translations. The request is the one a pty end answers:
   `AETHER_POSIX_PTY_TERMINAL` in the request word of `AETHER_POSIX_FD_IOCTL`,
   carrying a `struct aether_terminal` that comes back written -- the same
   block the console's driver is given, and the reason the C library can hand
   a whole `struct termios` across in one round trip where Linux has a kernel
   that already holds it.

   The translations are the part that has to be right rather than merely work.
   The wire's flags are a small set of bits the server has behaviour for, and
   the server refuses a request carrying a bit outside that set -- so a flag
   this port accepted and dropped would be a flag a program set and never saw
   again. Each direction therefore ends in a check: a bit the wire does not
   have is `ENOTSUP` on the way out, and a bit this port does not know is
   `EPROTO` on the way in, which is a server and a library disagreeing about
   the block they share and not something to guess at.

   Two things in a `struct termios` are not on the wire at all. `c_cflag` is
   the line's own shape -- eight bits, no parity, receiver on -- and a pty has
   no wire to shape it: every end of a pair speaks in bytes, and the setting
   is fixed here as the one that describes that, so a program that asks sees
   the same answer a serial line set that way would give. `c_line` is the line
   discipline and there is one. A caller that wants either to be something
   else is asking for a terminal this system does not have, and `ENOTSUP` says
   so rather than a `tcsetattr` that returned success and changed nothing.

   The control characters are the third thing that can be refused. The wire
   carries twelve, in the order `enum aether_terminal_character` is in; a
   `struct termios` has thirty-two slots and a program may put a character in
   any of them. The ten that nothing reads are accepted while they are unset
   and refused the moment one of them is given a value, because a program that
   set `VSTART` and got on with its work would go on waiting for a character
   the terminal will never see. */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <aether/posix.h>
#include <aether/terminal.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-console.h"
#include "aether-terminal.h"
#include "signal-session.h"

struct flag_translation {
    tcflag_t native;
    uint32_t wire;
};

static const struct flag_translation input_flags[] = {
    {IGNCR, AETHER_TERMINAL_IGNCR}, {ICRNL, AETHER_TERMINAL_ICRNL},
    {INLCR, AETHER_TERMINAL_INLCR}, {ISTRIP, AETHER_TERMINAL_ISTRIP},
    {IXON, AETHER_TERMINAL_IXON},   {IXOFF, AETHER_TERMINAL_IXOFF}};

static const struct flag_translation output_flags[] = {
    {OPOST, AETHER_TERMINAL_OPOST}, {ONLCR, AETHER_TERMINAL_ONLCR}};

static const struct flag_translation local_flags[] = {
    {ICANON, AETHER_TERMINAL_ICANON}, {ECHO, AETHER_TERMINAL_ECHO},
    {ECHOE, AETHER_TERMINAL_ECHOE},   {ECHOK, AETHER_TERMINAL_ECHOK},
    {ECHONL, AETHER_TERMINAL_ECHONL}, {ISIG, AETHER_TERMINAL_ISIG},
    {NOFLSH, AETHER_TERMINAL_NOFLSH}, {TOSTOP, AETHER_TERMINAL_TOSTOP},
    {ECHOKE, AETHER_TERMINAL_ECHOKE}, {IEXTEN, AETHER_TERMINAL_IEXTEN}};

/* The twelve control characters in the order the wire is in, which is not the
   order the C library numbers them. The two are tied together here and by
   nothing else, so a character added to one is a character added to the
   other. The last three are the extended set the `IEXTEN` bit turns on. */
static const unsigned int characters[AETHER_TERMINAL_CC_COUNT] = {
    VEOF,  VERASE, VKILL, VEOL,    VMIN,   VTIME,
    VINTR, VQUIT,  VSUSP, VWERASE, VLNEXT, VDISCARD};

#define COUNT(table) (sizeof(table) / sizeof(table[0]))

static int encode(tcflag_t native, uint32_t *wire,
                  const struct flag_translation *table, size_t count) {
    *wire = 0;
    for (size_t index = 0; index < count; ++index) {
        if ((native & table[index].native) != 0)
            *wire |= table[index].wire;
        native &= ~table[index].native;
    }
    return native == 0 ? 0 : ENOTSUP;
}

static int decode(uint32_t wire, tcflag_t *native,
                  const struct flag_translation *table, size_t count) {
    *native = 0;
    for (size_t index = 0; index < count; ++index) {
        if ((wire & table[index].wire) != 0)
            *native |= table[index].native;
        wire &= ~table[index].wire;
    }
    return wire == 0 ? 0 : EPROTO;
}

/* The shape of the line, which is not on the wire and is not a choice. Eight
   bits, no parity, receiver on, no modem control -- the description of a pair
   of byte streams.

   The baud rate is deliberately not in here. It is the one part of a
   `struct termios` that this system's own header puts somewhere else: glibc's
   top-level `bits/termios-baud.h` gives `speed_t` the rate itself, so `B38400`
   is 38400 and not the four-bit code Linux packs into `c_cflag`. A mask built
   from it overlaps `CLOCAL`, so a check written the way the library this tree
   ran on before this one wrote it -- `c_cflag != (CS8 | CREAD | CLOCAL |
   B38400)` -- would refuse the value glibc's own `bits/termios-c_cflag.h`
   tells a program to write. The rate lives in `c_ispeed` and `c_ospeed` on
   this port, and those are read back and never sent: a pair of byte streams
   has no clock to set, and a program that changes one is changing a number the
   terminal will keep reporting unchanged. That is the one place here where a
   field is accepted and not carried, and it is accepted because a pty cannot
   have an opinion about it -- `stty` on Linux reports the speed of a pty and
   it is the kernel's cosmetic copy there too. */
#define CONTROL_MODE (CS8 | CREAD | CLOCAL)
#define BAUD_RATE B38400
#define CONTROL_MODE (CS8 | CREAD | CLOCAL)
#define BAUD_RATE B38400

int __aether_terminal_block(int descriptor, struct aether_terminal *block) {
    if (block == NULL)
        return EFAULT;
    if (descriptor < 0)
        return EBADF;

    /* A console's terminal is the console driver's to answer -- see
       `aether-console.c` -- and a pair's is this server's. Which of the two
       this descriptor is, is in its device: the call below asks whichever
       holds it and hands back an errno for the one that does not. */
    int console_error = __aether_console_terminal(descriptor, block);
    if (console_error == 0)
        return 0;
    if (console_error == EINTR || console_error == EIO)
        return console_error;

    /* The scratch region is the one a file's bytes travel in, which is a page
       and always more than this block. Nothing here may allocate. */
    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return error;

    error = __aether_connect();
    if (error != 0)
        return error;
    struct aether_posix_snapshot snapshot;
    error = __aether_posix_state((uint32_t)descriptor, &snapshot);
    if (error != 0)
        return error;
    /* A descriptor the view holds no object for is one this process has never
       opened, and one the server would answer about a number with no
       meaning. */
    if (snapshot.object == 0)
        return EBADF;

    memcpy(address, block, sizeof(*block));
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_IOCTL,
        .arguments = {(uint64_t)(uint32_t)descriptor, snapshot.object,
                      sizeof(*block), AETHER_POSIX_PTY_TERMINAL}};
    error = __aether_posix_request(&control, __aether_scratch_memory(),
                                   capacity, NULL, NULL);
    if (error != 0)
        return error;
    /* The block came back whole or it is a reply this port cannot read, and
       reading part of it would be a `struct termios` built from half an
       answer. */
    if ((size_t)control.arguments[0] != sizeof(*block))
        return EPROTO;
    memcpy(block, address, sizeof(*block));
    return 0;
}

int __aether_terminal_group(int descriptor, uint64_t operation, uint32_t group,
                            uint32_t *answer) {
    if (descriptor < 0)
        return EBADF;

    /* A change to the foreground group is a change made by a thread, and the
       server asks which one: a group that is not the foreground group is
       stopped rather than obeyed, and the thread that asked is what decides
       whether this one is allowed to be the exception. The two questions
       carry no thread, which is how the request tells the two apart. */
    uint64_t thread = 0;
    if (operation == AETHER_POSIX_TERMINAL_SET_GROUP) {
        struct aether_thread_info info;
        int result = aether_thread_info(0, &info);
        if (result != AETHER_OK)
            return __aether_errno(result);
        thread = info.identifier;
    }

    uint64_t nonrestart = __aether_signal_nonrestart();
    for (;;) {
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_TERMINAL,
            .arguments = {(uint64_t)(uint32_t)descriptor, operation, group,
                          thread}};
        int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
        if (error == EINTR && operation == AETHER_POSIX_TERMINAL_SET_GROUP) {
            (void)aether_yield();
            if (__aether_signal_nonrestart() == nonrestart)
                continue;
        }
        if (error == 0 && answer != NULL)
            *answer = (uint32_t)control.arguments[0];
        return error;
    }
}

int __aether_terminal_from_block(const struct aether_terminal *block,
                                 struct termios *attributes) {
    struct termios value = {
        .c_cflag = CONTROL_MODE, .c_ispeed = BAUD_RATE, .c_ospeed = BAUD_RATE};
    int error =
        decode(block->input, &value.c_iflag, input_flags, COUNT(input_flags));
    if (error == 0)
        error = decode(block->output, &value.c_oflag, output_flags,
                       COUNT(output_flags));
    if (error == 0)
        error = decode(block->local, &value.c_lflag, local_flags,
                       COUNT(local_flags));
    if (error != 0)
        return error;
    for (size_t index = 0; index < COUNT(characters); ++index)
        value.c_cc[characters[index]] = block->characters[index];
    *attributes = value;
    return 0;
}

int __aether_terminal_to_block(const struct termios *attributes,
                               uint32_t action, struct aether_terminal *block) {
    if (attributes->c_cflag != CONTROL_MODE || attributes->c_line != 0)
        return ENOTSUP;

    struct aether_terminal value = {.version = AETHER_TERMINAL_VERSION,
                                    .action = action};
    int error = encode(attributes->c_iflag, &value.input, input_flags,
                       COUNT(input_flags));
    if (error == 0)
        error = encode(attributes->c_oflag, &value.output, output_flags,
                       COUNT(output_flags));
    if (error == 0)
        error = encode(attributes->c_lflag, &value.local, local_flags,
                       COUNT(local_flags));
    if (error != 0)
        return error;
    for (size_t index = 0; index < NCCS; ++index) {
        size_t slot = 0;
        while (slot < COUNT(characters) && characters[slot] != index)
            ++slot;
        if (slot == COUNT(characters)) {
            if (attributes->c_cc[index] != 0)
                return ENOTSUP;
        } else
            value.characters[slot] = attributes->c_cc[index];
    }
    *block = value;
    return 0;
}
