#ifndef POSIX_PTY_H
#define POSIX_PTY_H

#include "state.h"
#include <aether/terminal.h>

/* The pseudoterminals: one of the pair, and the discipline between them. */

/* How much room each direction has. */
#define POSIX_PTY_INPUT_CAPACITY 4096U
#define POSIX_PTY_OUTPUT_CAPACITY 8192U

/* The two sentinels the input ring carries above the bytes, which are the
 * console's: a line boundary, and a byte that stands for "the reader has
 * reached the end of what was typed" rather than for a character. */
#define POSIX_PTY_INPUT_END 0x100U
#define POSIX_PTY_INPUT_EOF 0x200U

/* Which end a descriptor is. */
enum posix_pty_side { POSIX_PTY_MASTER = 0, POSIX_PTY_SLAVE = 1 };

/* One pair. */
struct posix_pty {
    /* The pool links through here, so it comes first -- see `sessions.h`. */
    struct session_link link;
    /* How many descriptions hold each end. */
    uint32_t master_opens;
    uint32_t slave_opens;
    /* Whether the slave may be opened yet. */
    bool locked;
    /* Whether a pair is here at all, as against a free slot in the pool. */
    bool made;
    /* The session whose controlling terminal this is, and that session's
     * foreground process group -- the two the discipline reads to decide who a
     * `^C` is for. */
    uint32_t session;
    uint32_t foreground;
    /* Bumped every time any of the above changes, so that a program watching
     * the slave's group can tell a change from a repeat. */
    uint64_t epoch;
    /* The settings, in the shape the console's driver keeps them: the same
     * flags, the same twelve special characters, the same window size. */
    struct aether_terminal settings;
    /* Bytes on their way to the slave, after the discipline has had them. */
    uint16_t input[POSIX_PTY_INPUT_CAPACITY];
    size_t input_head;
    size_t input_count;
    /* The line being edited, which is where a canonical byte sits until the
     * line it belongs to is finished. */
    unsigned char editing[POSIX_PTY_INPUT_CAPACITY];
    unsigned char edit_width[POSIX_PTY_INPUT_CAPACITY];
    size_t edit_count;
    /* Bytes on their way to the master: what the slave wrote, and the echo of
     * what was typed at it. */
    unsigned char output[POSIX_PTY_OUTPUT_CAPACITY];
    size_t output_head;
    size_t output_count;
    /* Which column the output is at, for the tab and backspace widths the
     * echo of an erase needs. */
    size_t output_column;
    /* Whether output is being held back by `^S`. */
    bool output_held;
    /* Whether output is being thrown away by `^O`, and whether the character
     * about to be typed is to be taken as it is by `^V`. */
    bool discarding;
    bool literal;
};

/* Make the pool. Called once, at boot. */
void posix_pty_init(void);

/* Whether a device number is one of these, either end. */
bool posix_pty_owns(uint64_t device);

/* Which end a device number names, for a number this owns. */
uint32_t posix_pty_side_of(uint64_t device);

/* The pair a device number names, or NULL when there is none -- for the
 * multiplexer, which names whichever pair an open is about to make. */
struct posix_pty *posix_pty_find(uint64_t device);

/* Opening the multiplexer: make a pair, publish its slave's node, and hand back
 * a descriptor on the master. */
int posix_pty_open_master(struct posix_process *process, uint32_t status,
                          uint32_t flags, uint32_t *number);

/* Opening the slave of a pair that has been made and unlocked. A number that
 * names no pair, or one still locked, is refused the way Unix refuses it. */
int posix_pty_open_slave(struct posix_process *process, uint32_t number,
                         uint32_t status, uint32_t flags);

/* A description on a pty end is going away. The pair goes with it when that
 * was the last end held, and the other end learns it has no peer. */
void posix_pty_close(struct posix_description *description);

/* Read from one end. */
int posix_pty_read(struct posix_description *description, uint8_t *bytes,
                   size_t length, size_t *actual);

/* Write to one end. */
int posix_pty_write(struct posix_description *description, const uint8_t *bytes,
                    size_t length, size_t *actual);

/* Whether the other end has gone, which a reader is told as an end of file and
 * a writer as a hangup. */
bool posix_pty_at_end(const struct posix_description *description);

/* Whether a read of this end would return now, and whether it would return
 * because there is nothing left to read. */
bool posix_pty_ready(struct posix_description *description, uint32_t direction,
                     int *ready, int *hangup);

/* Whether any end anywhere is waiting for something that has not happened. */
bool posix_pty_pending(void);

/* How many times something has happened that a reader of a pair could have been
 * waiting for. */
uint64_t posix_pty_generation(void);

/* The terminal attributes, which is the whole of what the discipline's own
 * request does: `settings.action` says which of them it is. */
int posix_pty_terminal(struct posix_description *description,
                       struct aether_terminal *request);

/* The other requests a pty answers: its number, and unlocking it. */
int posix_pty_ioctl(struct posix_description *description, uint64_t request,
                    uint8_t *buffer, size_t length, size_t *actual);

/* The number a descriptor's device names, for the operations that ask a pair
 * about itself. */
int posix_pty_number(struct posix_description *description, uint32_t *number);

/* The requests a program makes of a terminal, answered for a pair: the five
 * `AETHER_POSIX_TERMINAL` operations, which are `tcgetpgrp`, `tcsetpgrp`,
 * `tcgetsid`, `TIOCSCTTY` and `TIOCNOTTY` above. */
int posix_pty_terminal_request(struct posix_process *process,
                               struct posix_description *description,
                               struct aether_posix_control *control);

/* A process that has given up the pair it had as its controlling terminal --
 * or had it taken away -- which is what a shell exiting does. */
void posix_pty_exit(struct posix_process *process);

/* `/dev/tty` for a process whose controlling terminal is a pair: its slave. */
int posix_pty_controlling_open(struct posix_process *process, uint32_t status,
                               uint32_t flags);

#endif
