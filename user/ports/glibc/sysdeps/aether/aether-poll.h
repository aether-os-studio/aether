#ifndef _AETHER_POLL_H
#define _AETHER_POLL_H 1

#include <stdbool.h>
#include <aether/hashmap.h>
#include <aether/posix.h>
#include <aether/syscall.h>

struct aether_poll_pin {
    void *slot;
    void *mapping;
    size_t size;
    aether_handle_t memory;
    void (*release)(void *);
};

/* A watch: the server's keeping of a set of descriptors, and the answer it
 * works out for them.
 *
 * The answer is in an area the two of them share: the members the caller is
 * watching, and the list of the ones that are ready. The caller waits on the
 * word that moves when that list changes, and the server moves it when the
 * network says one of the members has become ready. */
struct aether_poll_watch {
    struct aether_posix_poll_area *area;
    uint32_t id;
    uint32_t capacity;
    uint32_t count;
    size_t size;
    /* The set the server is answering about, so that a set that has not
       changed is not put again. */
    struct aether_posix_poll_member *members;
    /* Whether the server cannot watch one of the members: the set is put again
       every time, because there is nothing to be told about that one when it
       changes. */
    bool stale;
    /* Where the ready list is copied out to. */
    struct aether_posix_poll_ready *ready;
};

struct aether_poll_wait {
    struct aether_poll_wait *previous;
    size_t count, pins, capacity, pin_capacity;
    bool fallback;
    struct aether_futex_wait *words;
    struct uhashmap addresses;
    struct aether_poll_pin *held;
    struct aether_futex_wait local_words[8];
    struct aether_poll_pin local_pins[8];
    /* When a timer of ours comes due, if the set has one: the wait ends then
       as well as at the caller's own deadline. Zero when the set has none. */
    uint64_t deadline;
};

void __aether_poll_begin(struct aether_poll_wait *, bool) attribute_hidden;
void __aether_poll_end(struct aether_poll_wait *) attribute_hidden;
int __aether_poll_sleep(struct aether_poll_wait *, uint64_t,
                        uint64_t) attribute_hidden;
void __aether_poll_word(const uint32_t *) attribute_hidden;
bool __aether_poll_pin_word(const uint32_t *, void *,
                            void (*)(void *)) attribute_hidden;
void __aether_poll_fallback(void) attribute_hidden;
bool __aether_poll_file(int descriptor, bool consume,
                        uint32_t *events) attribute_hidden;

/* Make a watch, and give it back. The server is asked for one, and the area it
 * is answered in is mapped for the caller. */
bool __aether_poll_watch_reserve(struct aether_poll_watch **,
                                 size_t) attribute_hidden;
void __aether_poll_watch_free(struct aether_poll_watch *) attribute_hidden;
void __aether_poll_watch_detach(struct aether_poll_watch *) attribute_hidden;

/* Where the set is written, and how much of it there is room for. */
struct aether_posix_poll_member *
__aether_poll_watch_members(struct aether_poll_watch *) attribute_hidden;

/* Put the set that has been written to the server. A set that is the one the
 * server already has is not put again, which is what makes a wait on the same
 * descriptors cost nothing. */
int __aether_poll_watch_put(struct aether_poll_watch *,
                            uint32_t) attribute_hidden;

/* The ready list, copied out of the area. Zero when there is nothing ready. */
uint32_t __aether_poll_watch_ready(struct aether_poll_watch *,
                                   struct aether_posix_poll_ready *,
                                   uint32_t) attribute_hidden;

/* Whether the server watches a descriptor: it is one of the server's own, and
 * its readiness is published as it changes. */
int __aether_poll_watched(int) attribute_hidden;

/* A fork does not copy the watch: it belongs to the process that made it, and
 * the server answers it for that one. */
void __aether_poll_fork(void) attribute_hidden;

#endif
