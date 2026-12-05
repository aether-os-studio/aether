#include "inet.h"
#include "pipe.h"
#include "files.h"
#include "sessions.h"
#include <aether/ambus.h>
#include <aether/ring.h>
#include <aether/stream.h>
#include <aether/string.h>
#include <aether/syscall.h>

/* How much of a tag names a session. */
#define SESSION_ID_BITS 20U
#define SESSION_ID_LIMIT ((size_t)(UINT64_C(1) << SESSION_ID_BITS) - 1U)
#define PIPE_CAPACITY AETHER_STREAM_MAX_TRANSFER
#define PIPE_ATOMIC_SIZE AETHER_RING_ATOMIC_SIZE
#define SESSION_TAG (UINT64_C(1) << 63)
#define RESPONSE_TIMEOUT UINT64_C(1000000000)

/* How big a page is, as this service was told when it started. */
static uint32_t ring_page;

/* A stream: the ring the bytes sit in, and the two ends of it. */
struct posix_pipe {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_pipe_end *reader;
    struct posix_pipe_end *writer;
    aether_handle_t memory;
    /* The ring's header, as it is here, and the bytes it describes. */
    struct aether_ring *header;
    unsigned char *buffer;
    size_t size;
    /* Requests connected to this stream. */
    size_t references;
    /* Requests in flight through this stream, a direction each. */
    unsigned int readers;
    unsigned int writers;
    uint64_t next_message;
    /* Whether this stream has been collected and given back. */
    bool collected;
};

/* The ring's own lock, held for every read and write of its header and of the
 * bytes behind it. */
static void ring_lock(struct posix_pipe *pipe) {
    aether_ring_lock(pipe->header);
}

static void ring_unlock(struct posix_pipe *pipe) {
    aether_ring_unlock(pipe->header);
}

void posix_pipe_socket_options(struct posix_pipe_end *end, uint32_t options) {
    if (end == NULL || end->reads == NULL)
        return;
    uint32_t metadata =
        (options & (POSIX_SOCKET_PASSCRED | POSIX_SOCKET_TIMESTAMP)) != 0
            ? AETHER_RING_METADATA
            : 0;
    atomic_store_explicit(&end->reads->header->metadata, metadata,
                          memory_order_release);
}

/* Tell the ends of a ring that a byte has gone in or come out. */
/* The pool the rings live in, declared here because the lock it carries is
 * also what says a ring a turn is holding is still there. See `ring_moved`. */
static struct session_pool ring_pool;

static void ring_moved(struct posix_pipe *pipe, bool added) {
    /* The memory a ring lives in is given back by `collect`, by whichever turn
     * closes the last of its ends, and this is a turn that is not that one:
     * what it holds is a pointer to the ring and nothing that keeps the ring
     * there. */
    ulock_lock(&ring_pool.lock);
    bool live = !pipe->collected && pipe->header != NULL;
    if (live)
        aether_ring_notify(added ? &pipe->header->waiting
                                 : &pipe->header->space);
    ulock_unlock(&ring_pool.lock);
}

struct pipe_session {
    /* First, because the pool's list runs through it and a pointer to one is a
     * pointer to the other. */
    struct session_link link;
    struct posix_pipe_end *end;
    uint64_t tag;
    aether_handle_t channel;
    aether_handle_t reply;
    aether_handle_t payload;
    uint64_t payload_offset;
    size_t length;
    size_t done;
    uint64_t cookie;
    uint64_t deadline;
    uint32_t operation;
    uint32_t flags;
    int status;
    bool pending;
    bool responding;
    /* Which way this request moves bytes, which is a property of the request
     * and not of the end it is for: the same socket end is read from by one
     * request and written to by another, and it is only because a request is
     * one direction that the bytes have an unambiguous place to go. */
    bool reading;
};

/* A message that has been sent and not yet received: where its bytes start, how
 * many of them there are, and what travels with them. */
struct pipe_message {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_pipe *ring;
    uint64_t start;
    uint64_t order;
    size_t length;
    size_t control_length;
    unsigned int count;
    struct posix_description *descriptors[AETHER_POSIX_MESSAGE_FD_MAX];
    unsigned char control[AETHER_POSIX_MESSAGE_CONTROL_MAX];
    uint32_t sender;
    uint32_t uid;
    uint32_t gid;
    /* Netlink messages also carry the multicast group they arrived on. */
    struct posix_message_source source;
    bool source_known;
    struct posix_unix_address unix_source;
    size_t unix_source_length;
    uint64_t arrived;
};

struct message_header {
    uint64_t length;
    int32_t level;
    int32_t type;
};

struct message_credentials {
    struct message_header header;
    int32_t pid;
    uint32_t uid;
    uint32_t gid;
    uint32_t padding;
};

static int message_control_copy(const unsigned char *source, size_t length,
                                unsigned char *target, size_t *used) {
    *used = 0;
    for (size_t offset = 0; offset < length;) {
        if (length - offset < sizeof(struct message_header))
            return AETHER_INVALID;
        struct message_header header;
        memcpy(&header, source + offset, sizeof(header));
        if (header.length < sizeof(header) || header.length > length - offset)
            return AETHER_INVALID;
        size_t aligned = ((size_t)header.length + 7U) & ~(size_t)7U;
        /* Credentials are supplied from the authenticated process record. */
        if (header.level != 1 || header.type != 2) {
            if (aligned > AETHER_POSIX_MESSAGE_CONTROL_MAX - *used)
                return AETHER_INVALID;
            memset(target + *used, 0, aligned);
            memcpy(target + *used, source + offset, (size_t)header.length);
            *used += aligned;
        } else if (header.length != 28U) {
            return AETHER_INVALID;
        }
        if (aligned > length - offset)
            break;
        offset += aligned;
    }
    return AETHER_OK;
}

/* How many messages may be waiting at once, over every stream. */
/* The messages that are waiting, the streams, and the ends of them: three pools
 * rather than three tables, for the reason `sessions.h` gives. */
static struct session_pool message_pool;
static struct session_pool end_pool;

/* How many of each a chunk holds when a pool runs dry. */
#define RING_CHUNK 8U
/* The requests this service has taken. */
static struct session_pool sessions;

/* Whether the walk in `posix_pipe_poll` has anything to do before its next
 * scheduled turn. */
static _Atomic uint32_t sessions_dirty;

static aether_handle_t queue;
static uintptr_t queue_mapping;
static uint64_t next_tag = 1;
/* How many turns of the server's loop are left before the channels of the
 * requests in flight are asked about again. */
#define STATUS_INTERVAL 64U
static unsigned int status_countdown;

static uint64_t tag_for(size_t id, bool session) {
    if (next_tag >= (UINT64_C(1) << (63U - SESSION_ID_BITS)))
        return 0;
    return (next_tag++ << SESSION_ID_BITS) | (id + 1) |
           (session ? SESSION_TAG : 0);
}

static size_t tag_id(uint64_t tag) { return (size_t)(tag & SESSION_ID_LIMIT); }

/* Let go of a message: the descriptors it was holding are let go with it, in
 * the order they were sent. */
static void message_release(struct pipe_message *message) {
    if (message->ring == NULL)
        return;
    /* The count the ends of the ring read is told that one fewer message is
     * queued before the message goes: it is what stops a program that is moving
     * bytes itself from walking over a message it cannot see. */
    aether_ring_lock(message->ring->header);
    --message->ring->header->messages;
    aether_ring_unlock(message->ring->header);
    for (unsigned int index = 0; index < message->count; ++index)
        posix_description_put(message->descriptors[index]);
    session_pool_release(&message_pool, message);
}

/* The same, for a caller already walking the pool: what a message was holding
 * is let go and its room goes back, with the pool's lock already held. */
static void message_release_locked(struct pipe_message *message) {
    if (message->ring == NULL) {
        session_pool_release_locked(&message_pool, message);
        return;
    }
    aether_ring_lock(message->ring->header);
    --message->ring->header->messages;
    aether_ring_unlock(message->ring->header);
    for (unsigned int index = 0; index < message->count; ++index)
        posix_description_put(message->descriptors[index]);
    session_pool_release_locked(&message_pool, message);
}

/* Every message on one ring whose bytes have been passed over. */
static void messages_sweep(struct posix_pipe *pipe) {
    /* Asked for and not waited for, like the byte movement this follows: the
     * caller has just given the ring's lock back, and asking for it again could
     * wait on a program that will never give it up. */
    if (!aether_ring_try_lock(pipe->header))
        return;
    uint64_t position =
        atomic_load_explicit(&pipe->header->written, memory_order_relaxed) -
        pipe->header->used;
    aether_ring_unlock(pipe->header);
    ulock_lock(&message_pool.lock);
    for (struct session_link *link = message_pool.live; link != NULL;) {
        struct session_link *next = link->next;
        struct pipe_message *message = (struct pipe_message *)link;
        if (message->ring == pipe && message->start < position)
            message_release_locked(message);
        link = next;
    }
    ulock_unlock(&message_pool.lock);
}

/* The messages queued on a ring that is going away. */
static void messages_forget(struct posix_pipe *pipe) {
    ulock_lock(&message_pool.lock);
    for (struct session_link *link = message_pool.live; link != NULL;) {
        struct session_link *next = link->next;
        struct pipe_message *message = (struct pipe_message *)link;
        if (message->ring == pipe)
            message_release_locked(message);
        link = next;
    }
    ulock_unlock(&message_pool.lock);
}

struct pipe_front {
    struct pipe_message *message;
    uint64_t position;
    uint32_t used;
    size_t plain;
};

/* Snapshot the bytes and ancillary boundary under the same pool lock. */
static struct pipe_front message_front(struct posix_pipe *pipe) {
    ulock_lock(&message_pool.lock);
    ring_lock(pipe);
    struct pipe_front front = {
        .position =
            atomic_load_explicit(&pipe->header->written, memory_order_relaxed) -
            pipe->header->used,
        .used = pipe->header->used,
        .plain = pipe->header->used};
    ring_unlock(pipe);
    for (struct session_link *link = message_pool.live; link != NULL;
         link = link->next) {
        struct pipe_message *message = (struct pipe_message *)link;
        if (message->ring != pipe || message->start < front.position)
            continue;
        uint64_t distance = message->start - front.position;
        if (distance == 0) {
            front.plain = 0;
            /* Empty datagrams share an offset with the following message. */
            if (front.used >= message->length &&
                (front.message == NULL ||
                 message->order < front.message->order))
                front.message = message;
        }
        if (distance < front.plain)
            front.plain = (size_t)distance;
    }
    front.message = session_pool_hold_locked(&message_pool, front.message);
    ulock_unlock(&message_pool.lock);
    return front;
}

