#ifndef AETHER_TERMINAL_H
#define AETHER_TERMINAL_H

#include <aether/types.h>

#define AETHER_TERMINAL_VERSION 2U
#define AETHER_TERMINAL_ROUTE_VERSION 2U
#define AETHER_TERMINAL_CONTROLLED 1U
#define AETHER_TERMINAL_ACCESS_READ 1U
#define AETHER_TERMINAL_ACCESS_WRITE 2U
#define AETHER_TERMINAL_ACCESS_CONTROL 8U
#define AETHER_TERMINAL_EVENT_VERSION 0x54450002U
#define AETHER_TERMINAL_JOB_RETRY (-512)
#define AETHER_TERMINAL_IO_ERROR (-513)
#define AETHER_TERMINAL_IGNCR 1U
#define AETHER_TERMINAL_ICRNL 2U
#define AETHER_TERMINAL_INLCR 4U
#define AETHER_TERMINAL_ISTRIP 8U
/* Flow control, which is the one thing here that is about the link rather than
 * about the line. */
#define AETHER_TERMINAL_IXON 16U
#define AETHER_TERMINAL_IXOFF 32U
#define AETHER_TERMINAL_OPOST 1U
#define AETHER_TERMINAL_ONLCR 2U
#define AETHER_TERMINAL_ICANON 1U
#define AETHER_TERMINAL_ECHO 2U
#define AETHER_TERMINAL_ECHOE 4U
#define AETHER_TERMINAL_ECHOK 8U
#define AETHER_TERMINAL_ECHONL 16U
#define AETHER_TERMINAL_ISIG 32U
#define AETHER_TERMINAL_NOFLSH 64U
#define AETHER_TERMINAL_TOSTOP 128U
/* What KILL looks like when it is echoed. */
#define AETHER_TERMINAL_ECHOKE 256U
/* The extended editing set: the characters beyond the base one that a terminal
 * has only when a program has asked for them. */
#define AETHER_TERMINAL_IEXTEN 512U

/* The special characters, in the order they cross the wire. */
enum aether_terminal_character {
    AETHER_TERMINAL_EOF,
    AETHER_TERMINAL_ERASE,
    AETHER_TERMINAL_KILL,
    AETHER_TERMINAL_EOL,
    AETHER_TERMINAL_MIN,
    AETHER_TERMINAL_TIME,
    AETHER_TERMINAL_INTR,
    AETHER_TERMINAL_QUIT,
    AETHER_TERMINAL_SUSP,
    /* Erase the word before the cursor, and take the next character literally
     * rather than as a character of the discipline. */
    AETHER_TERMINAL_WERASE,
    AETHER_TERMINAL_LNEXT,
    /* Throw away what the program writes until it is typed again. */
    AETHER_TERMINAL_DISCARD,
    AETHER_TERMINAL_CC_COUNT = 12
};

/* The two characters flow control is driven by, held apart from the table above
 * because they are not settable here: the table is what a program may move, and
 * these two are the pair the link is conventionally driven by. */
#define AETHER_TERMINAL_START 17U
#define AETHER_TERMINAL_STOP 19U

enum aether_terminal_action {
    AETHER_TERMINAL_GET = 1,
    AETHER_TERMINAL_SET_NOW,
    AETHER_TERMINAL_SET_DRAIN,
    AETHER_TERMINAL_SET_FLUSH,
    AETHER_TERMINAL_DRAIN,
    AETHER_TERMINAL_FLUSH_INPUT,
    AETHER_TERMINAL_FLUSH_OUTPUT,
    AETHER_TERMINAL_FLUSH_BOTH,
    AETHER_TERMINAL_GET_WINDOW,
    AETHER_TERMINAL_SET_WINDOW
};

struct aether_terminal {
    uint32_t version;
    uint32_t action;
    uint32_t input;
    uint32_t output;
    uint32_t local;
    uint8_t characters[AETHER_TERMINAL_CC_COUNT];
    uint16_t rows;
    uint16_t columns;
    uint32_t reserved[7];
};

enum aether_terminal_event_kind {
    AETHER_TERMINAL_INTERRUPT = 1,
    AETHER_TERMINAL_QUIT_EVENT,
    AETHER_TERMINAL_SUSPEND,
    AETHER_TERMINAL_WINDOW,
    AETHER_TERMINAL_BACKGROUND_READ,
    AETHER_TERMINAL_BACKGROUND_WRITE,
    AETHER_TERMINAL_ACCESS_RESULT
};

struct aether_terminal_route {
    uint32_t version;
    uint32_t size;
    _Atomic uint64_t sequence;
    _Atomic uint64_t epoch;
    _Atomic uint32_t session;
    _Atomic uint32_t foreground;
    uint32_t process_count;
    uint32_t process_size;
    uint64_t process_offset;
    uint64_t reserved[2];
};

struct aether_terminal_process {
    _Atomic uint64_t program;
    _Atomic uint32_t session;
    _Atomic uint32_t group;
    _Atomic uint32_t access;
    _Atomic uint32_t flags;
    uint64_t reserved[5];
};

struct aether_terminal_event {
    uint32_t version;
    uint32_t kind;
    uint64_t epoch;
    uint32_t session;
    uint32_t group;
    uint64_t program;
    uint64_t thread;
    uint64_t token;
    int32_t status;
    uint32_t reserved[3];
};

#endif
