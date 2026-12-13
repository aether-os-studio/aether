/* `read` and `write` on a pipe or a socket, by the ring both ends map.

   A stream's bytes are in a memory object the server keeps and every end maps;
   the server's own read and write of them are a memory copy under the ring's
   lock. What this file does is the same copy in the program, which is what
   keeps a byte out of the kernel entirely: the only request left on this path
   is the one that asks for the ring the first time a descriptor is used.

   The answers that are not a copy are the server's, and they are not guessed at
   here: a message queued on the ring carries descriptors and control data that
   only the server can install, and a ring this program has no mapping of is one
   the request path knows what to do with. Either way this returns -1 and the
   ordinary path runs. */

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <aether/lock.h>
#include <aether/posix.h>
#include <aether/ring.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-stream.h"
#include "aether-poll.h"
#include "signal-session.h"

/* Bound mappings while retaining the read and write rings of a desktop's
   idle sockets across readiness scans. */
#define STREAM_SLOTS 256U
#define STREAM_IOV_MAX 8U

/* The ring's question has been asked and the answer was no. */
#define RING_ABSENT ((struct aether_ring *)1)
#define POLL_STATE_DIRECTION 2U

struct stream_slot {
    unsigned int users;
    bool published;
    uint64_t recent;
    /* Which ring this slot holds, by both of the two things a view reports.
       The inode says which stream: it is counted up and never given back
       (`posix_pipe_inode`, `socket_inode`), while `object` -- the description's
       identifier -- is a room in a pool that is handed out again, so a stream
       cannot be told by it alone. The object says which end of the stream: the
       two ends of a pipe and of a socketpair are each installed with the same
       inode (`install_pair`), and under the inode alone one end's ring would
       answer for the other's. */
    uint64_t stream;
    uint64_t object;
    uint32_t direction;
    /* The ring, once the server has been asked about it: null when there is
       none to be had, which is remembered so that a descriptor with no ring is
       not asked about on every byte. */
    struct aether_ring *ring;
    aether_handle_t memory;
    size_t size;
};

static struct stream_slot slots[STREAM_SLOTS];
static struct ulock slots_lock = ULOCK_INITIALIZER;
static uint64_t cache_generation;
static AETHER_THREAD_LOCAL struct aether_poll_wait *poll_wait;

/* A handler runs on the frame it interrupted, so one that reads or writes --
   and so asks for this lock -- would wait for a frame that cannot run until
   the handler returns. See the gate's declaration for the pair used here. */
static void lock(void) {
    __aether_signal_hold();
    ulock_lock(&slots_lock);
}

static void unlock(void) {
    ulock_unlock(&slots_lock);
    __aether_signal_release();
}

/* Let go of the mapping and the handle. The slot keeps its identity, which is
   what the caller has already put there. */
static void free_ring(struct stream_slot *slot) {
    if (slot->ring != NULL && slot->ring != RING_ABSENT)
        (void)aether_unmap(0, (uintptr_t)slot->ring, slot->size);
    if (slot->memory != 0)
        (void)aether_destroy_handle(slot->memory);
    slot->ring = NULL;
    slot->memory = 0;
    slot->size = 0;
}

/* Published mappings are immutable and shared by concurrent users. An entry
   still being mapped cannot be shared or evicted. */