static struct pipe_message *message_at_head(struct posix_pipe *pipe) {
    return message_front(pipe).message;
}

/* Whether the ring has a message to hand over now, which is the whole of what a
 * waiting receive is waiting for. */
static bool message_waiting(struct posix_pipe *pipe) {
    struct pipe_message *message = message_at_head(pipe);
    session_pool_put(&message_pool, message);
    return message != NULL;
}

static void ring_dispose(struct posix_pipe *pipe) {
    /* A ring that was claimed and never opened has no memory to give back, but
     * it still has to be given back itself: it came off the pool when it was
     * claimed, and a claim that failed before `ring_open` is a claim that would
     * otherwise hold its slot for the life of the machine. */
    if (pipe->memory != 0) {
        messages_forget(pipe);
        (void)aether_unmap(0, (uintptr_t)pipe->header, pipe->size);
        (void)aether_destroy_handle(pipe->memory);
        pipe->header = NULL;
        pipe->buffer = NULL;
        pipe->memory = 0;
    }
    session_pool_release(&ring_pool, pipe);
}

/* Let go of one of the streams that lists this end. */
static void end_release(struct posix_pipe_end *end, struct posix_pipe *pipe) {
    if (end->reads == pipe)
        end->reads = NULL;
    if (end->writes == pipe)
        end->writes = NULL;
    /* The count of the streams that list this end and the last of them letting
     * it go are one step. */
    ulock_lock(&end_pool.lock);
    bool last = end->streams != 0 && --end->streams == 0;
    if (last)
        session_pool_release_locked(&end_pool, end);
    ulock_unlock(&end_pool.lock);
}

/* Whether a stream's reader is still there to be written to, and whether its
 * writer is still there to be read from. */
static bool reads_ended(const struct posix_pipe *ring) {
    return !ring->reader->open || ring->reader->shut_reads;
}

static bool writes_ended(const struct posix_pipe *ring) {
    return !ring->writer->open || ring->writer->shut_writes;
}

/* Say, in a ring's own header, what the ends of the stream have come to. */
static void ring_publish(struct posix_pipe *pipe) {
    ulock_lock(&ring_pool.lock);
    struct aether_ring *header = pipe->header;
    if (header == NULL || pipe->collected) {
        ulock_unlock(&ring_pool.lock);
        return;
    }
    uint32_t ended = 0;
    if (reads_ended(pipe))
        ended |= AETHER_RING_READERS;
    if (writes_ended(pipe) && pipe->writers == 0)
        ended |= AETHER_RING_WRITERS;
    /* Said without the ring's own lock, which is the one thing about this
     * function that is unlike the rest of this file. */
    aether_ring_publish(header, ended);
    ulock_unlock(&ring_pool.lock);
}

/* A stream is collected when nothing is left that could move a byte through
 * it: both of its ends are closed and no request is connected. */
static void collect(struct posix_pipe *pipe) {
    /* Whether the stream is over and the claim on it are one step: the two ends
     * of a stream belong to two programs, so the closes that make it over
     * arrive as two turns, and each of them walks the streams its own end is
     * on. */
    ulock_lock(&ring_pool.lock);
    bool over = !pipe->collected && pipe->memory != 0 && !pipe->reader->open &&
                !pipe->writer->open && pipe->references == 0;
    if (over)
        pipe->collected = true;
    ulock_unlock(&ring_pool.lock);
    if (!over)
        return;
    struct posix_pipe_end *reader = pipe->reader;
    struct posix_pipe_end *writer = pipe->writer;
    /* The ends are told first -- both of them, since a stream reaches here only
     * with both closed -- and told before the mapping goes, because the words
     * they are told in are the ones about to be given back. */
    ring_publish(pipe);
    /* `ring_dispose` is what makes this slot free for the next stream to claim,
     * so an end that was still pointing at it would come to point at somebody
     * else's ring -- and for a socket end, which the other ring keeps alive
     * past this call, that is the ordinary case rather than a race. */
    end_release(reader, pipe);
    if (writer != reader)
        end_release(writer, pipe);
    ring_dispose(pipe);
}

/* The stream a request moves bytes through. */
static struct posix_pipe *request_pipe(const struct pipe_session *session) {
    return session->reading ? session->end->reads : session->end->writes;
}

/* What an end can be asked for. */
static uint32_t end_access(const struct posix_pipe_end *end) {
    uint32_t access = 0;
    if (end->reads != NULL && !end->shut_reads)
        access |= AETHER_STREAM_READABLE;
    if (end->writes != NULL && !end->shut_writes)
        access |= AETHER_STREAM_WRITABLE;
    return access;
}

/* Tell every ring this end is an end of what has just happened to it. */
static void end_publish(struct posix_pipe_end *end) {
    if (end->reads != NULL)
        ring_publish(end->reads);
    if (end->writes != NULL && end->writes != end->reads)
        ring_publish(end->writes);
}

bool posix_pipe_writable(const struct posix_pipe *ring) {
    struct aether_ring *header = ring->header;
    /* Read without the lock, because this is a question about what a ring looks
     * like and not a change to it, and because the answering of it must not be
     * something a program can hold up: the lock is one this service shares with
     * the programs at the ends, and a program that was stopped in the middle of
     * a critical section left it set for good. */
    uint32_t used = atomic_load_explicit(&header->used, memory_order_relaxed);
    return used < PIPE_CAPACITY || reads_ended(ring);
}

/* Hold or let go of an end, which is holding or letting go of every stream it
 * is an end of -- for a socket end, both of them, or the one that was not told
 * could be collected while a request was still using it. */
static void end_reference(struct posix_pipe_end *end, int delta) {
    /* The count is what keeps a stream alive for a request that is on it, and
     * it is asked by `collect` when the ends are closed -- so it is moved by
     * the turn that ends a request and by the turn that closes an end, and the
     * two of them are two programs. */
    ulock_lock(&ring_pool.lock);
    if (end->reads != NULL)
        end->reads->references = (size_t)((int)end->reads->references + delta);
    if (end->writes != NULL && end->writes != end->reads)
        end->writes->references =
            (size_t)((int)end->writes->references + delta);
    ulock_unlock(&ring_pool.lock);
}

static void end_collect(struct posix_pipe_end *end) {
    if (end->reads != NULL)
        collect(end->reads);
    if (end->writes != NULL && end->writes != end->reads)
        collect(end->writes);
}

/* An end made and then abandoned, before anything else lists it: there is no
 * stream to collect it through, so it is undone here. */
static void end_dispose(struct posix_pipe_end *end) {
    if (end->channel != 0) {
        (void)aether_channel_close(end->channel);
        (void)aether_destroy_handle(end->channel);
    }
    session_pool_release(&end_pool, end);
}

static struct posix_pipe *ring_claim(void) {
    size_t id = 0;
    return session_pool_acquire(&ring_pool, &id);
}

/* A free slot is one no stream lists, which for an end that has been collected
 * is also how it was left. */
static struct posix_pipe_end *end_claim(unsigned int streams) {
    size_t id = 0;
    struct posix_pipe_end *end = session_pool_acquire(&end_pool, &id);
    if (end == NULL)
        return NULL;
    end->streams = streams;
    return end;
}

/* An end is addressed by its tag: a request for it arrives on a channel made
 * from that tag, and the tag is what says which end was meant. */
static int end_open(struct posix_pipe_end *end) {
    /* The id the pool gave this end's room is what the tag carries, and the
     * link is where the pool keeps it -- which is why the end does not keep a
     * second copy of its own. */
    end->tag = tag_for(end->link.id, false);
    if (end->tag == 0)
        return AETHER_LIMIT;
    int64_t channel = aether_channel_create_tagged(queue, end->tag);
    if (channel < 0) {
        end->tag = 0;
        return (int)channel;
    }
    end->channel = (uint64_t)channel;
    end->open = true;
    return AETHER_OK;
}

/* A ring, made and mapped: the header page, and the bytes behind it. */
static int ring_open(struct posix_pipe *pipe) {
    size_t size = (size_t)ring_page + PIPE_CAPACITY;
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int64_t address = aether_map_any(0, (uint64_t)memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        return (int)address;
    }
    struct aether_ring *header = (void *)(uintptr_t)address;
    header->version = AETHER_RING_VERSION;
    header->capacity = PIPE_CAPACITY;
    header->offset = ring_page;
    header->begin = 0;
    header->used = 0;
    header->lock = 0;
    header->ended = 0;
    header->messages = 0;
    header->waiting = 0;
    header->space = 0;
    header->metadata = 0;
    header->reserved = 0;
    atomic_store_explicit(&header->written, 0, memory_order_relaxed);
    pipe->memory = (uint64_t)memory;
    pipe->header = header;
    pipe->buffer = (unsigned char *)header + ring_page;
    pipe->size = size;
    return AETHER_OK;
}

static void clear_payload(struct pipe_session *session) {
    if (session->pending) {
        struct posix_pipe *pipe = request_pipe(session);
        /* Two ends of one stream are two programs, so the requests counted here
         * are ended by turns that are not the ones that started them. */
        ulock_lock(&ring_pool.lock);
        if (session->reading)
            --pipe->readers;
        else
            --pipe->writers;
        ulock_unlock(&ring_pool.lock);
        /* A request that has stopped being in flight is a write that has
         * landed, and a reader waiting for the end of the file may have to be
         * told about it: see `ring_publish`. */
        session->pending = false;
        ring_publish(pipe);
    }
    if (session->payload != 0)
        (void)aether_destroy_handle(session->payload);
    session->payload = 0;
    session->payload_offset = 0;
}

/* The two questions the walks below ask of a session when they take the list
 * rather than walking it in place -- see `session_pool_collect`. */
static bool every_session(const void *element, void *context) {
    (void)element;
    (void)context;
    return true;
}

static bool session_of_end(const void *element, void *context) {
    const struct pipe_session *session = element;
    const struct posix_pipe_end *end = context;
    return session->end == end && !session->pending && !session->responding;
}

static void release_session(struct pipe_session *session) {
    struct posix_pipe_end *end = session->end;
    clear_payload(session);
    (void)aether_channel_close(session->channel);
    (void)aether_destroy_handle(session->channel);
    (void)aether_destroy_handle(session->reply);
    session_pool_release(&sessions, session);
    end_reference(end, -1);
    end_collect(end);
}

