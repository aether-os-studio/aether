#ifndef AETHER_SIGNAL_H
#define AETHER_SIGNAL_H

#include <aether/posix.h>

/* How many signals there are, which is what a mask is a mask *of*. */
#define AETHER_SIGNAL_LIMIT 64U
#define AETHER_SIGNAL_DEFAULT UINT64_C(0)
#define AETHER_SIGNAL_IGNORE UINT64_C(1)
#define AETHER_SIGNAL_RESTART 1U
#define AETHER_SIGNAL_NODEFER 2U
#define AETHER_SIGNAL_RESETHAND 4U
#define AETHER_SIGNAL_NOCLDSTOP 8U
/* The handler wants the three-argument form. */
#define AETHER_SIGNAL_SIGINFO 16U
#define AETHER_SIGNAL_ONSTACK 32U
#define AETHER_SIGNAL_EXPOSE_TAGBITS 64U
#define AETHER_SIGNAL_INHERIT 1U
/* Public Linux TID equal to the process PID names its initial thread. Native
 * NPTL identifiers continue to use the ordinary SEND identifier field. */
#define AETHER_SIGNAL_INITIAL_THREAD UINT64_MAX

/* Where a signal came from, which is the whole of what a `siginfo_t` says that
 * this system knows. */
enum aether_signal_origin {
    AETHER_SIGNAL_FROM_PROCESS,
    AETHER_SIGNAL_FROM_THREAD,
    AETHER_SIGNAL_FROM_KERNEL
};

/* The two halves of where a signal came from, as one word: the sender's process
 * identifier in the low half and the origin above it. */
#define AETHER_SIGNAL_SOURCE(pid, origin)                                      \
    ((uint64_t)(uint32_t)(pid) | ((uint64_t)(uint32_t)(origin) << 32))
#define AETHER_SIGNAL_SOURCE_PID(source) ((uint32_t)((source) & UINT32_MAX))
#define AETHER_SIGNAL_SOURCE_ORIGIN(source) ((uint32_t)((source) >> 32))

enum aether_signal_operation {
    AETHER_SIGNAL_CONNECT = 64,
    AETHER_SIGNAL_ACTION,
    AETHER_SIGNAL_MASK,
    AETHER_SIGNAL_PENDING,
    AETHER_SIGNAL_TAKE,
    AETHER_SIGNAL_SEND,
    AETHER_SIGNAL_DISCONNECT,
    AETHER_SIGNAL_ACCEPT
};

enum aether_signal_mask_operation {
    AETHER_SIGNAL_MASK_GET,
    AETHER_SIGNAL_MASK_SET,
    AETHER_SIGNAL_MASK_BLOCK,
    AETHER_SIGNAL_MASK_UNBLOCK
};

struct aether_signal_action {
    uint64_t handler;
    uint64_t mask;
    uint64_t flags;
};

#endif