static struct stream_slot *acquire(uint64_t stream, uint64_t object,
                                   uint32_t direction,
                                   struct stream_slot *temporary) {
    lock();
    struct stream_slot *selected = NULL;
    /* A slot that has never held a ring, and one that holds another stream's:
       the first is what this takes, and the second is only given up when there
       is no first. Taking whichever came first instead is what a program that
       reads and writes one descriptor would pay for -- the two directions
       would evict each other every call, and the ring would be asked for,
       mapped and let go of again every time. */
    struct stream_slot *empty = NULL;
    struct stream_slot *occupied = NULL;
    for (size_t index = 0; index < STREAM_SLOTS; ++index) {
        struct stream_slot *slot = &slots[index];
        if (slot->stream == stream && slot->object == object &&
            slot->direction == direction &&
            (slot->users == 0 || slot->published)) {
            selected = slot;
            break;
        }
        if (slot->users != 0)
            continue;
        if (slot->stream == 0) {
            if (empty == NULL)
                empty = slot;
        } else if (occupied == NULL || slot->recent < occupied->recent) {
            occupied = slot;
        }
    }
    if (selected == NULL)
        selected = empty != NULL ? empty : occupied;
    if (selected == NULL) {
        unlock();
        *temporary = (struct stream_slot){.users = 1,
                                          .stream = stream,
                                          .object = object,
                                          .direction = direction};
        return temporary;
    }
    bool reuse = selected->stream == stream && selected->object == object &&
                 selected->direction == direction;
    ++selected->users;
    selected->recent = ++cache_generation;
    if (!reuse)
        selected->published = false;
    selected->stream = stream;
    selected->object = object;
    selected->direction = direction;
    unlock();
    /* Eviction runs outside the lock while this user owns the unpublished slot.
     */
    if (!reuse)
        free_ring(selected);
    return selected;
}

/* Give the slot back. A slot made for this one call is let go of whole. */
static void release(struct stream_slot *slot, bool temporary) {
    if (temporary) {
        free_ring(slot);
        *slot = (struct stream_slot){0};
        return;
    }
    lock();
    --slot->users;
    unlock();
}

void __aether_poll_begin(struct aether_poll_wait *wait, bool blocking) {
    wait->previous = poll_wait;
    wait->count = wait->pins = 0;
    wait->capacity = sizeof(wait->local_words) / sizeof(wait->local_words[0]);
    wait->pin_capacity = sizeof(wait->local_pins) / sizeof(wait->local_pins[0]);
    wait->words = wait->local_words;
    wait->addresses = (struct uhashmap){0};
    wait->held = wait->local_pins;
    wait->fallback = false;
    /* Zero is no timer of ours in the set, which is what the wait reads it
       for. */
    wait->deadline = 0;
    poll_wait = blocking ? wait : NULL;
}

static void *poll_grow(void *buffer, void *local, size_t *capacity,
                       size_t stride) {
    if (*capacity > SIZE_MAX / 2 / stride)
        return NULL;
    void *grown = umalloc(*capacity * 2 * stride);
    if (grown != NULL) {
        memcpy(grown, buffer, *capacity * stride);
        if (buffer != local)
            ufree(buffer);
        *capacity *= 2;
    }
    return grown;
}

static void poll_word(const uint32_t *word, uint32_t expected) {
    if (poll_wait == NULL)
        return;
    __aether_signal_hold();
    struct uhashmap *addresses = &poll_wait->addresses;
    if (addresses->capacity != 0) {
        if (uhashmap_get(addresses, (uintptr_t)word) != NULL)
            goto out;
    } else {
        for (size_t index = 0; index < poll_wait->count; ++index)
            if (poll_wait->words[index].address == (uintptr_t)word)
                goto out;
    }
    if (poll_wait->count == poll_wait->capacity) {
        void *grown =
            poll_grow(poll_wait->words, poll_wait->local_words,
                      &poll_wait->capacity, sizeof(*poll_wait->words));
        if (grown == NULL) {
            poll_wait->fallback = true;
            goto out;
        }
        poll_wait->words = grown;
        if (addresses->capacity == 0 &&
            uhashmap_reserve(addresses, poll_wait->capacity))
            for (size_t index = 0; index < poll_wait->count; ++index)
                uhashmap_put(addresses, poll_wait->words[index].address,
                             poll_wait);
    }
    if (addresses->capacity != 0 &&
        !uhashmap_put(addresses, (uintptr_t)word, poll_wait))
        uhashmap_destroy(addresses);
    poll_wait->words[poll_wait->count++] = (struct aether_futex_wait){
        .address = (uintptr_t)word, .expected = expected};
out:
    __aether_signal_release();
}

void __aether_poll_word(const uint32_t *word) {
    if (poll_wait != NULL)
        poll_word(word, __atomic_load_n(word, __ATOMIC_ACQUIRE));
}

void __aether_poll_fallback(void) {
    if (poll_wait != NULL)
        poll_wait->fallback = true;
}

