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
#include <sys/types.h>

#include <aether/posix.h>
#include <aether/ring.h>
#include <aether/syscall.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-stream.h"
#include "signal-session.h"

/* How many streams one program keeps a ring mapped for at once. A program
   reads and writes a handful of descriptors; one with more open than this pays
   a request to fetch a ring again rather than a mapping that is never used. */
#define STREAM_SLOTS 8U

/* The ring's question has been asked and the answer was no. */
#define RING_ABSENT ((struct aether_ring *)1)

struct stream_slot {
    bool busy;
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
static _Atomic bool slots_lock;

/* A handler runs on the frame it interrupted, so one that reads or writes --
   and so asks for this lock -- would wait for a frame that cannot run until
   the handler returns. See the gate's declaration for the pair used here. */
static void lock(void) {
    __aether_signal_hold();
    while (atomic_exchange_explicit(&slots_lock, true, memory_order_acquire))
        (void)aether_yield();
}

static void unlock(void) {
    atomic_store_explicit(&slots_lock, false, memory_order_release);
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

/* The slot this descriptor's ring is kept in, taken and marked busy. A slot
   that is in use by another thread is left alone: what it holds is the same
   ring only by coincidence of the object number, and a thread's mapping is not
   another's to give up. A program with every slot busy gets a temporary one,
   which is disposed of when this call is done with it. */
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
        if (slot->busy)
            continue;
        if (slot->stream == stream && slot->object == object &&
            slot->direction == direction) {
            selected = slot;
            break;
        }
        if (slot->stream == 0) {
            if (empty == NULL)
                empty = slot;
        } else if (occupied == NULL) {
            occupied = slot;
        }
    }
    if (selected == NULL)
        selected = empty != NULL ? empty : occupied;
    if (selected == NULL) {
        unlock();
        *temporary = (struct stream_slot){.busy = true,
                                          .stream = stream,
                                          .object = object,
                                          .direction = direction};
        return temporary;
    }
    bool reuse = selected->stream == stream && selected->object == object &&
                 selected->direction == direction;
    selected->busy = true;
    selected->stream = stream;
    selected->object = object;
    selected->direction = direction;
    unlock();
    /* Giving up the ring a slot held for another stream is a mapping and a
       handle to let go of, and both are system calls: done with the lock given
       back, and safe because the slot is marked busy and nobody else will reach
       what is being given up. */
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
    slot->busy = false;
    unlock();
}

/* The ring already mapped here for this stream, or null. Nothing is asked for
   and nothing is mapped: what this finds is what an earlier read or write of
   the same stream left behind, which is what makes it free. */
static struct aether_ring *ring_peek(uint64_t stream, uint64_t object,
                                     uint32_t direction) {
    struct aether_ring *ring = NULL;
    lock();
    for (size_t index = 0; index < STREAM_SLOTS; ++index) {
        struct stream_slot *slot = &slots[index];
        if (slot->busy || slot->stream != stream || slot->object != object ||
            slot->direction != direction)
            continue;
        if (slot->ring != RING_ABSENT)
            ring = slot->ring;
        break;
    }
    unlock();
    return ring;
}

void __aether_stream_fork(void) {
    atomic_store_explicit(&slots_lock, false, memory_order_relaxed);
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
        .operation = AETHER_POSIX_STREAM_RING,
        .arguments = {(uint64_t)(uint32_t)descriptor, direction}};
    aether_handle_t memory = 0;
    if (__aether_posix_request(&control, 0, 0, NULL, &memory) != 0 ||
        memory == 0)
        return NULL;
    size_t size = (size_t)control.arguments[0];
    if (size < sizeof(struct aether_ring)) {
        (void)aether_destroy_handle(memory);
        return NULL;
    }
    int64_t address = aether_map_any(0, (uint64_t)memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle(memory);
        return NULL;
    }
    struct aether_ring *ring = (struct aether_ring *)(uintptr_t)address;
    /* A ring whose header is not one of this version is not one this file can
       move bytes through, and the request path is what it was before. */
    if (atomic_load_explicit(&ring->version, memory_order_relaxed) !=
        AETHER_RING_VERSION) {
        (void)aether_unmap(0, (uint64_t)address, size);
        (void)aether_destroy_handle(memory);
        return NULL;
    }
    slot->ring = ring;
    slot->memory = memory;
    slot->size = size;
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

