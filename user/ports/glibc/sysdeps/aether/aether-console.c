/* The console driver, asked for the terminal's block and for the machine's
   input.

   `/dev/console` is a character device a driver answers, and that driver is
   the only thing that knows the terminal: the server answers
   `AETHER_POSIX_PTY_TERMINAL` for a pair and `NOT_TERMINAL` for a console, and
   it serves no reads of one. So without this every program whose standard
   output is the console has a descriptor that is not a terminal -- `isatty` is
   false, `_IO_file_doallocate` never marks the stream line buffered, and a
   program that writes a few lines and keeps running shows none of them -- and
   every program that reads its standard input is told there is no such device.

   Console writes use the same driver connection, so its TOSTOP and foreground
   checks apply to both directions. Connections belong to threads, allowing a
   reader to wait while another thread writes.

   The questions have to come from here rather than from the server, which the
   driver refuses outright: it authorizes by the *sender*, and a program with a
   descriptor on the terminal is the one the server publishes in the route with
   control. What it needs is a connection -- a queue and a reply channel of
   this program's own, a memory the block travels in, and
   `AETHER_CONSOLE_CONNECT` naming what it wants -- which is what the server
   makes for itself and for a card, and what the driver's protocol is shaped
   for.

   Every failure is handed back to the caller, which asks the server instead: a
   machine with no console driver on it is one where this file never answers
   and nothing gets worse. */

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <aether/console.h>
#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/terminal.h>

#include "aether-console.h"
#include "signal-session.h"
#include "aether-libc.h"
#include "aether-posix.h"

/* How long a question with a deadline waits for its answer. A driver that has
   stopped is not a reason for a program to stop with it, and a program that
   has forked is one whose requests the driver drops -- this is what ends that
   wait. A read has no deadline: it waits for the machine's input. */
#define CONSOLE_DEADLINE UINT64_C(1000000000)
/* The turns a wait without a deadline is made in, so that a connection the
   driver has stopped reading is noticed rather than waited on for ever. */
#define CONSOLE_TURN UINT64_C(100000000)
/* One message for the connection's answer and one answer at a time after it. */
#define CONSOLE_QUEUE 8U

struct console_connection {
    aether_handle_t session;
    aether_handle_t queue;
    aether_handle_t reply;
    aether_handle_t memory;
    uintptr_t queue_view;
    uintptr_t view;
    /* What `memory` holds. The terminal block travels in a page, and a read
       travels in as much as the caller asked for. */
    size_t capacity;
    /* What the driver granted this connection, which is what it can be asked
       for: the terminal's questions need control, and a read needs reading. */
    uint32_t access;
    uint64_t cookie;
    bool active;
};

static AETHER_THREAD_LOCAL struct console_connection console;

/* The driver's channel, kept from the open of the node it answers: the server
   resolves `console/0` for the descriptor it installs and hands the channel
   over. It is kept rather than resolved here because a program the boot
   started directly is given no bus of its own to resolve anything through --
   measured, and it is the session's own shell -- so this is the one way to
   the driver that every program with a console already has. */
static aether_handle_t console_endpoint;

int __aether_console_endpoint(uint64_t device, aether_handle_t channel) {
    if (device == 0 || channel == 0)
        return 0;
    const uint32_t major = AETHER_DEVICE_MAJOR(device);
    if (major != AETHER_MAJOR_TTY && major != AETHER_MAJOR_VT)
        return 0;
    if (console_endpoint != 0) {
        (void)aether_destroy_handle(channel);
        return 1;
    }
    console_endpoint = channel;
    return 1;
}

/* The descriptors this program has already asked about. Whether one is on a
   device this driver answers is a question the server answers with a request,
   and a read is a call a program makes in a loop -- so the answer is kept,
   keyed on the descriptor and on what it holds, which is what changes when
   the descriptor is closed and given out again. A table too small for the
   descriptors in use costs a request, not a wrong answer. */
struct console_tracked {
    uint32_t descriptor;
    uint64_t object;
    /* What the descriptor held, by the inode the view reports: `object` is a
       description's identifier, which is a pool room handed out again, so
       that alone can repeat for a descriptor that holds something else now.
       An inode is counted up and never given back. */
    uint64_t inode;
    bool console;
};