static bool poll_pin_available(void) {
    if (poll_wait == NULL)
        return false;
    if (poll_wait->pins == poll_wait->pin_capacity) {
        void *grown =
            poll_grow(poll_wait->held, poll_wait->local_pins,
                      &poll_wait->pin_capacity, sizeof(*poll_wait->held));
        if (grown == NULL)
            return false;
        poll_wait->held = grown;
    }
    return true;
}

bool __aether_poll_pin_word(const uint32_t *word, void *slot,
                            void (*release_pin)(void *)) {
    __aether_signal_hold();
    bool pinned = poll_pin_available();
    if (pinned) {
        __aether_poll_word(word);
        poll_wait->held[poll_wait->pins++] =
            (struct aether_poll_pin){.slot = slot, .release = release_pin};
    } else {
        __aether_poll_fallback();
    }
    __aether_signal_release();
    return pinned;
}

void __aether_poll_end(struct aether_poll_wait *wait) {
    __aether_signal_hold();
    poll_wait = wait->previous;
    for (size_t i = 0; i < wait->pins; ++i) {
        struct aether_poll_pin *pin = &wait->held[i];
        if (pin->release != NULL)
            pin->release(pin->slot);
        else if (pin->slot != NULL)
            release(pin->slot, false);
        else {
            (void)aether_unmap(0, (uintptr_t)pin->mapping, pin->size);
            (void)aether_destroy_handle(pin->memory);
        }
    }
    if (wait->words != wait->local_words)
        ufree(wait->words);
    if (wait->addresses.capacity != 0)
        uhashmap_destroy(&wait->addresses);
    if (wait->held != wait->local_pins)
        ufree(wait->held);
    __aether_signal_release();
}

int __aether_poll_sleep(struct aether_poll_wait *wait, uint64_t deadline,
                        uint64_t notified) {
    /* A timer of ours comes due at its own time, and the wait ends then: a
     * timer is something to wait on rather than something to ask about over
     * and over. */
    if (wait->deadline != 0 && wait->deadline < deadline)
        deadline = wait->deadline;
    /* A descriptor with nothing to wait on is asked about again a millisecond
     * later: it is the one kind of descriptor whose readiness this library
     * cannot hear about. A wait with no descriptor at all is not that case --
     * there is nothing to hear about and nothing to ask -- so it waits out its
     * deadline in one go. */
    if (wait->fallback) {
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        uint64_t next = now + UINT64_C(1000000);
        if (next > now && next < deadline)
            deadline = next;
    }
    __aether_signal_hold();
    int result =
        __aether_signal_notified() != notified ? AETHER_INTERRUPTED
        : wait->count != 0
            ? aether_futex_wait_many(wait->words, wait->count, deadline)
            : aether_wait_queues(NULL, 0, deadline);
    __aether_signal_release();
    return __aether_signal_notified() != notified ? AETHER_INTERRUPTED : result;
}

void __aether_stream_fork(void) {
    poll_wait = NULL;
    ulock_init(&slots_lock);
    for (size_t index = 0; index < STREAM_SLOTS; ++index)
        slots[index] = (struct stream_slot){0};
}

/* The ring of a stream, mapped here, or `RING_ABSENT` when there is not one to
   be had. Asked once per slot: a socket that is not connected has no ring yet,
   and asking again on every byte is asking the question this file exists to
   stop asking. */