/* One read out of a mapped ring, in the order the server's own read uses.
 *
 * The word this loop sleeps on is read before the state it is about and before
 * the lock, which is what lets the server say a stream is over without taking
 * the lock -- it has to be able to, because a program can be stopped inside a
 * critical section and leave the word set for good. Read the word first and the
 * state after, and a change made in between is one the wait refuses to sleep
 * through rather than one that is missed. */
static int ring_read(struct aether_ring *ring, unsigned char *buffer,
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
            size_t first = capacity - head;
            if (first > amount)
                first = amount;
            unsigned char *bytes = (unsigned char *)ring + ring->offset;
            memcpy(buffer, bytes + head, first);
            memcpy(buffer + first, bytes, amount - first);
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
        if ((ended & AETHER_RING_WRITERS) != 0) {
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
static int ring_write(struct aether_ring *ring, const unsigned char *buffer,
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
        if ((ended & AETHER_RING_READERS) != 0) {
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
            size_t first = capacity - tail;
            if (first > amount)
                first = amount;
            unsigned char *bytes = (unsigned char *)ring + ring->offset;
            memcpy(bytes + tail, buffer + done, first);
            memcpy(bytes, buffer + done + first, amount - first);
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

static int stream_io(int descriptor, void *buffer, size_t size, bool writing,
                     ssize_t *actual) {
    if (size == 0) {
        *actual = 0;
        return 0;
    }
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0)
        return -1;
    /* A pipe end or a socket end is a ring; a file, a device and a terminal are
       not, and the request path is what moves their bytes. */
    if ((snapshot.status_flags & AETHER_POSIX_MESSAGE) == 0 ||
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
        bool nonblock = (snapshot.status_flags & AETHER_POSIX_NONBLOCK) != 0;
        answered =
            writing ? ring_write(ring, buffer, size, nonblock, actual, &error)
                    : ring_read(ring, buffer, size, nonblock, actual, &error);
    }
    release(slot, slot == &temporary);
    if (ring == NULL || answered != 0)
        return -1;
    return error;
}

int __aether_stream_read(int descriptor, void *buffer, size_t size,
                         ssize_t *actual) {
    return stream_io(descriptor, buffer, size, false, actual);
}

int __aether_stream_write(int descriptor, const void *buffer, size_t size,
                          ssize_t *actual) {
    return stream_io(descriptor, (void *)buffer, size, true, actual);
}

int __aether_stream_pending(int descriptor, int *pending) {
    struct aether_posix_snapshot snapshot;
    int error = __aether_posix_state((uint32_t)descriptor, &snapshot);
    if (error != 0)
        return error;
    if (snapshot.object == 0)
        return EBADF;
    if ((snapshot.status_flags & AETHER_POSIX_MESSAGE) == 0)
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

/* The two questions a poll asks, answered out of the ring.
 *
 * The predicates are the server's own -- `posix_pipe_poll_fd` and the two
 * things it asks, `writes_ended`/`reads_ended` and the message count -- read
 * out of the same header the server reads them from, so an answer here is the
 * answer a request would bring rather than a guess at one. The one difference
 * is deliberate and is what `ring_publish` says: the server counts a write in
 * flight as "the writers are not gone yet", and a program cannot see that
 * count. What it costs is a poll that comes back "not ready" once more before
 * such a write lands, which is the resolution a poll already has -- a poll
 * answers for an instant, and the caller asks again about the one after it.
 *
 * A ring this program has not mapped is not asked for: fetching one is a
 * request, and a poll that makes a request to avoid making a request has paid
 * for its answer twice. So the first poll of a descriptor is the server's, and
 * every poll after that descriptor has been read or written is the ring's. */
int __aether_stream_readiness(int descriptor, uint32_t direction, int *ready) {
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0)
        return -1;
    if ((snapshot.status_flags & AETHER_POSIX_MESSAGE) == 0 ||
        snapshot.object == 0)
        return -1;
    struct aether_ring *ring =
        ring_peek(snapshot.inode, snapshot.object, direction);
    if (ring == NULL)
        return -1;
    uint32_t used = atomic_load_explicit(&ring->used, memory_order_relaxed);
    uint32_t ended = atomic_load_explicit(&ring->ended, memory_order_relaxed);
    if (direction == AETHER_POSIX_STREAM_RING_WRITE) {
        *ready = used < ring->capacity || (ended & AETHER_RING_READERS) != 0;
    } else {
        *ready =
            used != 0 || (ended & AETHER_RING_WRITERS) != 0 ||
            atomic_load_explicit(&ring->messages, memory_order_relaxed) != 0;
    }
    return 0;
}