#define CONSOLE_SEEN 8U
static AETHER_THREAD_LOCAL struct console_tracked console_seen[CONSOLE_SEEN];
static AETHER_THREAD_LOCAL unsigned int console_next;

/* Whether a descriptor is on a device this driver answers, asked of the
   descriptor's own device number: a pair's terminal is the server's and a
   file's is nobody's. */
static bool console_device(uint32_t descriptor, uint64_t object,
                           uint64_t inode) {
    for (unsigned int index = 0; index < CONSOLE_SEEN; ++index)
        if (console_seen[index].descriptor == descriptor + 1 &&
            console_seen[index].object == object &&
            console_seen[index].inode == inode)
            return console_seen[index].console;
    bool console = false;
    struct stat status;
    if (__aether_fd_stat((int)descriptor, &status) == 0 &&
        S_ISCHR(status.st_mode)) {
        const uint32_t major = (uint32_t)major(status.st_rdev);
        console = major == AETHER_MAJOR_TTY || major == AETHER_MAJOR_VT;
    }
    console_seen[console_next] =
        (struct console_tracked){.descriptor = descriptor + 1,
                                 .object = object,
                                 .inode = inode,
                                 .console = console};
    console_next = (console_next + 1) % CONSOLE_SEEN;
    return console;
}

/* Whether this program can reach the driver at all. A program that opened the
   node has the channel already, and one that *inherited* its console -- a
   shell hands its own descriptors to what it runs -- opens the node once for
   the channel the reply carries and gives the descriptor straight back. */
static bool console_reach(void) {
    if (console_endpoint != 0)
        return true;
    int opened = open("/dev/console", O_RDWR | O_NOCTTY);
    if (opened >= 0)
        (void)close(opened);
    return console_endpoint != 0;
}

/* Everything this connection holds, given up. The session is a handle the
   driver gave and the rest are this program's own. */
static void console_close(void) {
    if (console.queue_view != 0) {
        (void)aether_unmap(0, (uint64_t)console.queue_view, AETHER_PAGE_SIZE);
        console.queue_view = 0;
    }
    if (console.view != 0) {
        (void)aether_unmap(0, (uint64_t)console.view, console.capacity);
        console.view = 0;
    }
    if (console.queue != 0) {
        (void)aether_destroy_handle(console.queue);
        console.queue = 0;
    }
    if (console.reply != 0) {
        (void)aether_destroy_handle(console.reply);
        console.reply = 0;
    }
    if (console.memory != 0) {
        (void)aether_destroy_handle(console.memory);
        console.memory = 0;
    }
    if (console.session != 0) {
        (void)aether_destroy_handle(console.session);
        console.session = 0;
    }
    console.capacity = 0;
    console.access = 0;
}

/* A signal handler must not consume an interrupted request's reply. */
static struct console_connection console_begin(void) {
    __aether_signal_hold();
    struct console_connection previous = console;
    if (previous.active)
        memset(&console, 0, sizeof(console));
    console.active = true;
    __aether_signal_release();
    return previous;
}

static void console_end(const struct console_connection *previous) {
    __aether_signal_hold();
    if (previous->active) {
        console_close();
        console = *previous;
    } else {
        console.active = false;
    }
    __aether_signal_release();
}

/* Wait for the answer that carries `cookie`, and hand back whatever came with
   it as a capability -- which the caller has to release when it did not want
   one. Anything else on this queue is a message from something that is not
   this conversation, and is let go of. */