static struct aether_ring *ring_acquire(struct stream_slot *slot,
                                        int descriptor, uint32_t direction) {
    if (slot->ring != NULL)
        return slot->ring == RING_ABSENT ? NULL : slot->ring;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = direction == POLL_STATE_DIRECTION
                         ? AETHER_POSIX_POLL_STATE
                         : AETHER_POSIX_STREAM_RING,
        .arguments = {(uint64_t)(uint32_t)descriptor,
                      direction == POLL_STATE_DIRECTION ? 0 : direction}};
    aether_handle_t memory = 0;
    if (__aether_posix_request(&control, 0, 0, NULL, &memory) != 0 ||
        memory == 0)
        return NULL;
    size_t size = (size_t)control.arguments[0];
    if (size < (direction == POLL_STATE_DIRECTION
                    ? sizeof(struct aether_posix_poll_state)
                    : sizeof(struct aether_ring))) {
        (void)aether_destroy_handle(memory);
        return NULL;
    }
    int64_t address = aether_map_any(
        0, (uint64_t)memory, 0, size,
        AETHER_PROT_READ |
            (direction == POLL_STATE_DIRECTION ? 0 : AETHER_PROT_WRITE));
    if (address < 0) {
        (void)aether_destroy_handle(memory);
        return NULL;
    }
    struct aether_ring *ring = (struct aether_ring *)(uintptr_t)address;
    /* A ring whose header is not one of this version is not one this file can
       move bytes through, and the request path is what it was before. */
    if (direction != POLL_STATE_DIRECTION &&
        atomic_load_explicit(&ring->version, memory_order_relaxed) !=
            AETHER_RING_VERSION) {
        (void)aether_unmap(0, (uint64_t)address, size);
        (void)aether_destroy_handle(memory);
        return NULL;
    }
    slot->ring = ring;
    slot->memory = memory;
    slot->size = size;
    lock();
    slot->published = true;
    unlock();
    return ring;
}

/* A lock left set by an end that is gone.
 *
 * The lock is in memory both ends share, so an end that dies inside its
 * critical section leaves it set with nobody to clear it and the other end
 * waits for ever. The one who can tell is the waiter: the service says when an
 * end is over (`ended`), and an end that is over cannot be inside the ring. So
 * a reader clears a lock left set once every writer is gone, and a writer once
 * every reader is -- before that the lock is one somebody alive is holding,
 * which is the ordinary case. */
static void revive(struct aether_ring *ring, uint32_t gone) {
    if ((atomic_load_explicit(&ring->ended, memory_order_relaxed) & gone) == 0)
        return;
    if (atomic_exchange_explicit(&ring->lock, 0, memory_order_release) != 0)
        (void)aether_futex_wake((const uint32_t *)&ring->lock, AETHER_RING_ALL);
}

static inline void ring_copy(unsigned char *bytes, size_t capacity,
                             size_t offset, const struct iovec *parts,
                             size_t skip, size_t amount, bool writing) {
    while (amount != 0) {
        while (skip >= parts->iov_len) {
            skip -= parts->iov_len;
            ++parts;
        }
        size_t count = parts->iov_len - skip;
        if (count > amount)
            count = amount;
        if (count > capacity - offset)
            count = capacity - offset;
        unsigned char *buffer = (unsigned char *)parts->iov_base + skip;
        if (writing)
            memcpy(bytes + offset, buffer, count);
        else
            memcpy(buffer, bytes + offset, count);
        skip += count;
        amount -= count;
        offset += count;
        if (offset == capacity)
            offset = 0;
    }
}

/* One read out of a mapped ring, in the order the server's own read uses.
 *
 * The word this loop sleeps on is read before the state it is about and before
 * the lock, which is what lets the server say a stream is over without taking
 * the lock -- it has to be able to, because a program can be stopped inside a
 * critical section and leave the word set for good. Read the word first and the
 * state after, and a change made in between is one the wait refuses to sleep
 * through rather than one that is missed. */
static int ring_read(struct aether_ring *ring, const struct iovec *parts,
                     size_t size, bool nonblock, ssize_t *actual, int *error) {
    for (;;) {
        uint32_t seen =
            atomic_load_explicit(&ring->waiting, memory_order_relaxed);
        revive(ring, AETHER_RING_WRITERS);
        aether_ring_lock(ring);
        uint32_t used = ring->used;
        /* A message queued here is one a reader must not walk past: it carries
           descriptors and control data that only the server can install. */
        if (atomic_load_explicit(&ring->messages, memory_order_relaxed) != 0) {
            aether_ring_unlock(ring);
            return 1;
        }
        if (used != 0) {
            uint32_t capacity = ring->capacity;
            uint32_t head = ring->begin;
            size_t amount = used < size ? used : size;
            unsigned char *bytes = (unsigned char *)ring + ring->offset;
            ring_copy(bytes, capacity, head, parts, 0, amount, false);
            ring->begin = (uint32_t)((head + amount) % capacity);
            ring->used = (uint32_t)(used - amount);
            aether_ring_unlock(ring);
            /* Room appeared, which is what a writer asleep on a full ring is
               waiting for. */
            aether_ring_notify(&ring->space);
            *actual = (ssize_t)amount;
            *error = 0;
            return 0;
        }
        uint32_t ended =
            atomic_load_explicit(&ring->ended, memory_order_relaxed);
        aether_ring_unlock(ring);
        /* Every writer gone is the end of the file, and a read at the end
           answers nothing rather than waiting. */
        if ((ended & (AETHER_RING_WRITERS | AETHER_RING_FORWARD_SHUT)) != 0) {
            *actual = 0;
            *error = 0;
            return 0;
        }
        if (nonblock) {
            *actual = 0;
            *error = EAGAIN;
            return 0;
        }
        uint64_t nonrestart = __aether_signal_nonrestart();
        if (aether_ring_wait(&ring->waiting, seen) == AETHER_INTERRUPTED &&
            __aether_signal_nonrestart() != nonrestart) {
            *actual = 0;
            *error = EINTR;
            return 0;
        }
    }
}