void posix_pipe_close(struct posix_pipe_end *end) {
    if (!end->open)
        return;
    end->open = false;
    /* An end that has closed is a session the walk has to see -- what it does
     * about it is let go of the session that was holding it -- and the client
     * asking for this is nowhere near the queue the walk is driven from. */
    atomic_store_explicit(&sessions_dirty, 1, memory_order_release);
    (void)aether_channel_close(end->channel);
    (void)aether_destroy_handle(end->channel);
    end->channel = 0;
    /* What is said here is what a program at the other end is asleep on, and it
     * is said before anything is released: releasing a request can be what
     * collects the ring, and a ring that has been given back has nowhere to say
     * anything. */
    end_publish(end);
    /* Every request through this end, which is the list of the requests there
     * are rather than the table they were in. */
    size_t count = 0;
    void **through =
        session_pool_collect(&sessions, session_of_end, end, &count);
    for (size_t at = 0; at < count; ++at) {
        struct pipe_session *session = through[at];
        release_session(session);
        /* The collector's reference, and the pool's with it: the release above
         * took the session off the list, and this is what gives its room back.
         */
        session_pool_put(&sessions, session);
    }
    ufree(through);
    end_collect(end);
}

int posix_pipe_shutdown(struct posix_pipe_end *end, uint32_t how) {
    if (end == NULL || !end->open)
        return AETHER_CLOSED;
    if (how != AETHER_POSIX_SHUT_READ && how != AETHER_POSIX_SHUT_WRITE &&
        how != AETHER_POSIX_SHUT_BOTH)
        return AETHER_INVALID;
    /* Shutting down a way the end does not have is not a failure: asking a
     * write-only end to stop reading is asking for something that is already
     * true, and the answer to a request for a state the world is in is that it
     * is in it. */
    if (how == AETHER_POSIX_SHUT_READ || how == AETHER_POSIX_SHUT_BOTH)
        end->shut_reads = true;
    if (how == AETHER_POSIX_SHUT_WRITE || how == AETHER_POSIX_SHUT_BOTH)
        end->shut_writes = true;
    end_publish(end);
    return AETHER_OK;
}

int posix_pipe_init(uint32_t page) {
    if (page == 0 || page > PIPE_CAPACITY || PIPE_CAPACITY % page != 0 ||
        page < sizeof(struct aether_ring))
        return AETHER_NOT_SUPPORTED;
    /* Kept, rather than passed down to every ring that is made, because every
     * ring a process makes is the same size and the header it writes says where
     * the bytes are. */
    ring_page = page;
    session_pool_init(&sessions, sizeof(struct pipe_session), SESSION_ID_LIMIT);
    /* An end is named by a tag, so its ids are bounded by the bits a tag gives
     * them and not by anything else; a stream is not named by one, and a
     * message is not either. */
    session_pool_init(&end_pool, sizeof(struct posix_pipe_end),
                      SESSION_ID_LIMIT);
    session_pool_init(&ring_pool, sizeof(struct posix_pipe), SESSION_ID_LIMIT);
    session_pool_init(&message_pool, sizeof(struct pipe_message),
                      SESSION_ID_LIMIT);
    /* A stream is the largest of the three and the one a machine has fewest
     * of, so its chunks are the smallest. */
    ring_pool.chunk = RING_CHUNK;
    int64_t created = aether_queue_create(256);
    if (created < 0)
        return (int)created;
    queue = (uint64_t)created;
    int64_t mapping = aether_queue_map(queue, 0, 0);
    if (mapping < 0) {
        (void)aether_destroy_handle(queue);
        queue = 0;
        return (int)mapping;
    }
    queue_mapping = (uintptr_t)mapping;
    return AETHER_OK;
}

/* The descriptors are installed last and both at once: an end that has been
 * handed to a program is one a request can arrive for, so nothing is installed
 * until both ends are ready and either failure takes both back. */
static int install_pair(struct posix_process *process,
                        struct posix_pipe_end *first,
                        struct posix_pipe_end *second, uint64_t inode,
                        uint32_t mode, uint32_t status, uint32_t flags,
                        const struct posix_socket *shape,
                        uint32_t descriptors[2]) {
    struct posix_pipe_end *pair[2] = {first, second};
    int installed[2] = {-1, -1};
    int result = AETHER_OK;
    for (size_t side = 0; side < 2 && result == AETHER_OK; ++side) {
        installed[side] = posix_install_pipe(process, pair[side], inode, mode,
                                             status, flags, shape);
        if (installed[side] < 0)
            result = installed[side];
    }
    if (result != AETHER_OK) {
        for (size_t side = 0; side < 2; ++side) {
            if (installed[side] >= 0)
                (void)posix_close_fd(process, (uint32_t)installed[side]);
            else
                posix_pipe_close(pair[side]);
        }
        return result;
    }
    descriptors[0] = (uint32_t)installed[0];
    descriptors[1] = (uint32_t)installed[1];
    return AETHER_OK;
}

/* One stream with an end at each side, made but handed to nobody: the end that
 * reads, the end that writes, and the ring between them. */
int posix_pipe_simplex_pair(struct posix_pipe_end **reading,
                            struct posix_pipe_end **writing) {
    struct posix_pipe *pipe = ring_claim();
    if (pipe == NULL)
        return AETHER_LIMIT;
    struct posix_pipe_end *read_end = end_claim(1);
    if (read_end == NULL) {
        ring_dispose(pipe);
        return AETHER_LIMIT;
    }
    int result = end_open(read_end);
    if (result != AETHER_OK) {
        end_dispose(read_end);
        ring_dispose(pipe);
        return result;
    }
    struct posix_pipe_end *write_end = end_claim(1);
    if (write_end == NULL) {
        end_dispose(read_end);
        ring_dispose(pipe);
        return AETHER_LIMIT;
    }
    result = end_open(write_end);
    if (result == AETHER_OK)
        result = ring_open(pipe);
    if (result != AETHER_OK) {
        end_dispose(write_end);
        end_dispose(read_end);
        ring_dispose(pipe);
        return result;
    }
    read_end->reads = pipe;
    write_end->writes = pipe;
    pipe->reader = read_end;
    pipe->writer = write_end;
    *reading = read_end;
    *writing = write_end;
    return AETHER_OK;
}

int posix_pipe_create(struct posix_process *process, uint32_t status,
                      uint32_t flags, uint32_t descriptors[2]) {
    if ((status & ~AETHER_POSIX_NONBLOCK) != 0 ||
        (flags & ~AETHER_POSIX_FD_CLOEXEC) != 0)
        return AETHER_INVALID;
    struct posix_pipe_end *reading = NULL;
    struct posix_pipe_end *writing = NULL;
    int result = posix_pipe_simplex_pair(&reading, &writing);
    if (result != AETHER_OK)
        return result;
    return install_pair(process, reading, writing, posix_pipe_inode(reading),
                        0010600U, status, flags, NULL, descriptors);
}

int posix_pipe_serve(struct posix_process *process, uint32_t status,
                     uint32_t flags, struct posix_pipe_end **source,
                     uint32_t *descriptor) {
    if ((status & ~AETHER_POSIX_NONBLOCK) != 0 ||
        (flags & ~AETHER_POSIX_FD_CLOEXEC) != 0)
        return AETHER_INVALID;
    if (source == NULL || descriptor == NULL)
        return AETHER_INVALID;
    struct posix_pipe_end *reading = NULL;
    struct posix_pipe_end *writing = NULL;
    int result = posix_pipe_simplex_pair(&reading, &writing);
    if (result != AETHER_OK)
        return result;
    /* Only the reading end is installed, so the descriptor a program holds is
     * readable and nothing else: `posix_install_pipe` gives an end the access
     * its own pointers say it has, and this one reads and does not write. */
    int installed =
        posix_install_pipe(process, reading, posix_pipe_inode(reading),
                           0010600U, status, flags, NULL);
    if (installed < 0) {
        posix_pipe_close(reading);
        posix_pipe_close(writing);
        return installed;
    }
    *descriptor = (uint32_t)installed;
    *source = writing;
    return AETHER_OK;
}

/* What the server writes into a stream it holds the writing end of. */
bool posix_pipe_inject(struct posix_pipe_end *end, const void *bytes,
                       size_t length) {
    struct posix_pipe *pipe = end->writes;
    if (pipe == NULL || !end->open)
        return false;
    ring_lock(pipe);
    uint32_t used = pipe->header->used;
    if (PIPE_CAPACITY - used < length) {
        ring_unlock(pipe);
        return false;
    }
    size_t tail = ((size_t)pipe->header->begin + used) % PIPE_CAPACITY;
    size_t first = PIPE_CAPACITY - tail;
    if (first > length)
        first = length;
    memcpy(pipe->buffer + tail, bytes, first);
    memcpy(pipe->buffer, (const unsigned char *)bytes + first, length - first);
    pipe->header->used = (uint32_t)(used + length);
    atomic_fetch_add_explicit(&pipe->header->written, length,
                              memory_order_relaxed);
    ring_unlock(pipe);
    /* What the server writes here comes out of a program's read, so a reader
     * asleep on this ring has to be told -- which is the same telling a write
     * by another program would do, because to the reader the two are the same
     * thing: a byte arrived. */
    ring_moved(pipe, true);
    return true;
}

/* Put one message into a stream the server holds the writing end of, the way a
 * send from a program would: the bytes go into the ring and a record of them is
 * left beside it, which is what makes the whole of it come out of a receive as
 * one message rather than as bytes that happen to be there. */
bool posix_pipe_inject_message(struct posix_pipe_end *end, const void *bytes,
                               size_t length,
                               const struct posix_message_source *source) {
    /* A listener is on the list it is found through from the moment its room is
     * taken, and its writing end is made a step later; a message that arrives
     * in that step has nowhere to go and is dropped rather than followed. */
    if (end == NULL)
        return false;
    struct posix_pipe *pipe = end->writes;
    if (pipe == NULL || !end->open)
        return false;
    size_t id = 0;
    struct pipe_message *message = session_pool_acquire(&message_pool, &id);
    if (message == NULL)
        return false;
    /* The room and the writing are one step, for the reason they are in a send
     * below: a program on the far end of this ring reads it as the server
     * writes, and a message that fitted when it was looked for may not fit when
     * it is written. */
    ulock_lock(&message_pool.lock);
    ring_lock(pipe);
    uint32_t used = pipe->header->used;
    if (PIPE_CAPACITY - used < length) {
        ring_unlock(pipe);
        session_pool_release_locked(&message_pool, message);
        ulock_unlock(&message_pool.lock);
        return false;
    }
    message->ring = pipe;
    message->order = pipe->next_message++;
    /* Where in the ring's history this message begins, which is what finds it
     * again: a receiver asks for the message at the head, and the head is the
     * position the ring has reached less what it still holds. */
    message->start =
        atomic_load_explicit(&pipe->header->written, memory_order_relaxed);
    message->length = length;
    message->control_length = 0;
    message->count = 0;
    message->sender = source->pid;
    message->uid = source->uid;
    message->gid = source->gid;
    message->source = *source;
    message->source_known = true;
    message->unix_source_length = 0;
    message->arrived = 0;
    size_t tail = ((size_t)pipe->header->begin + used) % PIPE_CAPACITY;
    size_t first = PIPE_CAPACITY - tail;
    if (first > length)
        first = length;
    memcpy(pipe->buffer + tail, bytes, first);
    memcpy(pipe->buffer, (const unsigned char *)bytes + first, length - first);
    pipe->header->used = (uint32_t)(used + length);
    atomic_fetch_add_explicit(&pipe->header->written, length,
                              memory_order_relaxed);
    /* The count the ends of the ring read: it is what stops a program that is
     * moving bytes itself from walking over a message it cannot see. */
    ++pipe->header->messages;
    ring_unlock(pipe);
    ulock_unlock(&message_pool.lock);
    /* A reader asleep on an empty ring is waiting for a message, and there is
     * one however it got here. */
    ring_moved(pipe, true);
    return true;
}