static int console_answer(uint64_t cookie, uint64_t deadline,
                          struct aether_console_control *answer,
                          aether_handle_t *capability,
                          const uint64_t *nonrestart) {
    *capability = 0;
    bool cancelled = false;
    for (;;) {
        struct aether_completion completion;
        aether_handle_t received = 0;
        int result = aether_queue_receive(
            console.queue, (void *)console.queue_view, &completion, &received);
        if (result == AETHER_OK) {
            if (completion.cookie != cookie ||
                completion.control_length != sizeof(*answer)) {
                if (received != 0)
                    (void)aether_destroy_handle(received);
                continue;
            }
            memcpy(answer, completion.control, sizeof(*answer));
            if (answer->version != AETHER_CONSOLE_VERSION) {
                if (received != 0)
                    (void)aether_destroy_handle(received);
                return EPROTO;
            }
            *capability = received;
            if (answer->status == AETHER_TERMINAL_JOB_RETRY)
                return AETHER_TERMINAL_JOB_RETRY;
            if (answer->status == AETHER_TERMINAL_IO_ERROR)
                return EIO;
            return answer->status == AETHER_OK ? 0
                                               : __aether_errno(answer->status);
        }
        if (result != AETHER_BUSY && result != AETHER_INTERRUPTED)
            return __aether_errno(result);
        /* Finish the original read after cancellation, so its reply and
           transfer buffer are retired before another request uses them. */
        if (!cancelled && nonrestart != NULL &&
            __aether_signal_nonrestart() != *nonrestart) {
            struct aether_console_control cancel = {
                .version = AETHER_CONSOLE_VERSION,
                .operation = AETHER_CONSOLE_CANCEL};
            struct aether_message message = {.cookie = cookie,
                                             .control_length = sizeof(cancel)};
            memcpy(message.control, &cancel, sizeof(cancel));
            result = aether_channel_send(console.session, &message);
            if (result == AETHER_BUSY) {
                (void)aether_yield();
                continue;
            }
            if (result != AETHER_OK)
                return __aether_errno(result);
            cancelled = true;
        }
        /* A wait with no deadline is made in turns, so that a connection the
           driver has stopped reading is noticed rather than waited on for
           ever; one with a deadline never sleeps past it. A signal is not an
           end to either: what is being waited for is still coming, and a
           request the driver holds is one this program cannot make again
           until it has been answered. */
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        uint64_t turn;
        if (deadline == AETHER_WAIT_FOREVER) {
            turn = now + CONSOLE_TURN;
        } else {
            if (now >= deadline)
                return ETIMEDOUT;
            turn =
                deadline - now > CONSOLE_TURN ? now + CONSOLE_TURN : deadline;
        }
        result =
            aether_queue_wait(console.queue, (void *)console.queue_view, turn);
        if (result == AETHER_TIMED_OUT && deadline == AETHER_WAIT_FOREVER &&
            aether_channel_status(console.session) != AETHER_OK)
            return EPIPE;
        if (result != AETHER_OK && result != AETHER_TIMED_OUT &&
            result != AETHER_INTERRUPTED)
            return __aether_errno(result);
    }
}

/* The memory a request's bytes travel in, made big enough for this one: a
   caller that wants more than the one in hand is given a bigger one, and the
   driver's own mapping of the old one went with the answer it was made for. */
