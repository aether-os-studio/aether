#ifndef _AETHER_POLL_H
#define _AETHER_POLL_H 1

#include <stdbool.h>
#include <aether/syscall.h>

struct aether_poll_pin {
    void *slot;
    void *mapping;
    size_t size;
    aether_handle_t memory;
};

struct aether_poll_wait {
    struct aether_poll_wait *previous;
    size_t count, pins;
    bool fallback;
    struct aether_futex_wait words[AETHER_FUTEX_MAX_WAIT];
    struct aether_poll_pin held[AETHER_FUTEX_MAX_WAIT];
};

void __aether_poll_begin(struct aether_poll_wait *) attribute_hidden;
void __aether_poll_end(struct aether_poll_wait *) attribute_hidden;
int __aether_poll_sleep(struct aether_poll_wait *, uint64_t,
                        uint64_t) attribute_hidden;
void __aether_poll_word(const uint32_t *) attribute_hidden;
void __aether_poll_fallback(void) attribute_hidden;

#endif