/* One write into a mapped ring, on the same terms as the read above.
 *
 * A write no larger than the ring's atomic size waits for room for the whole of
 * it, because a record has to arrive whole or not at all; a larger one is
 * allowed to be short, because waiting for room for a size that would not fit
 * in a ring anyway is waiting for a program that is waiting for this one. */
static int ring_write(struct aether_ring *ring, const struct iovec *parts,
                      size_t size, bool nonblock, ssize_t *actual, int *error) {
    size_t done = 0;
    for (;;) {
        uint32_t seen =
            atomic_load_explicit(&ring->space, memory_order_relaxed);
        revive(ring, AETHER_RING_READERS);
        aether_ring_lock(ring);
        if (atomic_load_explicit(&ring->metadata, memory_order_acquire) != 0) {
            aether_ring_unlock(ring);
            if (done == 0)
                return 1;
            *actual = (ssize_t)done;
            *error = 0;
            return 0;
        }
        uint32_t used = ring->used;
        uint32_t capacity = ring->capacity;
        uint32_t ended =
            atomic_load_explicit(&ring->ended, memory_order_relaxed);
        /* A write to a stream nobody reads fails whether or not there is room:
           what the far end has stopped doing is reading, and the room is room
           nobody will make by reading. */
        if ((ended & (AETHER_RING_READERS | AETHER_RING_FORWARD_SHUT)) != 0) {
            aether_ring_unlock(ring);
            *actual = (ssize_t)done;
            *error = done != 0 ? 0 : EPIPE;
            return 0;
        }
        size_t room = capacity - used;
        size_t remaining = size - done;
        if (room != 0 &&
            (size > AETHER_RING_ATOMIC_SIZE || room >= remaining)) {
            size_t amount = room < remaining ? room : remaining;
            size_t tail = ((size_t)ring->begin + used) % capacity;
            unsigned char *bytes = (unsigned char *)ring + ring->offset;
            ring_copy(bytes, capacity, tail, parts, done, amount, true);
            ring->used = (uint32_t)(used + amount);
            atomic_fetch_add_explicit(&ring->written, amount,
                                      memory_order_relaxed);
            aether_ring_unlock(ring);
            aether_ring_notify(&ring->waiting);
            done += amount;
            if (done == size || nonblock) {
                *actual = (ssize_t)done;
                *error = 0;
                return 0;
            }
            continue;
        }
        aether_ring_unlock(ring);
        if (nonblock) {
            *actual = (ssize_t)done;
            *error = done != 0 ? 0 : EAGAIN;
            return 0;
        }
        uint64_t nonrestart = __aether_signal_nonrestart();
        if (aether_ring_wait(&ring->space, seen) == AETHER_INTERRUPTED &&
            (done != 0 || __aether_signal_nonrestart() != nonrestart)) {
            *actual = (ssize_t)done;
            *error = done != 0 ? 0 : EINTR;
            return 0;
        }
    }
}