/* Two ends that are each other's peer, over two streams: the one an end writes
 * into is the one its peer reads out of, and the other way round. */
int posix_pipe_pair(struct posix_pipe_end **first,
                    struct posix_pipe_end **second) {
    struct posix_pipe *out = ring_claim();
    if (out == NULL)
        return AETHER_LIMIT;
    struct posix_pipe *back = ring_claim();
    if (back == NULL) {
        ring_dispose(out);
        return AETHER_LIMIT;
    }
    struct posix_pipe_end *zero = end_claim(2);
    if (zero == NULL) {
        ring_dispose(back);
        ring_dispose(out);
        return AETHER_LIMIT;
    }
    int result = end_open(zero);
    if (result != AETHER_OK) {
        end_dispose(zero);
        ring_dispose(back);
        ring_dispose(out);
        return result;
    }
    struct posix_pipe_end *one = end_claim(2);
    if (one == NULL) {
        end_dispose(zero);
        ring_dispose(back);
        ring_dispose(out);
        return AETHER_LIMIT;
    }
    result = end_open(one);
    if (result == AETHER_OK)
        result = ring_open(out);
    if (result == AETHER_OK)
        result = ring_open(back);
    if (result != AETHER_OK) {
        end_dispose(one);
        end_dispose(zero);
        ring_dispose(back);
        ring_dispose(out);
        return result;
    }
    zero->writes = out;
    zero->reads = back;
    one->writes = back;
    one->reads = out;
    out->writer = zero;
    out->reader = one;
    back->writer = one;
    back->reader = zero;
    *first = zero;
    *second = one;
    return AETHER_OK;
}

uint64_t posix_pipe_inode(const struct posix_pipe_end *end) {
    return SESSION_TAG | end->tag;
}

int posix_socketpair_create(struct posix_process *process, uint32_t status,
                            uint32_t flags, uint32_t domain, uint32_t type,
                            uint32_t protocol, uint32_t descriptors[2]) {
    if ((status & ~AETHER_POSIX_NONBLOCK) != 0 ||
        (flags & ~AETHER_POSIX_FD_CLOEXEC) != 0)
        return AETHER_INVALID;
    /* Which names this system answers to is asked rather than assumed, and the
     * same question decides how both descriptors answer everything afterwards.
     */
    struct posix_socket shape;
    int result = posix_socket_init(&shape, domain, type, protocol, process);
    if (result != AETHER_OK)
        return result;
    /* Supported Internet/netlink families still cannot form a local pair.
     * Their sockets must use their own connection and transport protocols. */
    if (domain != 1U /* AF_UNIX */)
        return AETHER_POSIX_NOT_SUPPORTED;
    struct posix_pipe_end *zero = NULL;
    struct posix_pipe_end *one = NULL;
    result = posix_pipe_pair(&zero, &one);
    if (result != AETHER_OK)
        return result;
    /* `install_pair` takes back both ends if it cannot install them, so there
     * is nothing to undo here. */
    return install_pair(process, zero, one, posix_pipe_inode(zero), 0140600U,
                        status, flags, &shape, descriptors);
}

static void respond(struct pipe_session *session, int status, uint64_t now) {
    clear_payload(session);
    session->status = status;
    session->responding = true;
    session->deadline = now + RESPONSE_TIMEOUT;
    /* The answer is built and not sent: the walk in `posix_pipe_poll` is what
     * sends it, so it has to be told there is one. */
    atomic_store_explicit(&sessions_dirty, 1, memory_order_release);
}