static int console_room(size_t length) {
    if (length == 0)
        length = 1;
    size_t size =
        (length + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    if (console.view != 0 && console.capacity >= size)
        return 0;
    if (console.view != 0) {
        (void)aether_unmap(0, (uint64_t)console.view, console.capacity);
        console.view = 0;
    }
    if (console.memory != 0) {
        (void)aether_destroy_handle(console.memory);
        console.memory = 0;
        console.capacity = 0;
    }
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return __aether_errno((int)memory);
    console.memory = (aether_handle_t)memory;
    int64_t view = aether_map_any(0, console.memory, 0, size,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (view < 0) {
        (void)aether_destroy_handle(console.memory);
        console.memory = 0;
        return __aether_errno((int)view);
    }
    console.view = (uintptr_t)view;
    console.capacity = size;
    return 0;
}

/* Ask the driver for a connection with these rights. The reply channel is
   made here rather than in the connection because a refused connect takes it
   with it: the driver destroys the channel of a request it has turned down. */
static int console_ask_connect(uint32_t access) {
    int64_t reply = aether_channel_create(console.queue);
    if (reply < 0)
        return __aether_errno((int)reply);
    console.reply = (aether_handle_t)reply;
    ++console.cookie;
    struct aether_console_control control = {.version = AETHER_CONSOLE_VERSION,
                                             .operation =
                                                 AETHER_CONSOLE_CONNECT,
                                             .flags = access};
    struct aether_message message = {.capability = console.reply,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .cookie = console.cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    int result = aether_channel_send(console_endpoint, &message);
    if (result == AETHER_OK) {
        aether_handle_t session = 0;
        result = console_answer(console.cookie,
                                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                    CONSOLE_DEADLINE,
                                &control, &session, NULL);
        if (result == 0)
            console.session = session;
        else if (session != 0)
            (void)aether_destroy_handle(session);
    } else {
        result = __aether_errno(result);
    }
    if (result != 0) {
        /* A refused connection takes the reply channel with it -- the driver
           destroys the channel of a request it has turned down -- so the
           handle is this program's to give back before another is made. */
        (void)aether_destroy_handle(console.reply);
        console.reply = 0;
        console.access = 0;
        return result;
    }
    console.access = access;
    return 0;
}

/* A connection with at least these rights, made if there is none and made
   again if the one in hand cannot be given them.

   The two rights are not the same right: the driver grants control for having
   any descriptor at all on the terminal, and reading only for having a
   readable one -- so a program whose standard input is `/dev/null`, which is
   what a shell gives a job it starts in the background, is refused a
   connection that asks to read and is left with one that only asks the
   terminal's own questions. That is why the first question asks for both and
   settles for control: a program that never reads is not made to pay for the
   read's round trip twice, and one that does read has the right already. */
static int console_ensure(uint32_t want) {
    if (console.session != 0 && (console.access & want) == want)
        return 0;
    if (console.session != 0 || console.queue != 0)
        console_close();
    if (!console_reach())
        return ENOTSUP;
    int64_t queue = aether_queue_create(CONSOLE_QUEUE);
    if (queue < 0)
        return __aether_errno((int)queue);
    console.queue = (aether_handle_t)queue;
    int64_t view = aether_queue_map(console.queue, 0, 0);
    if (view < 0) {
        console_close();
        return __aether_errno((int)view);
    }
    console.queue_view = (uintptr_t)view;
    int error = console_room(0);
    if (error != 0) {
        console_close();
        return error;
    }
    uint32_t ask = want == AETHER_CONSOLE_CONTROLLABLE
                       ? AETHER_CONSOLE_CONTROLLABLE | AETHER_CONSOLE_READABLE
                       : want | AETHER_CONSOLE_CONTROLLABLE;
    error = console_ask_connect(ask);
    if (error == EACCES && ask != AETHER_CONSOLE_CONTROLLABLE)
        error = console_ask_connect(AETHER_CONSOLE_CONTROLLABLE);
    if (error != 0) {
        console_close();
        return error;
    }
    return 0;
}

/* What a fork's child does with all of this. It inherits the memory and the
   handles but not the conversation: the queue, the reply channel and the
   bytes' memory belong to a thread of the parent, and an answer meant for the
   child would be read by whichever of the two asked first. The channel to the
   driver is inherited and kept, so a child with a question of its own asks it
   on a connection of its own. */
void __aether_console_fork_child(void) { console_close(); }
void __aether_console_thread_exit(void) { console_close(); }

static int console_terminal(int descriptor, struct aether_terminal *block) {
    if (block == NULL)
        return EFAULT;
    if (descriptor < 0)
        return EBADF;
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0 ||
        snapshot.object == 0)
        return EBADF;
    if ((snapshot.status_flags &
         (AETHER_POSIX_MESSAGE | AETHER_POSIX_SHARED_RING |
          AETHER_POSIX_SHARED_POLL | AETHER_POSIX_SHARED_INBOX)) != 0)
        return ENOTTY;
    if (!console_device((uint32_t)descriptor, snapshot.object, snapshot.inode))
        return ENOTTY;
    int error = console_ensure(AETHER_CONSOLE_CONTROLLABLE);
    if (error != 0)
        return error;

    uint64_t nonrestart = __aether_signal_nonrestart();
retry:
    memcpy((void *)console.view, block, sizeof(*block));
    ++console.cookie;
    struct aether_console_control control = {.version = AETHER_CONSOLE_VERSION,
                                             .operation =
                                                 AETHER_CONSOLE_TERMINAL,
                                             .length = sizeof(*block)};
    struct aether_message message = {
        .memory = console.memory,
        .offset = 0,
        .length = sizeof(*block),
        .cookie = console.cookie,
        .control_length = sizeof(control),
        .rights = AETHER_RIGHT_MAP | AETHER_RIGHT_READ | AETHER_RIGHT_WRITE};
    memcpy(message.control, &control, sizeof(control));
    int result = aether_channel_send(console.session, &message);
    if (result != AETHER_OK) {
        console_close();
        return __aether_errno(result);
    }
    aether_handle_t capability = 0;
    result = console_answer(console.cookie,
                            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                CONSOLE_DEADLINE,
                            &control, &capability, NULL);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (result == AETHER_TERMINAL_JOB_RETRY) {
        (void)aether_yield();
        if (__aether_signal_nonrestart() != nonrestart)
            return EINTR;
        goto retry;
    }
    if (result != 0) {
        /* A connection that did not answer is one that cannot be asked again:
           the next question makes a new one, which is a program that has
           forked asking as itself. */
        console_close();
        return result;
    }
    memcpy(block, (void *)console.view, sizeof(*block));
    return 0;
}

static int console_io(int descriptor, void *buffer, size_t length,
                      ssize_t *actual, bool reading) {
    if (length == 0 || buffer == NULL || descriptor < 0)
        return -1;
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0 ||
        snapshot.object == 0)
        return -1;
    if ((snapshot.status_flags &
         (AETHER_POSIX_MESSAGE | AETHER_POSIX_SHARED_RING |
          AETHER_POSIX_SHARED_POLL | AETHER_POSIX_SHARED_INBOX)) != 0)
        return -1;
    if (!console_device((uint32_t)descriptor, snapshot.object, snapshot.inode))
        return -1;
    int error = console_ensure(reading ? AETHER_CONSOLE_READABLE
                                       : AETHER_CONSOLE_WRITABLE);
    if (error != 0)
        return -1;
    if (length > AETHER_CONSOLE_MAX_TRANSFER)
        length = AETHER_CONSOLE_MAX_TRANSFER;
    error = console_room(length);
    if (error != 0)
        return -1;

    /* Whether the read is to wait for input or to report that there is none,
       which is the descriptor's own flag rather than the caller's wish. */
    bool waiting = (snapshot.status_flags & AETHER_POSIX_NONBLOCK) == 0;
    uint64_t nonrestart = __aether_signal_nonrestart();

retry:
    if (!reading)
        memcpy((void *)console.view, buffer, length);
    ++console.cookie;
    uint64_t cookie = console.cookie;
    struct aether_console_control control = {
        .version = AETHER_CONSOLE_VERSION,
        .operation = reading ? AETHER_CONSOLE_READ : AETHER_CONSOLE_WRITE,
        .flags = waiting ? 0 : AETHER_CONSOLE_NONBLOCK,
        .length = length};
    struct aether_message message = {
        .memory = console.memory,
        .offset = 0,
        .length = length,
        .cookie = cookie,
        .control_length = sizeof(control),
        .rights = AETHER_RIGHT_MAP | AETHER_RIGHT_READ | AETHER_RIGHT_WRITE};
    memcpy(message.control, &control, sizeof(control));
    int result = aether_channel_send(console.session, &message);
    if (result != AETHER_OK) {
        console_close();
        return -1;
    }
    aether_handle_t capability = 0;
    result = console_answer(
        cookie,
        waiting
            ? AETHER_WAIT_FOREVER
            : (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + CONSOLE_DEADLINE,
        &control, &capability, waiting && reading ? &nonrestart : NULL);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (result == AETHER_TERMINAL_JOB_RETRY) {
        (void)aether_yield();
        if (__aether_signal_nonrestart() == nonrestart)
            goto retry;
        result = EINTR;
    }
    if (result != 0) {
        if (result == EAGAIN || result == EINTR || result == EIO) {
            *actual = 0;
            return result;
        }
        /* Anything else is a driver that will not answer this program's
           reads: the caller is left to the server's own answer for the
           descriptor. */
        console_close();
        return -1;
    }
    size_t count = (size_t)control.length;
    if (count > length)
        count = length;
    if (reading)
        memcpy(buffer, (void *)console.view, count);
    *actual = (ssize_t)count;
    return 0;
}

int __aether_console_terminal(int descriptor, struct aether_terminal *block) {
    struct console_connection previous = console_begin();
    int result = console_terminal(descriptor, block);
    console_end(&previous);
    return result;
}

static int console_transfer(int descriptor, void *buffer, size_t length,
                            ssize_t *actual, bool reading) {
    struct console_connection previous = console_begin();
    int result = console_io(descriptor, buffer, length, actual, reading);
    console_end(&previous);
    return result;
}

int __aether_console_read(int descriptor, void *buffer, size_t length,
                          ssize_t *actual) {
    return console_transfer(descriptor, buffer, length, actual, true);
}

int __aether_console_write(int descriptor, const void *buffer, size_t length,
                           ssize_t *actual) {
    return console_transfer(descriptor, (void *)buffer, length, actual, false);
}