static int stream_io(int descriptor, const struct iovec *parts, size_t size,
                     bool writing, bool socket_only, bool nonblock,
                     ssize_t *actual) {
    if (size == 0) {
        *actual = 0;
        return 0;
    }
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0)
        return -1;
    if (socket_only &&
        (snapshot.status_flags & AETHER_POSIX_STREAM_SOCKET) == 0)
        return -1;
    if (!writing && (snapshot.status_flags & AETHER_POSIX_READ) != 0 &&
        (snapshot.status_flags & AETHER_POSIX_DIRECT_POLL) != 0 &&
        (__atomic_load_n(&__aether_view()->descriptors[descriptor].poll.events,
                         __ATOMIC_ACQUIRE) &
         AETHER_POSIX_POLL_EOF) != 0) {
        *actual = 0;
        return 0;
    }
    /* A pipe end or a socket end is a ring; a file, a device and a terminal are
       not, and the request path is what moves their bytes. */
    if ((snapshot.status_flags & AETHER_POSIX_SHARED_RING) == 0 ||
        snapshot.object == 0)
        return -1;
    uint32_t direction = writing ? AETHER_POSIX_STREAM_RING_WRITE
                                 : AETHER_POSIX_STREAM_RING_READ;
    struct stream_slot temporary;
    struct stream_slot *slot =
        acquire(snapshot.inode, snapshot.object, direction, &temporary);
    struct aether_ring *ring = ring_acquire(slot, descriptor, direction);
    int error = 0;
    int answered = 0;
    if (ring != NULL) {
        nonblock |= (snapshot.status_flags & AETHER_POSIX_NONBLOCK) != 0;
        answered = writing
                       ? ring_write(ring, parts, size, nonblock, actual, &error)
                       : ring_read(ring, parts, size, nonblock, actual, &error);
    }
    release(slot, slot == &temporary);
    if (ring == NULL || answered != 0)
        return -1;
    return error;
}

int __aether_stream_read(int descriptor, void *buffer, size_t size,
                         ssize_t *actual) {
    struct iovec part = {buffer, size};
    return stream_io(descriptor, &part, size, false, false, false, actual);
}

int __aether_stream_write(int descriptor, const void *buffer, size_t size,
                          ssize_t *actual) {
    struct iovec part = {(void *)buffer, size};
    return stream_io(descriptor, &part, size, true, false, false, actual);
}

int __aether_stream_message(int descriptor, const struct msghdr *message,
                            int flags, bool writing, ssize_t *actual) {
    int allowed = MSG_DONTWAIT | (writing ? MSG_NOSIGNAL : MSG_CMSG_CLOEXEC);
    size_t count = message->msg_iovlen;
    if ((flags & ~allowed) != 0 || message->msg_name != NULL ||
        (writing && message->msg_controllen != 0) || message->msg_iov == NULL ||
        count > STREAM_IOV_MAX)
        return -1;
    struct iovec parts[STREAM_IOV_MAX];
    size_t size = 0;
    for (size_t index = 0; index < count; ++index) {
        parts[index] = message->msg_iov[index];
        if (parts[index].iov_len >= AETHER_POSIX_TRANSFER_MAX - size) {
            size = AETHER_POSIX_TRANSFER_MAX;
            break;
        }
        size += parts[index].iov_len;
    }
    if (size == 0)
        return -1;
    return stream_io(descriptor, parts, size, writing, true,
                     (flags & MSG_DONTWAIT) != 0, actual);
}

int __aether_stream_pending(int descriptor, int *pending) {
    struct aether_posix_snapshot snapshot;
    int error = __aether_posix_state((uint32_t)descriptor, &snapshot);
    if (error != 0)
        return error;
    if (snapshot.object == 0)
        return EBADF;
    if ((snapshot.status_flags & AETHER_POSIX_SHARED_RING) == 0 ||
        (snapshot.status_flags & AETHER_POSIX_DATAGRAM) != 0)
        return -1;
    const uint32_t direction = AETHER_POSIX_STREAM_RING_READ;
    struct stream_slot temporary;
    struct stream_slot *slot =
        acquire(snapshot.inode, snapshot.object, direction, &temporary);
    struct aether_ring *ring = ring_acquire(slot, descriptor, direction);
    if (ring == NULL) {
        release(slot, slot == &temporary);
        return -1;
    }
    *pending = (int)atomic_load_explicit(&ring->used, memory_order_acquire);
    release(slot, slot == &temporary);
    return 0;
}