static void reject(aether_handle_t reply, uint64_t cookie, int status) {
    struct aether_stream_control control = {.version = AETHER_STREAM_VERSION,
                                            .operation = AETHER_STREAM_CONNECT,
                                            .status = status};
    struct aether_message message = {.cookie = cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    (void)aether_channel_send(reply, &message);
    (void)aether_destroy_handle(reply);
}

static void connect(const struct aether_completion *completion,
                    const struct aether_stream_control *control,
                    aether_handle_t reply, uint64_t now) {
    if (completion->flags != AETHER_COMPLETION_CHANNEL) {
        if (reply != 0)
            (void)aether_destroy_handle(reply);
        return;
    }
    uint64_t index = tag_id(completion->tag);
    struct posix_pipe_end *end =
        index != 0 ? session_pool_find(&end_pool, (size_t)(index - 1)) : NULL;
    if (end == NULL || !end->open || end->tag != completion->tag) {
        reject(reply, completion->cookie, AETHER_CLOSED);
        session_pool_put(&end_pool, end);
        return;
    }
    /* A pipe end can be asked for the one direction it has, and a socket end
     * for either -- but not for both in one request, because a request moves
     * bytes one way and would have nowhere to put the answer otherwise. */
    uint32_t access = end_access(end);
    if (control->operation != AETHER_STREAM_CONNECT || control->status != 0 ||
        control->flags == 0 || (control->flags & ~access) != 0 ||
        control->length != 0 || completion->offset != 0 ||
        completion->length != 0) {
        reject(reply, completion->cookie, AETHER_INVALID);
        session_pool_put(&end_pool, end);
        return;
    }
    /* The request is taken before the channel that answers it is made, because
     * it is the request's name that the channel is made for and the name is not
     * known until one has been taken. */
    size_t id = 0;
    struct pipe_session *session = session_pool_acquire(&sessions, &id);
    if (session == NULL) {
        reject(reply, completion->cookie, AETHER_BUSY);
        session_pool_put(&end_pool, end);
        return;
    }
    uint64_t tag = tag_for(id, true);
    int64_t channel =
        tag != 0 ? aether_channel_create_tagged(queue, tag) : AETHER_LIMIT;
    if (channel < 0) {
        session_pool_release(&sessions, session);
        reject(reply, completion->cookie, (int)channel);
        session_pool_put(&end_pool, end);
        return;
    }
    session->end = end;
    session->tag = tag;
    session->channel = (uint64_t)channel;
    session->reply = reply;
    session->cookie = completion->cookie;
    session->operation = AETHER_STREAM_CONNECT;
    session->reading = (control->flags & AETHER_STREAM_READABLE) != 0;
    end_reference(end, 1);
    respond(session, AETHER_OK, now);
    session_pool_put(&end_pool, end);
}

static void receive(const struct aether_completion *completion,
                    aether_handle_t payload, uint64_t now) {
    struct aether_stream_control control;
    int result =
        aether_stream_decode(completion, AETHER_STREAM_VERSION, &control);
    if ((completion->tag & SESSION_TAG) == 0) {
        if (result == AETHER_OK)
            connect(completion, &control, payload, now);
        else if (completion->flags == AETHER_COMPLETION_CHANNEL)
            reject(payload, completion->cookie, result);
        else if (payload != 0)
            (void)aether_destroy_handle(payload);
        return;
    }
    size_t id = tag_id(completion->tag);
    struct pipe_session *session =
        id != 0 ? session_pool_find(&sessions, id - 1) : NULL;
    if (session == NULL || session->end == NULL ||
        session->tag != completion->tag) {
        if (payload != 0)
            (void)aether_destroy_handle(payload);
        session_pool_put(&sessions, session);
        return;
    }
    if (result == AETHER_OK && control.operation == AETHER_STREAM_CANCEL &&
        control.status == 0 && control.flags == 0 && control.length == 0 &&
        completion->flags == 0 && payload == 0 && completion->offset == 0 &&
        completion->length == 0) {
        if (session->pending && session->cookie == completion->cookie)
            respond(session,
                    session->done != 0 ? AETHER_OK : AETHER_INTERRUPTED, now);
        session_pool_put(&sessions, session);
        return;
    }
    if (session->pending || session->responding) {
        if (payload != 0)
            (void)aether_destroy_handle(payload);
        release_session(session);
        /* The lookup's reference, and the pool's with it: the release took the
         * session off the list, and this is what gives its room back. */
        session_pool_put(&sessions, session);
        return;
    }
    session->cookie = completion->cookie;
    session->done = 0;
    session->operation =
        result == AETHER_OK ? control.operation : AETHER_STREAM_READ;
    uint32_t operation =
        session->reading ? AETHER_STREAM_READ : AETHER_STREAM_WRITE;
    if (result == AETHER_OK &&
        (control.operation != operation || control.status != 0 ||
         (control.flags & ~AETHER_STREAM_NONBLOCK) != 0 ||
         completion->flags != AETHER_COMPLETION_MEMORY || control.length == 0 ||
         control.length > AETHER_STREAM_MAX_TRANSFER ||
         control.length != completion->length ||
         completion->offset > UINT64_MAX - completion->length))
        result = AETHER_INVALID;
    if (result == AETHER_OK && !session->end->open)
        result = AETHER_CLOSED;
    if (result == AETHER_OK) {
        struct posix_pipe *pipe = request_pipe(session);
        session->payload = payload;
        session->payload_offset = completion->offset;
        session->length = (size_t)control.length;
        session->flags = control.flags;
        session->pending = true;
        /* A request in flight is driven by the walk in `posix_pipe_poll`. */
        atomic_store_explicit(&sessions_dirty, 1, memory_order_release);
        ulock_lock(&ring_pool.lock);
        if (session->reading)
            ++pipe->readers;
        else
            ++pipe->writers;
        ulock_unlock(&ring_pool.lock);
        /* A write that has been accepted is a write that is going to happen,
         * and a reader waiting for the end of the file is not to be told the
         * file has ended while it is on its way. */
        ring_publish(pipe);
        session_pool_put(&sessions, session);
        return;
    }
    if (payload != 0)
        (void)aether_destroy_handle(payload);
    respond(session, result, now);
    session_pool_put(&sessions, session);
}

/* One straight run of bytes between the ring and the request's buffer. */
static bool move_bytes(struct posix_pipe *pipe, size_t ring_offset,
                       aether_handle_t payload, uint64_t payload_offset,
                       size_t amount, bool from_payload) {
    size_t offset = (size_t)ring_page + ring_offset;
    int result = from_payload
                     ? aether_memory_copy(payload, payload_offset, pipe->memory,
                                          offset, amount)
                     : aether_memory_copy(pipe->memory, offset, payload,
                                          payload_offset, amount);
    return result == AETHER_OK;
}

int posix_pipe_send_memory(struct posix_pipe_end *end, aether_handle_t memory,
                           uint64_t offset, size_t count, size_t *actual) {
    struct posix_pipe *pipe = end->writes;
    if (pipe == NULL || end->shut_writes ||
        (reads_ended(pipe) && pipe->readers == 0))
        return AETHER_CLOSED;
    struct aether_ring *header = pipe->header;
    if (!aether_ring_try_lock(header))
        return AETHER_BUSY;
    size_t amount = PIPE_CAPACITY - header->used;
    if (amount > count)
        amount = count;
    if (amount == 0) {
        ring_unlock(pipe);
        return AETHER_BUSY;
    }
    size_t tail = (header->begin + header->used) % PIPE_CAPACITY;
    size_t first = PIPE_CAPACITY - tail;
    if (first > amount)
        first = amount;
    bool moved = move_bytes(pipe, tail, memory, offset, first, true);
    if (moved && amount > first)
        moved =
            move_bytes(pipe, 0, memory, offset + first, amount - first, true);
    if (moved) {
        header->used += (uint32_t)amount;
        atomic_fetch_add_explicit(&header->written, amount,
                                  memory_order_relaxed);
    }
    ring_unlock(pipe);
    if (!moved)
        return AETHER_INVALID;
    ring_moved(pipe, true);
    *actual = amount;
    return AETHER_OK;
}

static bool progress(struct pipe_session *session, uint64_t now) {
    struct posix_pipe *pipe = request_pipe(session);
    struct aether_ring *header = pipe->header;
    bool nonblock = (session->flags & AETHER_STREAM_NONBLOCK) != 0;
    /* The ring's lock is asked for and not waited for, in both directions
     * below, and this is the one place in the file where that can be done
     * without changing what anything means: a turn that cannot get in answers
     * nothing, and the request stays where it was -- still pending, to be run
     * again on the next turn of the loop, which is the whole of what a parked
     * request is. */
    if (session->reading) {
        if (!aether_ring_try_lock(header))
            return false;
        uint32_t used = header->used;
        if (used == 0) {
            ring_unlock(pipe);
            if (writes_ended(pipe) && pipe->writers == 0)
                respond(session, AETHER_OK, now);
            else if (nonblock)
                respond(session, AETHER_BUSY, now);
            return session->responding;
        }
        size_t amount = used < session->length ? used : session->length;
        size_t head = header->begin;
        size_t first = PIPE_CAPACITY - head;
        if (first > amount)
            first = amount;
        /* The bytes are copied out with the lock held, so that the position the
         * ring is left at is the one this read found. */
        bool moved = move_bytes(pipe, head, session->payload,
                                session->payload_offset, first, false);
        if (moved && amount > first)
            moved = move_bytes(pipe, 0, session->payload,
                               session->payload_offset + first, amount - first,
                               false);
        if (!moved) {
            /* The request named a range that is not inside the buffer it sent,
             * so there is nowhere to put the bytes. */
            ring_unlock(pipe);
            respond(session, AETHER_INVALID, now);
            return true;
        }
        header->begin = (uint32_t)((head + amount) % PIPE_CAPACITY);
        header->used = (uint32_t)(used - amount);
        ring_unlock(pipe);
        /* A read is a read of bytes and has nowhere to put what came with a
         * message, so a message it reads into is one that is no longer a
         * message. */
        messages_sweep(pipe);
        /* The bytes left, which is what a writer asleep on a full ring is
         * waiting for. */
        ring_moved(pipe, false);
        session->done = amount;
        respond(session, AETHER_OK, now);
        return true;
    }
    if (reads_ended(pipe) && pipe->readers == 0) {
        respond(session, session->done != 0 ? AETHER_OK : AETHER_CLOSED, now);
        return true;
    }
    if (!aether_ring_try_lock(header))
        return false;
    uint32_t used = header->used;
    size_t available = PIPE_CAPACITY - used;
    size_t remaining = session->length - session->done;
    if (available == 0 ||
        (session->length <= PIPE_ATOMIC_SIZE && available < remaining)) {
        ring_unlock(pipe);
        if (nonblock)
            respond(session, AETHER_BUSY, now);
        return session->responding;
    }
    size_t amount = available < remaining ? available : remaining;
    size_t tail = (header->begin + used) % PIPE_CAPACITY;
    size_t first = PIPE_CAPACITY - tail;
    if (first > amount)
        first = amount;
    bool moved =
        move_bytes(pipe, tail, session->payload,
                   session->payload_offset + session->done, first, true);
    if (moved && amount > first)
        moved = move_bytes(pipe, 0, session->payload,
                           session->payload_offset + session->done + first,
                           amount - first, true);
    if (!moved) {
        /* Nothing of the request's bytes reached the ring, and what it did
         * send stays the request's to send again. See the read above. */
        ring_unlock(pipe);
        respond(session, AETHER_INVALID, now);
        return true;
    }
    header->used = (uint32_t)(used + amount);
    atomic_fetch_add_explicit(&header->written, amount, memory_order_relaxed);
    ring_unlock(pipe);
    session->done += amount;
    /* The bytes arrived, which is what a reader asleep on an empty ring is
     * waiting for. */
    ring_moved(pipe, true);
    if (session->done == session->length || nonblock)
        respond(session, AETHER_OK, now);
    return true;
}

/* The end a message request names, checked the way every request that names a
 * descriptor is: the descriptor has to be one, it has to be a stream, and it
 * has to be an end that can be moved in the direction being asked about. */
static struct posix_pipe *message_ring(struct posix_process *process,
                                       uint64_t descriptor, bool sending) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return NULL;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL)
        return NULL;
    if (description->pipe == NULL) {
        if (sending || description->socket == NULL)
            return NULL;
        if ((description->status & AETHER_POSIX_READ) == 0)
            return NULL;
        return description->socket->inbox;
    }
    if ((description->status &
         (sending ? AETHER_POSIX_WRITE : AETHER_POSIX_READ)) == 0)
        return NULL;
    return sending ? description->pipe->writes : description->pipe->reads;
}

int posix_pipe_pending(const struct posix_description *description,
                       int32_t *pending) {
    struct posix_pipe *ring =
        description->pipe != NULL
            ? (description->pipe->reads != NULL ? description->pipe->reads
                                                : description->pipe->writes)
            : description->socket->inbox;
    if (ring == NULL)
        return AETHER_INVALID;
    if ((description->status & AETHER_POSIX_DATAGRAM) != 0) {
        struct pipe_message *message = message_at_head(ring);
        *pending = message != NULL ? (int32_t)message->length : 0;
        session_pool_put(&message_pool, message);
    } else
        *pending = (int32_t)atomic_load_explicit(&ring->header->used,
                                                 memory_order_acquire);
    return AETHER_OK;
}

void posix_pipe_stamp(struct posix_process *process, uint64_t descriptor,
                      uint64_t *read_stamp, uint64_t *write_stamp) {
    if (descriptor < AETHER_POSIX_FD_LIMIT) {
        struct posix_description *file =
            process->descriptors[descriptor].description;
        if (file != NULL && file->socket != NULL &&
            file->socket->inet != NULL) {
            posix_inet_stamp(file->socket, read_stamp, write_stamp);
            return;
        }
    }
    struct posix_pipe *read = message_ring(process, descriptor, false);
    struct posix_pipe *write = message_ring(process, descriptor, true);
    if (read != NULL)
        *read_stamp = (uint64_t)atomic_load_explicit(&read->header->waiting,
                                                     memory_order_acquire) +
                      1;
    if (write != NULL)
        *write_stamp = (uint64_t)atomic_load_explicit(&write->header->space,
                                                      memory_order_acquire) +
                       1;
}

/* Where each part of a message sits in the one region it travels in. */
static size_t message_control_at(uint64_t payload, uint64_t count) {
    return (size_t)payload + (size_t)count * sizeof(int32_t);
}

/* Whether the socket a descriptor names has been asked for the identity of
 * whatever sends to it, which is what SO_PASSCRED means: a program that wants
 * to know who called asks for it, and one that does not is never told. */
static bool credentials_wanted(struct posix_process *process,
                               uint64_t descriptor) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return false;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->socket == NULL)
        return false;
    return (description->socket->options & POSIX_SOCKET_PASSCRED) != 0;
}

/* Whether the socket a descriptor names has been asked to say when each message
 * arrived, which is what SO_TIMESTAMP means. */
static bool timestamp_wanted(struct posix_process *process,
                             uint64_t descriptor) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return false;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->socket == NULL)
        return false;
    return (description->socket->options & POSIX_SOCKET_TIMESTAMP) != 0;
}

/* Whether the stream a waiting receive named has a message to be given. */
/* Whether a message of this many bytes sent through this descriptor would go
 * now. */
bool posix_pipe_room_ready(struct posix_process *process, uint64_t descriptor,
                           uint64_t payload) {
    if (descriptor < AETHER_POSIX_FD_LIMIT) {
        struct posix_description *description =
            process->descriptors[descriptor].description;
        if (description != NULL && description->socket != NULL &&
            description->socket->inet != NULL)
            return posix_inet_ready(description->socket, true);
    }

    struct posix_pipe *ring = message_ring(process, descriptor, true);
    /* No ring to send into is a request to run rather than one to keep
     * waiting, for the reason `posix_pipe_message_ready` gives. */
    if (ring == NULL)
        return true;
    if (reads_ended(ring))
        return true;
    uint32_t used =
        atomic_load_explicit(&ring->header->used, memory_order_relaxed);
    return (size_t)used + (size_t)payload <= PIPE_CAPACITY;
}

bool posix_pipe_message_ready(struct posix_process *process,
                              uint64_t descriptor) {
    if (descriptor < AETHER_POSIX_FD_LIMIT) {
        struct posix_description *description =
            process->descriptors[descriptor].description;
        if (description != NULL && description->socket != NULL &&
            description->socket->inet != NULL)
            return posix_inet_ready(description->socket, false);
    }

    struct posix_pipe *ring = message_ring(process, descriptor, false);
    /* A stream that is no longer there is a request to run rather than one to
     * keep waiting: it answers, and what it answers is that the descriptor is
     * gone -- which is a better thing to be told than to wait for a message on
     * a stream this process no longer holds. */
    if (ring == NULL)
        return true;
    /* A stream send without ancillary data queues plain bytes. A recvmsg
     * parked before that send must resume for those bytes too. */
    if (atomic_load_explicit(&ring->header->used, memory_order_acquire) != 0)
        return true;
    if (message_waiting(ring))
        return true;
    /* And the end of the stream is a reason to run a receive again, because a
     * read of a ring whose writers are gone answers with nothing and does so at
     * once. */
    return writes_ended(ring) && ring->writers == 0;
}

/* Whether a call on this stream would return now. */
int posix_pipe_poll_fd(struct posix_process *process,
                       struct aether_posix_control *control) {
    uint64_t direction = control->arguments[1];
    if (direction > 1)
        return AETHER_INVALID;
    int answered = 0;
    uint32_t net_events = 0;
    if (control->arguments[0] <= UINT32_MAX &&
        posix_socket_poll(process, (uint32_t)control->arguments[0],
                          (uint32_t)direction, &answered, &net_events)) {
        control->arguments[0] = (uint64_t)answered;
        control->arguments[2] = (net_events & AETHER_NET_HANGUP) != 0;
        control->arguments[3] = (net_events & AETHER_NET_ERROR) != 0;
        control->arguments[4] = (net_events & AETHER_NET_READ_HANGUP) != 0;
        return AETHER_OK;
    }
    /* The devices the server owns are asked before the rings are, because a
     * device has no ring and a caller that watches one -- a reader of the log
     * waiting for the next line of it -- is asking a question no ring can
     * answer. */
    int hungup = 0;
    if (posix_files_device_ready(process, control->arguments[0],
                                 (uint32_t)direction, &answered, &hungup)) {
        control->arguments[0] = (uint64_t)answered;
        /* Whether the device is at the end of what it will ever have. */
        control->arguments[2] = (uint64_t)hungup;
        return AETHER_OK;
    }
    struct posix_pipe *ring =
        message_ring(process, control->arguments[0], direction == 1);
    if (ring == NULL)
        return AETHER_BAD_HANDLE;
    bool ready;
    if (direction == 1) {
        ready = posix_pipe_writable(ring);
    } else {
        /* Read without the ring's lock, as the write direction above is: this
         * is a question about the ring and not a change to it, and answering it
         * must not be something a program can hold up -- see `ring_publish` for
         * why this service cannot wait on a word a program holds. */
        uint32_t used =
            atomic_load_explicit(&ring->header->used, memory_order_relaxed);
        ready = used != 0 || writes_ended(ring) ||
                atomic_load_explicit(&ring->header->messages,
                                     memory_order_relaxed) != 0;
    }
    control->arguments[0] = ready ? 1 : 0;
    return AETHER_OK;
}

/* The ring a stream's bytes are in, handed to an end of it as a memory object
 * the end maps for itself. */
int posix_pipe_stream_ring(struct posix_process *process,
                           struct aether_posix_control *control) {
    uint64_t *arguments = control->arguments;
    if (arguments[1] > 1 || arguments[2] != 0)
        return AETHER_INVALID;
    /* A socket that can accept a connection gets no ring, because what makes
     * one of those readable is a connection waiting to be taken, and that is a
     * queue rather than anything in the ring beside it. */
    if (arguments[0] < AETHER_POSIX_FD_LIMIT) {
        const struct posix_description *description =
            process->descriptors[arguments[0]].description;
        if (description != NULL && description->pipe == NULL &&
            description->socket != NULL &&
            description->socket->ops->pending != NULL)
            return AETHER_NOT_SUPPORTED;
    }
    struct posix_pipe *ring =
        message_ring(process, arguments[0], arguments[1] == 1);
    if (ring == NULL)
        return AETHER_BAD_HANDLE;
    /* Everything the end needs to map and to size the ring is in the object
     * itself -- the version, the capacity and where the bytes begin -- so the
     * handle and the length are the whole of what is handed over. */
    process->request->response.memory = ring->memory;
    process->request->response.offset = 0;
    process->request->response.length = ring->size;
    process->request->response.rights =
        AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP;
    arguments[0] = ring->size;
    return AETHER_OK;
}

int posix_pipe_send_message(struct posix_process *process,
                            struct aether_posix_control *control,
                            aether_handle_t memory,
                            const struct aether_completion *completion,
                            uint32_t page) {
    if (control->arguments[0] < AETHER_POSIX_FD_LIMIT) {
        struct posix_description *description =
            process->descriptors[control->arguments[0]].description;
        if (description != NULL && description->socket != NULL &&
            description->socket->inet != NULL)
            return posix_inet_message(process, control, memory, completion,
                                      page, true);
    }

    uint64_t payload = control->arguments[1];
    uint64_t control_length = control->arguments[2];
    uint64_t count = control->arguments[3];
    uint64_t address_length = control->arguments[4];
    uint64_t flags = control->arguments[5];
    if (address_length >= AETHER_POSIX_MESSAGE_ADDRESS_MAX ||
        payload > AETHER_POSIX_TRANSFER_MAX ||
        control_length > AETHER_POSIX_MESSAGE_CONTROL_MAX ||
        count > AETHER_POSIX_MESSAGE_FD_MAX ||
        (flags & ~(uint64_t)AETHER_POSIX_MESSAGE_NONBLOCK) != 0)
        return AETHER_INVALID;
    size_t total = message_control_at(payload, count) + (size_t)control_length +
                   (size_t)address_length;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 ||
        (completion->length != total &&
         !(total == 0 && completion->length == 1)))
        return AETHER_INVALID;
    size_t size = (total + page - 1) & ~((size_t)page - 1);
    /* Empty datagrams still need a queued message and the IPC scratch page. */
    if (size == 0)
        size = page;
    int64_t window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (window < 0)
        return (int)window;
    const unsigned char *region = (const void *)(uintptr_t)window;
    unsigned char carried_control[AETHER_POSIX_MESSAGE_CONTROL_MAX];
    size_t carried_length;
    int checked = message_control_copy(
        region + message_control_at(payload, count), (size_t)control_length,
        carried_control, &carried_length);
    if (checked != AETHER_OK) {
        (void)aether_unmap(0, (uint64_t)window, size);
        return checked;
    }
    /* Which ring the message goes into. */
    struct posix_pipe *ring = NULL;
    if (address_length == 0) {
        ring = message_ring(process, control->arguments[0], true);
        /* A descriptor with no ring of its own is not necessarily one with
         * nowhere to send: a socket connected to a name has a ring, and the
         * ring belongs to whoever holds the name rather than to this process.
         */
        if (ring == NULL) {
            int refused =
                posix_socket_destination(process, control->arguments[0], &ring);
            if (refused != AETHER_OK) {
                (void)aether_unmap(0, (uint64_t)window, size);
                return refused;
            }
        }
    } else {
        char name[AETHER_POSIX_MESSAGE_ADDRESS_MAX];
        memcpy(name,
               region + message_control_at(payload, count) +
                   (size_t)control_length,
               (size_t)address_length);
        if (control->arguments[0] >= AETHER_POSIX_FD_LIMIT ||
            process->descriptors[control->arguments[0]].description == NULL ||
            process->descriptors[control->arguments[0]].description->socket ==
                NULL) {
            (void)aether_unmap(0, (uint64_t)window, size);
            return AETHER_BAD_HANDLE;
        }
        int resolved = posix_socket_addressed_destination(
            process, control->arguments[0], name, (size_t)address_length,
            region, (size_t)payload, &ring);
        if (resolved != AETHER_OK) {
            (void)aether_unmap(0, (uint64_t)window, size);
            return resolved;
        }
        /* An address that names a group rather than a place has no ring: the
         * message has gone to everyone listening to that group, and there is
         * nothing left to write. */
        if (ring == NULL) {
            (void)aether_unmap(0, (uint64_t)window, size);
            control->arguments[0] = payload;
            return AETHER_OK;
        }
    }
    if (ring == NULL) {
        (void)aether_unmap(0, (uint64_t)window, size);
        return AETHER_BAD_HANDLE;
    }
    int result = AETHER_OK;
    /* The descriptors are resolved before a byte is written, so that a message
     * naming one the sender does not hold is refused as a whole. */
    struct posix_description *held[AETHER_POSIX_MESSAGE_FD_MAX];
    for (uint64_t index = 0; index < count && result == AETHER_OK; ++index) {
        int32_t number;
        memcpy(&number, region + (size_t)payload + index * sizeof(number),
               sizeof(number));
        if (number < 0 || (uint64_t)number >= AETHER_POSIX_FD_LIMIT ||
            process->descriptors[number].description == NULL)
            result = AETHER_BAD_HANDLE;
        else
            held[index] = process->descriptors[number].description;
    }
    struct pipe_message *message = NULL;
    /* A stream socket has byte-stream semantics even when libc implements
     * writev/sendmsg through this common path. */
    bool plain_stream = false;
    if (address_length == 0 && count == 0 && control_length == 0 &&
        atomic_load_explicit(&ring->header->metadata, memory_order_acquire) ==
            0 &&
        control->arguments[0] < AETHER_POSIX_FD_LIMIT) {
        struct posix_description *description =
            process->descriptors[control->arguments[0]].description;
        plain_stream = description != NULL && description->pipe != NULL &&
                       description->socket->type == POSIX_SOCKET_STREAM;
    }
    if (result == AETHER_OK && reads_ended(ring) && ring->readers == 0)
        result = AETHER_CLOSED;
    if (result == AETHER_OK) {
        /* A message is written whole or not at all, so a stream with less room
         * than the message needs has none to offer it. */
        ring_lock(ring);
        uint32_t used = ring->header->used;
        ring_unlock(ring);
        if ((size_t)used + (size_t)payload > PIPE_CAPACITY) {
            /* A full ring is what a blocking write waits on, and the wait is
             * the same shape as a receive's: the request is parked on its own
             * completion and run again from the top once the reader has taken
             * something. */
            if (address_length != 0 ||
                (flags & AETHER_POSIX_MESSAGE_NONBLOCK) != 0)
                result = AETHER_BUSY;
            else {
                process->request->room_waiting = true;
                process->request->message_completion = *completion;
                (void)aether_unmap(0, (uint64_t)window, size);
                return AETHER_OK;
            }
        } else if (!plain_stream) {
            size_t message_id = 0;
            message = session_pool_acquire(&message_pool, &message_id);
            if (message == NULL)
                result = AETHER_LIMIT;
        }
    }
    if (result == AETHER_OK) {
        if (!plain_stream) {
            message->length = (size_t)payload;
            message->control_length = carried_length;
            message->count = (unsigned int)count;
            message->sender = process->pid;
            message->uid = process->uid;
            message->gid = process->gid;
            message->source_known = false;
            message->unix_source_length = posix_socket_unix_source(
                process->descriptors[control->arguments[0]].description->socket,
                &message->unix_source);
        }
        /* When it arrived, in the only clock a message's time is meaningful in:
         * a program reads a timestamp to know when something happened in the
         * world, and the monotonic clock this machine measures intervals with
         * says nothing about that. */
        if (!plain_stream) {
            int64_t nanoseconds = aether_clock(AETHER_CLOCK_REALTIME);
            message->arrived =
                nanoseconds > 0 ? (uint64_t)nanoseconds / UINT64_C(1000) : 0;
            for (uint64_t index = 0; index < count; ++index) {
                message->descriptors[index] = held[index];
                posix_description_hold(held[index]);
            }
            if (carried_length != 0)
                memcpy(message->control, carried_control, carried_length);
        }
        /* Publish ancillary data together with its bytes. */
        if (message != NULL)
            ulock_lock(&message_pool.lock);
        ring_lock(ring);
        uint32_t used = ring->header->used;
        if ((size_t)used + (size_t)payload > PIPE_CAPACITY) {
            ring_unlock(ring);
            if (message != NULL) {
                ulock_unlock(&message_pool.lock);
                for (uint64_t index = 0; index < count; ++index)
                    posix_description_put(message->descriptors[index]);
                session_pool_release(&message_pool, message);
            }
            result = AETHER_BUSY;
        } else {
            if (!plain_stream) {
                message->ring = ring;
                message->order = ring->next_message++;
                message->start = atomic_load_explicit(&ring->header->written,
                                                      memory_order_relaxed);
            }
            size_t tail = ((size_t)ring->header->begin + used) % PIPE_CAPACITY;
            size_t first = PIPE_CAPACITY - tail;
            if (first > payload)
                first = (size_t)payload;
            if (payload != 0) {
                memcpy(ring->buffer + tail, region, first);
                memcpy(ring->buffer, region + first, (size_t)payload - first);
            }
            ring->header->used = (uint32_t)(used + payload);
            atomic_fetch_add_explicit(&ring->header->written, payload,
                                      memory_order_relaxed);
            /* The count the ends of the ring read: it is what stops a program
             * that is moving bytes itself from walking over a message it cannot
             * see. */
            if (!plain_stream)
                ++ring->header->messages;
            control->arguments[0] = payload;
            ring_unlock(ring);
            if (message != NULL)
                ulock_unlock(&message_pool.lock);
            /* A reader asleep on an empty ring is waiting for bytes, and these
             * are bytes however they arrived. */
            ring_moved(ring, true);
        }
    }
    int released = aether_unmap(0, (uint64_t)window, size);
    return result == AETHER_OK ? released : result;
}