/* Map on the first readiness probe so an idle stream's later polls stay local.
   These predicates match posix_pipe_poll_fd. */
int __aether_stream_readiness(int descriptor, uint32_t direction, int *ready,
                              int *hangup) {
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0)
        return -1;
    if ((snapshot.status_flags &
         (AETHER_POSIX_SHARED_RING |
          (direction == 0 ? AETHER_POSIX_SHARED_INBOX : 0))) == 0 ||
        snapshot.object == 0)
        return -1;
    struct stream_slot temporary;
    struct stream_slot *slot =
        acquire(snapshot.inode, snapshot.object, direction, &temporary);
    struct aether_ring *ring = ring_acquire(slot, descriptor, direction);
    if (ring == NULL) {
        release(slot, slot == &temporary);
        return -1;
    }
    __aether_signal_hold();
    bool pinned = poll_pin_available();
    if (pinned) {
        _Atomic uint32_t *word = direction ? &ring->space : &ring->waiting;
        poll_word((const uint32_t *)word, aether_ring_arm(word));
        poll_wait->held[poll_wait->pins++] =
            (struct aether_poll_pin){.slot = slot == &temporary ? NULL : slot,
                                     .mapping = ring,
                                     .size = slot->size,
                                     .memory = slot->memory};
    } else
        __aether_poll_fallback();
    uint32_t used = atomic_load_explicit(&ring->used, memory_order_acquire);
    uint32_t ended = atomic_load_explicit(&ring->ended, memory_order_acquire);
    if (direction == AETHER_POSIX_STREAM_RING_WRITE) {
        *ready = used < ring->capacity || (ended & AETHER_RING_READERS) != 0;
    } else {
        *ready =
            used != 0 || (ended & AETHER_RING_WRITERS) != 0 ||
            atomic_load_explicit(&ring->messages, memory_order_relaxed) != 0;
    }
    if (ended & AETHER_RING_FORWARD_SHUT)
        *ready = 1;
    if (hangup != NULL) {
        uint32_t both = AETHER_RING_FORWARD_SHUT | AETHER_RING_REVERSE_SHUT;
        uint32_t read_shut =
            direction ? AETHER_RING_REVERSE_SHUT : AETHER_RING_FORWARD_SHUT;
        *hangup = ((ended & both) == both ? AETHER_POSIX_POLL_HANGUP : 0) |
                  (ended & read_shut ? AETHER_POSIX_POLL_READ_HANGUP : 0);
    }
    __aether_signal_release();
    if (!pinned)
        release(slot, slot == &temporary);
    return 0;
}

int __aether_socket_readiness(int descriptor, int writing, int *ready,
                              int *hangup, int *failed) {
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0 ||
        snapshot.object == 0)
        return -1;
    if ((snapshot.status_flags & AETHER_POSIX_DIRECT_POLL) != 0) {
        const struct aether_posix_view *view = __aether_view();
        const struct aether_posix_poll_state *state =
            &view->descriptors[descriptor].poll;
        __aether_poll_word(&state->sequence);
        uint32_t events = __atomic_load_n(&state->events, __ATOMIC_ACQUIRE);
        *ready = (events & (writing ? AETHER_POSIX_POLL_WRITABLE
                                    : AETHER_POSIX_POLL_READABLE)) != 0;
        if (hangup != NULL)
            *hangup = events & (AETHER_POSIX_POLL_HANGUP |
                                AETHER_POSIX_POLL_READ_HANGUP |
                                AETHER_POSIX_POLL_PRIORITY);
        if (failed != NULL)
            *failed = (events & AETHER_POSIX_POLL_ERROR) != 0;
        return 0;
    }
    if ((snapshot.status_flags & AETHER_POSIX_SHARED_POLL) == 0)
        return -1;
    struct stream_slot temporary;
    struct stream_slot *slot = acquire(snapshot.inode, snapshot.object,
                                       POLL_STATE_DIRECTION, &temporary);
    struct aether_posix_poll_state *state =
        (void *)ring_acquire(slot, descriptor, POLL_STATE_DIRECTION);
    if (state == NULL) {
        release(slot, slot == &temporary);
        return -1;
    }
    __aether_signal_hold();
    bool pinned = poll_pin_available();
    if (pinned) {
        __aether_poll_word(&state->sequence);
        poll_wait->held[poll_wait->pins++] =
            (struct aether_poll_pin){.slot = slot == &temporary ? NULL : slot,
                                     .mapping = state,
                                     .size = slot->size,
                                     .memory = slot->memory};
    } else
        __aether_poll_fallback();
    uint32_t events = __atomic_load_n(&state->events, __ATOMIC_ACQUIRE);
    *ready = (events & (writing ? AETHER_POSIX_POLL_WRITABLE
                                : AETHER_POSIX_POLL_READABLE)) != 0;
    if (hangup != NULL)
        *hangup =
            events & (AETHER_POSIX_POLL_HANGUP | AETHER_POSIX_POLL_READ_HANGUP);
    if (failed != NULL)
        *failed = (events & AETHER_POSIX_POLL_ERROR) != 0;
    __aether_signal_release();
    if (!pinned)
        release(slot, slot == &temporary);
    return 0;
}

/* Use the same notification generations as posix_pipe_stamp. */
int __aether_stream_stamp(int descriptor, uint64_t *stamp,
                          uint64_t *write_stamp) {
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0 ||
        snapshot.object == 0 ||
        (snapshot.status_flags &
         (AETHER_POSIX_SHARED_RING | AETHER_POSIX_SHARED_INBOX |
          AETHER_POSIX_SHARED_POLL)) == 0)
        return -1;
    if ((snapshot.status_flags & AETHER_POSIX_SHARED_RING) == 0 &&
        (snapshot.status_flags & AETHER_POSIX_SHARED_POLL) != 0) {
        if ((snapshot.status_flags & AETHER_POSIX_DIRECT_POLL) != 0) {
            const struct aether_posix_view *view = __aether_view();
            const struct aether_posix_poll_state *state =
                &view->descriptors[descriptor].poll;
            *stamp = (uint64_t)__atomic_load_n(&state->read_sequence,
                                               __ATOMIC_ACQUIRE) +
                     1;
            *write_stamp = (uint64_t)__atomic_load_n(&state->write_sequence,
                                                     __ATOMIC_ACQUIRE) +
                           1;
            return 0;
        }
        struct stream_slot temporary;
        struct stream_slot *slot = acquire(snapshot.inode, snapshot.object,
                                           POLL_STATE_DIRECTION, &temporary);
        struct aether_posix_poll_state *state =
            (void *)ring_acquire(slot, descriptor, POLL_STATE_DIRECTION);
        if (state == NULL) {
            release(slot, slot == &temporary);
            return -1;
        }
        *stamp =
            (uint64_t)__atomic_load_n(&state->read_sequence, __ATOMIC_ACQUIRE) +
            1;
        *write_stamp = (uint64_t)__atomic_load_n(&state->write_sequence,
                                                 __ATOMIC_ACQUIRE) +
                       1;
        release(slot, slot == &temporary);
        return 0;
    }
    uint64_t stamps[2] = {0};
    for (uint32_t direction = 0; direction < 2; ++direction) {
        if (direction != 0 &&
            (snapshot.status_flags & AETHER_POSIX_SHARED_RING) == 0)
            continue;
        uint32_t access = direction == AETHER_POSIX_STREAM_RING_READ
                              ? AETHER_POSIX_READ
                              : AETHER_POSIX_WRITE;
        if ((snapshot.status_flags & access) == 0)
            continue;
        struct stream_slot temporary;
        struct stream_slot *slot =
            acquire(snapshot.inode, snapshot.object, direction, &temporary);
        struct aether_ring *ring = ring_acquire(slot, descriptor, direction);
        if (ring == NULL) {
            release(slot, slot == &temporary);
            return -1;
        }
        stamps[direction] = aether_ring_stamp(
            direction == AETHER_POSIX_STREAM_RING_READ ? &ring->waiting
                                                       : &ring->space);
        release(slot, slot == &temporary);
    }
    *stamp = stamps[0];
    *write_stamp = stamps[1];
    return 0;
}