/* Consume bytes only if the absolute read position is unchanged. */
static size_t ring_take_at(struct posix_pipe *ring, unsigned char *target,
                           size_t amount, uint64_t start) {
    ring_lock(ring);
    uint64_t position =
        atomic_load_explicit(&ring->header->written, memory_order_relaxed) -
        ring->header->used;
    if (position != start) {
        ring_unlock(ring);
        return 0;
    }
    uint32_t used = ring->header->used;
    if (amount > used)
        amount = used;
    size_t head = ring->header->begin;
    size_t first = PIPE_CAPACITY - head;
    if (first > amount)
        first = amount;
    if (amount != 0) {
        memcpy(target, ring->buffer + head, first);
        memcpy(target + first, ring->buffer, amount - first);
    }
    ring->header->begin = (uint32_t)((head + amount) % PIPE_CAPACITY);
    ring->header->used = (uint32_t)(used - amount);
    ring_unlock(ring);
    return amount;
}

/* The same bytes, looked at rather than taken: the head of the ring is read and
 * left where it is, so the next reader -- this one or another -- is handed what
 * this one was. */
static size_t ring_peek(struct posix_pipe *ring, unsigned char *target,
                        size_t amount) {
    ring_lock(ring);
    uint32_t used = ring->header->used;
    if (amount > used)
        amount = used;
    size_t head = ring->header->begin;
    size_t first = PIPE_CAPACITY - head;
    if (first > amount)
        first = amount;
    if (amount != 0) {
        memcpy(target, ring->buffer + head, first);
        memcpy(target + first, ring->buffer, amount - first);
    }
    ring_unlock(ring);
    return used;
}

/* What a receive with nothing to take answers: the end of the stream when the
 * writers are gone, a refusal when the caller asked not to wait, and otherwise
 * nothing at all -- the completion is kept and the request is run again from
 * the top when a message arrives. */
static int
receive_without_a_message(struct posix_process *process,
                          struct posix_pipe *ring, uint64_t flags,
                          const struct aether_completion *completion) {
    if (writes_ended(ring) && ring->writers == 0)
        return AETHER_OK;
    if ((flags & AETHER_POSIX_MESSAGE_NONBLOCK) != 0)
        return AETHER_BUSY;
    process->request->message_waiting = true;
    process->request->message_completion = *completion;
    return AETHER_OK;
}

int posix_pipe_receive_message(struct posix_process *process,
                               struct aether_posix_control *control,
                               aether_handle_t memory,
                               const struct aether_completion *completion,
                               uint32_t page) {
    if (control->arguments[0] < AETHER_POSIX_FD_LIMIT) {
        struct posix_description *description =
            process->descriptors[control->arguments[0]].description;
        if (description != NULL && description->socket != NULL &&
            description->socket->inet != NULL)
            return posix_inet_message(process, control, memory, completion,
                                      page, false);
    }

    uint64_t descriptor = control->arguments[0];
    uint64_t payload_room = control->arguments[1];
    uint64_t control_room = control->arguments[2];
    uint64_t descriptor_room = control->arguments[3];
    uint64_t flags = control->arguments[4];
    struct posix_description *description =
        descriptor < AETHER_POSIX_FD_LIMIT
            ? process->descriptors[descriptor].description
            : NULL;
    bool stream =
        description != NULL && description->socket->type == POSIX_SOCKET_STREAM;
    if (payload_room > AETHER_POSIX_TRANSFER_MAX ||
        control_room > AETHER_POSIX_MESSAGE_CONTROL_MAX ||
        descriptor_room > AETHER_POSIX_MESSAGE_FD_MAX ||
        (flags & ~(uint64_t)(AETHER_POSIX_MESSAGE_NONBLOCK |
                             AETHER_POSIX_MESSAGE_CREDENTIALS |
                             AETHER_POSIX_MESSAGE_CLOEXEC |
                             AETHER_POSIX_MESSAGE_TIMESTAMP |
                             AETHER_POSIX_MESSAGE_PEEK)) != 0)
        return AETHER_INVALID;
    /* How the descriptors that arrive with a message are installed. */
    uint32_t attached = (flags & AETHER_POSIX_MESSAGE_CLOEXEC) != 0
                            ? AETHER_POSIX_FD_CLOEXEC
                            : 0;
    /* Whether the sender is reported with the message. */
    bool told_who = (flags & AETHER_POSIX_MESSAGE_CREDENTIALS) != 0 &&
                    credentials_wanted(process, control->arguments[0]);
    /* Whether the time the message arrived is reported with it, which needs the
     * same two answers the sender does and for the same reason: see
     * `credentials_wanted` and `AETHER_POSIX_MESSAGE_TIMESTAMP`. */
    bool told_when = (flags & AETHER_POSIX_MESSAGE_TIMESTAMP) != 0 &&
                     timestamp_wanted(process, control->arguments[0]);
    struct posix_pipe *ring =
        message_ring(process, control->arguments[0], false);
    if (ring == NULL) {
        if (description != NULL && description->pipe == NULL &&
            description->socket != NULL &&
            description->socket->type == POSIX_SOCKET_STREAM)
            return AETHER_POSIX_NOT_CONNECTED;
        return AETHER_BAD_HANDLE;
    }
    size_t total = message_control_at(payload_room, descriptor_room) +
                   (size_t)control_room;
    /* The room has to hold what the slots ask for, and it may hold more. */
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length < total)
        return AETHER_INVALID;
    control->arguments[0] = 0;
    control->arguments[1] = 0;
    control->arguments[2] = 0;
    control->arguments[3] = 0;
    /* A message that carries nothing but bytes -- what a read of a stream with
     * no message in it gets -- has no sender to report: there is no message for
     * one to belong to. */
    control->arguments[4] = 0;
    /* And the same for the time: a read of a stream is not a message that
     * arrived at a moment, so there is nothing to say about when it did. */
    control->arguments[5] = 0;
    /* Source addresses are returned with the message, once one is in hand. */
    control->flags = 0;
    /* A peek looks at the next message instead of taking it, which changes the
     * answer in slot 0 and nothing else: what is answered is the message's own
     * length, and what is written is the part of it that fits the room offered.
     */
    bool peeking = (flags & AETHER_POSIX_MESSAGE_PEEK) != 0;
    /* A zero-byte stream receive consumes neither bytes nor ancillary data. */
    if (stream && payload_room == 0 && !peeking)
        return AETHER_OK;
    if (total == 0) {
        /* Nothing was offered, so there is nothing this request could write --
         * and for a receive that is not looking at anything that is the whole
         * of the answer. */
        if (!peeking)
            return AETHER_OK;
        struct pipe_message *head = message_at_head(ring);
        if (head == NULL) {
            control->arguments[0] = ring_peek(ring, NULL, 0);
            return AETHER_OK;
        }
        control->arguments[0] = head->length;
        session_pool_put(&message_pool, head);
        return AETHER_OK;
    }
    struct pipe_front front = message_front(ring);
    struct pipe_message *message = front.message;
    uint32_t used = front.used;
    size_t bound = front.plain;
    /* A peek is never a wait. */
    if (peeking && message == NULL && used == 0) {
        control->arguments[0] = 0;
        return AETHER_OK;
    }
    /* Nothing to take, whether because the ring is empty or because the bytes
     * that are there belong to a message that has not wholly arrived. */
    if (message == NULL && bound == 0 && !peeking)
        return receive_without_a_message(process, ring, flags, completion);
    bool source_known = message != NULL && message->source_known;
    struct posix_message_source source =
        source_known ? message->source : (struct posix_message_source){0};
    size_t unix_length =
        message && !told_when ? message->unix_source_length : 0;
    size_t source_room = unix_length > AETHER_POSIX_MESSAGE_SOURCE_MAX
                             ? unix_length
                             : AETHER_POSIX_MESSAGE_SOURCE_MAX;
    /* A caller can receive just the payload without reserving address space. */
    if (completion->length - total < source_room)
        unix_length = 0;
    if (source_known && completion->length - total < source_room) {
        session_pool_put(&message_pool, message);
        return AETHER_INVALID;
    }
    /* The source address occupies the reserved tail of the receive region. */
    size_t mapped_length =
        source_known || unix_length ? (size_t)completion->length : total;
    size_t size = (mapped_length + page - 1) & ~((size_t)page - 1);
    int64_t window = aether_map_any(0, memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0) {
        session_pool_put(&message_pool, message);
        return (int)window;
    }
    unsigned char *region = (void *)(uintptr_t)window;
    if (unix_length) {
        memcpy(region + completion->length - source_room, &message->unix_source,
               unix_length);
    }
    int result = AETHER_OK;
    if (message != NULL && peeking) {
        /* The message is looked at and left where it is: its bytes are copied
         * as far as the room goes, and what is answered is how long it is
         * rather than how much of it fitted. */
        size_t amount =
            message->length < payload_room ? message->length : payload_room;
        control->arguments[0] = message->length;
        (void)ring_peek(ring, region, amount);
    } else if (message != NULL) {
        size_t rights_length = message->count == 0
                                   ? 0
                                   : (16 + message->count * 4 + 7) & ~(size_t)7;
        /* Stream control data accompanies the first received bytes even when
         * the caller leaves the rest of the payload in the ring. */
        bool fits = (stream || message->length <= payload_room) &&
                    message->count <= descriptor_room &&
                    message->control_length <= control_room &&
                    rights_length <= control_room - message->control_length;
        /* Room for every descriptor is asked for before a byte is taken: a
         * message that installed half of what it carried, or none of it after
         * its bytes were already out of the stream, would be a message
         * delivered wrongly. */
        if (fits && posix_descriptor_room(process) < message->count) {
            (void)aether_unmap(0, (uint64_t)window, size);
            session_pool_put(&message_pool, message);
            return AETHER_LIMIT;
        }
        size_t amount =
            message->length < payload_room ? message->length : payload_room;
        size_t taken = ring_take_at(ring, region, amount, message->start);
        control->arguments[0] = taken;
        /* The message was at the head when it was looked for and is not there
         * now: another reader on this ring took it. */
        if (taken == 0 && amount != 0) {
            session_pool_put(&message_pool, message);
            (void)aether_unmap(0, (uint64_t)window, size);
            return receive_without_a_message(process, ring, flags, completion);
        }
        if (!fits) {
            /* The bytes were taken and what came with them was not. */
            bool truncated = !stream && message->length > payload_room;
            message_release(message);
            control->arguments[3] =
                AETHER_POSIX_MESSAGE_TRUNCATED |
                (truncated ? AETHER_POSIX_MESSAGE_PAYLOAD_TRUNCATED : 0U);
        } else {
            struct posix_description *carried[AETHER_POSIX_MESSAGE_FD_MAX];
            unsigned char carried_control[AETHER_POSIX_MESSAGE_CONTROL_MAX];
            unsigned int carried_count = message->count;
            size_t carried_length = message->control_length;
            uint32_t carried_sender = message->sender;
            uint32_t carried_uid = message->uid;
            uint32_t carried_gid = message->gid;
            uint64_t carried_arrival = message->arrived;
            for (unsigned int index = 0; index < carried_count; ++index)
                carried[index] = message->descriptors[index];
            if (carried_length != 0)
                memcpy(carried_control, message->control, carried_length);
            /* What the message was carrying is taken out of it before it is let
             * go, and the descriptors are taken out by the count going to zero:
             * what has been handed over belongs to the receiver now, and
             * letting the message go must not let go of that. */
            message->count = 0;
            message_release(message);
            for (unsigned int index = 0; index < carried_count; ++index) {
                int installed = posix_attach_description(
                    process, 0, carried[index], attached);
                if (installed < 0) {
                    for (unsigned int rest = index; rest < carried_count;
                         ++rest)
                        posix_description_put(carried[rest]);
                    result = installed;
                    break;
                }
                int32_t number = (int32_t)installed;
                memcpy(region + (size_t)payload_room + index * sizeof(number),
                       &number, sizeof(number));
                /* The hold the message was carrying is the descriptor's now,
                 * and that is the whole of how it changes hands: what keeps a
                 * description alive after this is the descriptor, and a
                 * descriptor is what the alias list counts. */
                posix_description_put(carried[index]);
            }
            if (result == AETHER_OK && carried_length != 0)
                memcpy(region +
                           message_control_at(payload_room, descriptor_room),
                       carried_control, carried_length);
            if (result == AETHER_OK) {
                control->arguments[1] = carried_length;
                control->arguments[2] = carried_count;
                /* Being told who sent it and being told a number are two
                 * things: a message from the machine has the machine's number,
                 * which is zero, so the number alone cannot say whether there
                 * is a sender at all. */
                if (told_who) {
                    control->arguments[3] |= AETHER_POSIX_MESSAGE_SENDER;
                    control->arguments[4] = carried_sender;
                    if (sizeof(struct message_credentials) <=
                        control_room - carried_length - rights_length) {
                        const struct message_credentials credentials = {
                            .header = {28, 1, 2},
                            .pid = (int32_t)carried_sender,
                            .uid = carried_uid,
                            .gid = carried_gid};
                        memcpy(region +
                                   message_control_at(payload_room,
                                                      descriptor_room) +
                                   carried_length,
                               &credentials, sizeof(credentials));
                        control->arguments[1] += sizeof(credentials);
                    } else {
                        control->arguments[3] |= AETHER_POSIX_MESSAGE_TRUNCATED;
                    }
                }
                if (told_when)
                    control->arguments[5] = carried_arrival;
            }
        }
    } else {
        /* The room is asked for and the bytes are taken in one step, so what is
         * answered is what was there rather than what was there a moment ago:
         * the far end of the ring is a program that may have written more, or
         * read some of it, in between. */
        control->arguments[0] =
            peeking ? ring_peek(ring, region, (size_t)payload_room)
                    : ring_take_at(ring, region,
                                   bound < (size_t)payload_room
                                       ? bound
                                       : (size_t)payload_room,
                                   front.position);
        if (!peeking && control->arguments[0] == 0 && bound != 0) {
            (void)aether_unmap(0, (uint64_t)window, size);
            return receive_without_a_message(process, ring, flags, completion);
        }
    }
    if (unix_length) {
        control->arguments[3] |= unix_length > AETHER_POSIX_MESSAGE_SOURCE_MAX
                                     ? AETHER_POSIX_MESSAGE_EXTENDED_ADDRESS
                                     : AETHER_POSIX_MESSAGE_ADDRESS;
        control->arguments[5] = unix_length;
    } else if (source_known) {
        const struct {
            uint16_t family;
            uint16_t padding;
            uint32_t port;
            uint32_t groups;
        } address = {16, 0, source.port, source.groups};
        memcpy(region + completion->length - AETHER_POSIX_MESSAGE_SOURCE_MAX,
               &address, sizeof(address));
        control->arguments[3] |= AETHER_POSIX_MESSAGE_ADDRESS;
        control->arguments[5] = sizeof(address);
    }
    /* Bytes left the ring, which is what a writer asleep on a full one is
     * waiting for. */
    if (!peeking)
        ring_moved(ring, false);
    int released = aether_unmap(0, (uint64_t)window, size);
    /* The walk's reference, and the pool's if the message was released above:
     * this is what puts the room back, and it is the last read of the message
     * either way. */
    session_pool_put(&message_pool, message);
    return result == AETHER_OK ? released : result;
}

void posix_pipe_observe(struct aether_queue_wait *wait) {
    const struct aether_queue_header *header = (void *)queue_mapping;
    *wait = (struct aether_queue_wait){queue, aether_queue_sequence(header)};
}

bool posix_pipe_poll(uint64_t now) {
    bool work = false;
    for (size_t count = 0; count < 32; ++count) {
        struct aether_completion completion;
        aether_handle_t payload;
        int result = aether_queue_receive(queue, (void *)queue_mapping,
                                          &completion, &payload);
        if (result != AETHER_OK)
            break;
        receive(&completion, payload, now);
        work = true;
    }
    /* A client that has gone away leaves a channel behind that says so, and
     * asking about it is a system call -- one per request in flight, for an
     * answer that does not change between turns. */
    bool probe = status_countdown == 0;
    status_countdown = probe ? STATUS_INTERVAL : status_countdown - 1;
    /* And the walk happens only when there is something to walk for -- see
     * `sessions_dirty`. */
    if (!probe &&
        (atomic_load_explicit(&sessions_dirty, memory_order_acquire) == 0 ||
         !atomic_exchange_explicit(&sessions_dirty, 0, memory_order_acq_rel)))
        return work;
    /* The list of the requests there are. */
    size_t count = 0;
    bool again = false;
    void **taken = session_pool_collect(&sessions, every_session, NULL, &count);
    for (size_t at = 0; at < count; ++at) {
        struct pipe_session *session = taken[at];
        if (probe && aether_channel_status(session->reply) != AETHER_OK) {
            release_session(session);
            work = true;
        } else {
            if (session->pending)
                work |= progress(session, now);
            if (session->responding) {
                struct aether_stream_control control = {
                    .version = AETHER_STREAM_VERSION,
                    .operation = session->operation,
                    .status = session->status,
                    .length = session->status == AETHER_OK ? session->done : 0};
                struct aether_message message = {.cookie = session->cookie,
                                                 .control_length =
                                                     sizeof(control)};
                if (session->operation == AETHER_STREAM_CONNECT &&
                    session->status == AETHER_OK) {
                    message.capability = session->channel;
                    message.rights = AMBUS_CHANNEL_RIGHTS;
                }
                memcpy(message.control, &control, sizeof(control));
                int result = aether_channel_send(session->reply, &message);
                /* The client not having read the last answer yet is not a
                 * failure: the answer is kept and offered again next turn, so
                 * the turn moves on without it rather than asking again
                 * immediately. */
                if (result != AETHER_BUSY || now >= session->deadline) {
                    session->responding = false;
                    work = true;
                    if (result != AETHER_OK || !session->end->open)
                        release_session(session);
                }
            } else if (!session->pending && !session->end->open) {
                release_session(session);
                work = true;
            }
        }
        /* Whether this one still wants looking at after all of that: a request
         * in flight is driven a turn at a time and an answer that could not be
         * sent is offered again. */
        again = session->pending || session->responding || again;
        /* The collector's reference, and the pool's if the request was
         * released above: either way this is the last use of the session. */
        session_pool_put(&sessions, session);
    }
    /* Raised again before the word is let go of, because the only thing that
     * can bring this walk back is the word: the arrival that would have raised
     * it has been consumed, and what the walk just found is the reason to come
     * again. */
    if (again)
        atomic_store_explicit(&sessions_dirty, 1, memory_order_release);
    ufree(taken);
    return work;
}
