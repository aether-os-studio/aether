#include "fsclient.h"
#include "fscache.h"

#include <aether/ambus.h>
#include <aether/fs.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

/* The service answers one call per session at a time, so a call that has to
 * wait makes the whole sequence it belongs to wait. */
#define FSCLIENT_TRANSCRIPT_LIMIT 1024
#define FSCLIENT_DIRECTORY_BATCH                                               \
    (AETHER_FS_MAX_TRANSFER / sizeof(struct aether_fs_dirent))

/* A chain of (parent, name) pairs, enough to give an open directory its own
 * path back. */
#define FSCLIENT_NAME_LIMIT 32

/* A symbolic link's target is read during the lookup that found it and used
 * before the next call is made, so the transcript is where it has to be kept: a
 * resolution that is replayed must find the bytes again. */
#define FSCLIENT_LINK_MAX 256

/* ext2 numbers its inodes from the root at 2 inside a 32-bit space. The ones
 * this client hands out carry a tag so that no other filesystem claims one. */
#define FSCLIENT_TAG (UINT64_C(1) << 41)
#define FSCLIENT_INODE_MASK (FSCLIENT_TAG - 1)
#define FSCLIENT_ROOT UINT64_C(2)

/* How often to ask the bus for the service. */
#define FSCLIENT_RETRY_INTERVAL UINT64_C(250000000)

/* How long one call may be waited on before the service is taken to be not
 * answering at all. */
#define FSCLIENT_CALL_TIMEOUT UINT64_C(2000000000)

/* The session cookie and the ones the bus lookups carry live below the range
 * the service calls use, so that a reply can be told apart by its cookie alone
 * before its control is read. */
#define FSCLIENT_CONNECT_COOKIE UINT64_C(1)
#define FSCLIENT_COOKIE_BASE (UINT64_C(1) << 32)

enum fsclient_state {
    FSCLIENT_IDLE,
    FSCLIENT_RESOLVING,
    FSCLIENT_CONNECTING,
    FSCLIENT_READY,
};

/* One call of a resolution and the answer it got. */
/* The three numbers a call may carry besides its operation, its inode and its
 * name, which are the ones an inode's own record is made of. */
struct fsclient_fields {
    uint64_t mode;
    uint32_t uid;
    uint32_t gid;
};

struct fsclient_answer {
    uint32_t operation;
    int32_t status;
    uint64_t inode;
    uint64_t offset;
    uint32_t length;
    uint32_t received;
    uint16_t name_length;
    uint16_t reserved;
    struct fsclient_fields fields;
    char name[AETHER_FS_NAME_MAX + 1];
    /* Where a read's bytes go. */
    uint8_t *destination;
    struct aether_fs_dirent *dirents;
    /* The bytes a reply carries. A link's target is kept here as well, because
     * following one takes a second call before the first can be handed back. */
    union {
        struct aether_fs_stat stat;
        struct aether_fs_dirent dirent;
        struct aether_fs_space space;
        uint8_t link[FSCLIENT_LINK_MAX];
    } reply;
};

struct fsclient_name {
    uint64_t identifier;
    uint64_t parent;
    /* When this name was last asked for, in the order the records were made
     * and used. The oldest value is the one a new name takes the place of. */
    uint64_t used;
    char name[AETHER_POSIX_NAME_MAX];
};

static int state = FSCLIENT_IDLE;
static aether_handle_t service;
static aether_handle_t session;
static aether_handle_t queue;
static aether_handle_t reply;
static uintptr_t queue_mapping;
static aether_handle_t memory;
static uint8_t *scratch;
static size_t scratch_size;
static uint64_t lookup_cookie = FSCLIENT_CONNECT_COOKIE;
static uint64_t retry_at;
static bool watching;

/* Where this filesystem answers for. */
static struct posix_mount_names mount_names;
static bool mounted;

/* What a mount request asked for: which service to resolve, and where the
 * program that asked for it said the filesystem goes. */
static char wanted_service[POSIX_FSCLIENT_SERVICE_MAX];
static char wanted_path[POSIX_MOUNT_PATH_MAX];
/* What the mount will say it was made from and is: the device node the request
 * named rather than the bus name the service answers to, because what a program
 * wrote on its command line is what it should be told back, and the number
 * behind that node so the table can report which device it is. */
static char wanted_source[POSIX_MOUNT_PATH_MAX];
static uint32_t wanted_device;
/* What the mount was asked to be. */
static uint32_t wanted_flags;
static bool wanted;

/* The byte functions this build of the C library carries, and nothing else: two
 * strings are the same when they are as long as each other and the bytes agree.
 */
static bool same(const char *text, const char *other) {
    size_t length = strlen(other);
    return strlen(text) == length && memcmp(text, other, length) == 0;
}

static struct fsclient_answer transcript[FSCLIENT_TRANSCRIPT_LIMIT];
static struct fs_metadata_cache metadata_cache;
static _Atomic size_t transcript_count;
static size_t replay;
/* Valid only within one hold; replay rebuilds the cursor from its answers. */
static const struct fsclient_answer *directory_batch;
static size_t directory_index;
static uint64_t directory_cursor;
static uint64_t directory_inode;
static char directory_path[AETHER_POSIX_PATH_MAX];
static _Atomic bool inflight;
static uint64_t inflight_cookie;
static uint64_t next_cookie = FSCLIENT_COOKIE_BASE;

static _Atomic uint64_t active_cookie;
static _Atomic bool holding;

/* A hold whose calls block instead of being replayed. */
static bool serial;
static struct fsclient_answer serial_answer;
static bool serial_ready;
static _Atomic uint32_t serial_word;
static uint32_t serial_generation;

static struct fsclient_name names[FSCLIENT_NAME_LIMIT];
static size_t name_count;
static uint64_t name_clock;

/* The client is one object shared by every process on the machine, and it was
 * reached by one thread at a time for as long as the server was one thread. */
static struct ulock lock;

/* ------------------------------------------------------------ the session */

static void release(void) {
    if (scratch != NULL)
        (void)aether_unmap(0, (uintptr_t)scratch, scratch_size);
    if (memory != 0)
        (void)aether_destroy_handle(memory);
    if (queue_mapping != 0) {
        const struct aether_queue_header *header =
            (const struct aether_queue_header *)queue_mapping;
        (void)aether_unmap(0, queue_mapping, header->mapping_size);
    }
    if (queue != 0)
        (void)aether_destroy_handle(queue);
    if (session != 0)
        (void)aether_destroy_handle(session);
    if (service != 0)
        (void)aether_destroy_handle(service);
    service = 0;
    session = 0;
    queue = 0;
    reply = 0;
    queue_mapping = 0;
    memory = 0;
    scratch = NULL;
    scratch_size = 0;
}

/* The queue, the scratch memory and the channel the service answers on. */
static bool open_ends(void) {
    int64_t handle = aether_queue_create(16);
    if (handle < 0)
        return false;
    queue = (aether_handle_t)handle;
    handle = aether_queue_map(queue, 0, 0);
    if (handle < 0) {
        release();
        return false;
    }
    queue_mapping = (uintptr_t)handle;
    handle = aether_memory_create(AETHER_FS_MAX_TRANSFER,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0) {
        release();
        return false;
    }
    memory = (aether_handle_t)handle;
    handle = aether_map_any(0, memory, 0, AETHER_FS_MAX_TRANSFER,
                            AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0) {
        release();
        return false;
    }
    scratch = (uint8_t *)handle;
    scratch_size = AETHER_FS_MAX_TRANSFER;
    /* Everything the bus and the service say comes back here: the request for
     * the service goes out with this as its reply, and the session it names
     * carries on the same queue. */
    handle = aether_channel_create(queue);
    if (handle < 0) {
        release();
        return false;
    }
    reply = (aether_handle_t)handle;
    return true;
}

int posix_fsclient_request(aether_handle_t bus, const char *bus_name,
                           const char *path, const char *source,
                           uint32_t device, uint32_t flags) {
    if (wanted) {
        if (same(wanted_path, path))
            return posix_fsclient_start(bus);
        /* One disk filesystem is reached at a time. */
        if (!mounted)
            return AETHER_BUSY;
        return posix_vfs_bind_mount(wanted_path, path);
    }
    size_t length = strlen(bus_name);
    if (length == 0 || length >= sizeof(wanted_service))
        return AETHER_INVALID;
    memcpy(wanted_service, bus_name, length + 1);
    length = strlen(path);
    if (length == 0 || length >= sizeof(wanted_path))
        return AETHER_INVALID;
    memcpy(wanted_path, path, length + 1);
    length = strlen(source);
    if (length == 0 || length >= sizeof(wanted_source))
        return AETHER_INVALID;
    memcpy(wanted_source, source, length + 1);
    wanted_device = device;
    wanted_flags = flags;
    /* The filesystem reads the paths it is given relative to where it is
     * mounted, so the place must be one it can take off the front of a path
     * later. */
    int result = posix_vfs_name_add(&mount_names, path);
    if (result != AETHER_OK)
        return result;
    wanted = true;
    return posix_fsclient_start(bus);
}

int posix_fsclient_start(aether_handle_t bus) {
    if (!wanted)
        return AETHER_BUSY;
    if (state == FSCLIENT_READY) {
        if (mounted)
            return AETHER_EXISTS;
        int result = posix_vfs_mount(
            wanted_path, &posix_fsclient_filesystem, NULL,
            &(struct posix_mount_origin){.source = wanted_source,
                                         .device = wanted_device,
                                         .flags = wanted_flags});
        if (result == AETHER_OK || result == AETHER_EXISTS)
            mounted = true;
        return result;
    }
    /* Asking is decided under the lock and the state the asking leaves behind
     * is written before the question goes out. */
    ulock_lock(&lock);
    if (state != FSCLIENT_IDLE) {
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    if (queue_mapping == 0 && !open_ends()) {
        ulock_unlock(&lock);
        return AETHER_LIMIT;
    }
    /* Left with the bus so that the service registering later wakes this wait
     * rather than being asked about on a timer. */
    if (!watching && wanted_service[0] != 0 &&
        ambus_watch(bus, reply, wanted_service, 0) == AETHER_OK)
        watching = true;
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < retry_at) {
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    retry_at = now + FSCLIENT_RETRY_INTERVAL;
    ++lookup_cookie;
    if (lookup_cookie == FSCLIENT_CONNECT_COOKIE ||
        lookup_cookie >= FSCLIENT_COOKIE_BASE)
        lookup_cookie = FSCLIENT_CONNECT_COOKIE + 1;
    uint64_t cookie = lookup_cookie;
    state = FSCLIENT_RESOLVING;
    ulock_unlock(&lock);
    int result = ambus_lookup(bus, reply, wanted_service, cookie);
    if (result != AETHER_OK) {
        /* Nothing was asked, so the state that said it had been is taken
         * back and the next turn asks again. */
        ulock_lock(&lock);
        if (state == FSCLIENT_RESOLVING && lookup_cookie == cookie)
            state = FSCLIENT_IDLE;
        ulock_unlock(&lock);
        return result;
    }
    return AETHER_BUSY;
}

bool posix_fsclient_ready(void) { return mounted; }

/* Whether a request that reaches the filesystem has no one to ask: it was
 * mounted, and the service that answered for it has gone. */
bool posix_fsclient_frozen(void) { return mounted && state != FSCLIENT_READY; }

void posix_fsclient_observe(struct aether_queue_wait *wait) {
    if (queue_mapping == 0) {
        *wait = (struct aether_queue_wait){0, 0};
        return;
    }
    const struct aether_queue_header *header =
        (const struct aether_queue_header *)queue_mapping;
    *wait = (struct aether_queue_wait){
        queue, atomic_load_explicit(&header->tail, memory_order_acquire)};
}

/* ----------------------------------------------------------- the answers */

/* The bus has answered with a channel to the service. Ask it for a session on
 * the same queue, which is what everything afterwards goes through. */
static void resolved(aether_handle_t capability) {
    service = capability;
    int result = aether_fs_connect(service, reply, FSCLIENT_CONNECT_COOKIE);
    if (result != AETHER_OK) {
        (void)aether_destroy_handle(service);
        service = 0;
        state = FSCLIENT_IDLE;
        return;
    }
    state = FSCLIENT_CONNECTING;
}

static bool connects(const struct aether_completion *completion,
                     aether_handle_t capability) {
    if (capability == 0 || completion->cookie != FSCLIENT_CONNECT_COOKIE)
        return false;
    struct aether_fs_control control;
    if (aether_fs_decode(completion, &control) != AETHER_OK)
        return false;
    return control.operation == AETHER_FS_CONNECT && control.status == 0;
}

/* Let go of a session the service has ended, so that the next call opens
 * another one. */
/* Answer a serial caller that is asleep on a call which will never be answered
 * after all. */
static bool fail_waiting(int32_t status) {
    if (!serial || !inflight)
        return false;
    serial_answer.status = status;
    serial_answer.received = 0;
    serial_ready = true;
    inflight = false;
    atomic_store_explicit(&serial_word, ++serial_generation,
                          memory_order_release);
    return true;
}

static bool drop_session(void) {
    fs_metadata_clear(&metadata_cache);
    bool waking = fail_waiting(AETHER_CLOSED);
    /* A call on the wire when the session went was never answered: it comes
     * out of the transcript to be run again, not read back as its answer. */
    if (inflight && !serial && transcript_count != 0 &&
        transcript[transcript_count - 1].status == AETHER_BUSY)
        --transcript_count;
    inflight = false;
    if (session != 0)
        (void)aether_destroy_handle(session);
    session = 0;
    if (service != 0)
        (void)aether_destroy_handle(service);
    service = 0;
    state = FSCLIENT_IDLE;
    return waking;
}

bool posix_fsclient_poll(void) {
    if (queue_mapping == 0)
        return false;
    /* The answers collected here are appended to the transcript a turn is
     * replaying, so this is the same state `submit` writes and takes the same
     * lock. */
    ulock_lock(&lock);
    bool work = false;
    bool waking = false;
    for (size_t count = 0; count < 8; ++count) {
        struct aether_completion completion;
        aether_handle_t capability;
        int result = aether_queue_receive(
            queue, (const struct aether_queue_header *)queue_mapping,
            &completion, &capability);
        if (result != AETHER_OK) {
            /* A queue that will not be read from again is a session that is
             * over, and saying so here is what turns the next call into a new
             * one rather than a refusal with no session behind it. */
            if (result == AETHER_CLOSED && state == FSCLIENT_READY)
                waking |= drop_session();
            break;
        }
        work = true;
        /* Nothing this client asks for carries cookie zero: that is the
         * subscription's reply and the notices the name makes. */
        if (completion.cookie == 0) {
            struct ambus_control notice;
            if (ambus_decode(&completion, &notice) == AETHER_OK &&
                notice.operation == AMBUS_NOTICE)
                retry_at = 0;
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        if (state == FSCLIENT_RESOLVING) {
            struct ambus_control control = {0};
            if (capability != 0 && completion.cookie == lookup_cookie &&
                completion.flags == AETHER_COMPLETION_CHANNEL &&
                ambus_decode(&completion, &control) == AETHER_OK &&
                control.operation == AMBUS_LOOKUP &&
                control.status == AETHER_OK) {
                resolved(capability);
            } else {
                /* No such service yet, or no answer worth having; the next
                   attempt asks again. */
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                state = FSCLIENT_IDLE;
            }
            continue;
        }
        if (state == FSCLIENT_CONNECTING) {
            if (connects(&completion, capability)) {
                session = capability;
                state = FSCLIENT_READY;
            } else {
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                if (service != 0)
                    (void)aether_destroy_handle(service);
                service = 0;
                state = FSCLIENT_IDLE;
            }
            continue;
        }
        if (!inflight || completion.cookie != inflight_cookie ||
            completion.offset != 0) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        struct aether_fs_control control;
        if (aether_fs_decode(&completion, &control) != AETHER_OK) {
            control = (struct aether_fs_control){.status = AETHER_INVALID};
        }
        /* Where the answer goes depends on who asked for it. */
        struct fsclient_answer *answer =
            serial ? &serial_answer : &transcript[transcript_count - 1];
        answer->status = control.status;
        answer->received = (uint32_t)control.length;
        if (control.status == 0) {
            switch (answer->operation) {
            case AETHER_FS_STAT:
            case AETHER_FS_LOOKUP:
            case AETHER_FS_CREATE:
            case AETHER_FS_MKDIR:
            case AETHER_FS_UNLINK:
                if (control.length >= sizeof(struct aether_fs_stat))
                    memcpy(&answer->reply.stat, scratch,
                           sizeof(struct aether_fs_stat));
                break;
            case AETHER_FS_STATS:
                if (control.length >= sizeof(struct aether_fs_space))
                    memcpy(&answer->reply.space, scratch,
                           sizeof(struct aether_fs_space));
                break;
            case AETHER_FS_READDIR:
                if (control.length > answer->length ||
                    control.length % sizeof(struct aether_fs_dirent) != 0) {
                    answer->status = AETHER_INVALID;
                } else if (control.length != 0) {
                    answer->dirents = umalloc((size_t)control.length);
                    if (answer->dirents == NULL)
                        answer->status = AETHER_NO_MEMORY;
                    else
                        memcpy(answer->dirents, scratch,
                               (size_t)control.length);
                }
                break;
            case AETHER_FS_READ:
                if (control.length > answer->length ||
                    control.length > scratch_size) {
                    answer->status = AETHER_INVALID;
                    break;
                }
                if (control.length != 0 && answer->destination != NULL)
                    memcpy(answer->destination, scratch,
                           (size_t)control.length);
                if (control.length != 0 && control.length <= FSCLIENT_LINK_MAX)
                    memcpy(answer->reply.link, scratch, (size_t)control.length);
                break;
            default:
                break;
            }
        }
        inflight = false;
        if ((answer->operation == AETHER_FS_STAT ||
             answer->operation == AETHER_FS_LOOKUP) &&
            (answer->status != AETHER_OK ||
             answer->received == sizeof(struct aether_fs_stat)))
            fs_metadata_put(&metadata_cache, answer->operation, answer->inode,
                            answer->name_length != 0 ? answer->name : NULL,
                            answer->status, &answer->reply.stat);
        if (serial) {
            /* The answer is on the slot and the caller is asleep on the word;
             * the bump is inside the same critical section as the answer, so a
             * waiter that read the word cannot have missed what it is for. */
            serial_ready = true;
            atomic_store_explicit(&serial_word, ++serial_generation,
                                  memory_order_release);
            waking = true;
        }
        /* A session the service has ended is one this client can no longer ask
         * anything on, and it is what the kernel's CLOSED means whichever end
         * closed it: the answer that arrives is the last one this session will
         * give. */
        if (control.status == AETHER_CLOSED && state == FSCLIENT_READY) {
            if (session != 0)
                (void)aether_destroy_handle(session);
            session = 0;
            if (service != 0)
                (void)aether_destroy_handle(service);
            service = 0;
            state = FSCLIENT_IDLE;
        }
    }
    ulock_unlock(&lock);
    /* Woken after the lock is given up, so that the caller whose answer this
     * is does not wake into a lock the loop is still holding. */
    if (waking)
        (void)aether_futex_wake((const uint32_t *)&serial_word, 1);
    return work;
}

int posix_fsclient_begin(uint64_t cookie) {
    /* Taken and given back as one step, which is the whole of what makes the
     * hold a hold: two turns that both found it free and both took it are two
     * turns in the client, and the second one's transcript is the first one's
     * answers read back as though they were its own. */
    ulock_lock(&lock);
    if (holding && active_cookie != cookie) {
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    if (!holding) {
        active_cookie = cookie;
        holding = true;
        transcript_count = 0;
        inflight = false;
        /* Whose hold this is decides how its calls end, and only the request
         * that takes the hold says so: a request that finds it already holding
         * for its own cookie is one that was parked and is running again, and
         * what it is running again in is still the kind of hold it took. */
        serial = false;
        serial_ready = false;
    }
    replay = 0;
    directory_batch = NULL;
    directory_inode = 0;
    ulock_unlock(&lock);
    return AETHER_OK;
}

/* The hold for a request that will not be run again: the one that is starting a
 * program. */
int posix_fsclient_begin_serial(uint64_t cookie) {
    ulock_lock(&lock);
    if (holding && active_cookie != cookie) {
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    if (!holding) {
        active_cookie = cookie;
        holding = true;
        transcript_count = 0;
        inflight = false;
        serial = true;
        serial_ready = false;
    }
    replay = 0;
    directory_batch = NULL;
    directory_inode = 0;
    ulock_unlock(&lock);
    return AETHER_OK;
}

static bool finish_locked(void) {
    /* A hold given back while its caller is asleep on a call is a caller that
     * would sleep for ever: nothing is left that could answer it. */
    bool waking = fail_waiting(AETHER_CLOSED);
    for (size_t index = 0; index < transcript_count; ++index)
        ufree(transcript[index].dirents);
    ufree(serial_answer.dirents);
    serial_answer.dirents = NULL;
    directory_batch = NULL;
    directory_inode = 0;
    holding = false;
    active_cookie = 0;
    transcript_count = 0;
    inflight = false;
    serial = false;
    serial_ready = false;
    return waking;
}

void posix_fsclient_finish(void) {
    ulock_lock(&lock);
    bool waking = finish_locked();
    ulock_unlock(&lock);
    if (waking)
        (void)aether_futex_wake((const uint32_t *)&serial_word, 1);
}

void posix_fsclient_release(uint64_t cookie) {
    /* A cookie that is not the one being held is a process giving up something
     * it does not have, which is most of them: only the request that took the
     * client has anything to give back, and only one request at a time can
     * have. */
    ulock_lock(&lock);
    bool waking = holding && active_cookie == cookie && finish_locked();
    ulock_unlock(&lock);
    if (waking)
        (void)aether_futex_wake((const uint32_t *)&serial_word, 1);
}

bool posix_fsclient_holding(void) { return holding; }

bool posix_fsclient_owned_by(uint64_t cookie) {
    return holding && active_cookie != cookie;
}

bool posix_fsclient_pending(void) { return inflight; }

bool posix_fsclient_idle(void) { return !inflight && transcript_count == 0; }

bool posix_fsclient_watching(void) { return queue_mapping != 0; }

static bool same_key(const struct fsclient_answer *answer, uint32_t operation,
                     uint64_t inode, uint64_t offset, const char *name,
                     uint32_t length, uint16_t name_length,
                     const struct fsclient_fields *fields) {
    if (answer->operation != operation || answer->inode != inode ||
        answer->offset != offset || answer->length != length ||
        answer->name_length != name_length)
        return false;
    /* What an inode's record is to be made of is part of what the call is, and
     * a replay that met a different one would be answering a question nobody
     * asked: the caller is told its own calls disagree with each other rather
     * than being handed the answer to a call it did not make. */
    if (fields != NULL && (answer->fields.mode != fields->mode ||
                           answer->fields.uid != fields->uid ||
                           answer->fields.gid != fields->gid))
        return false;
    return name_length == 0 || memcmp(answer->name, name, name_length) == 0;
}

/* Sleep until the loop deposits the answer to the call that was just issued,
 * and hand back its status. */
static int serial_wait(const struct fsclient_answer **answer) {
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + FSCLIENT_CALL_TIMEOUT;
    for (;;) {
        ulock_lock(&lock);
        if (serial_ready) {
            int status = serial_answer.status;
            if (answer != NULL)
                *answer = &serial_answer;
            ulock_unlock(&lock);
            return status;
        }
        uint32_t seen =
            atomic_load_explicit(&serial_word, memory_order_relaxed);
        ulock_unlock(&lock);
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            break;
        (void)aether_futex_wait((const uint32_t *)&serial_word, seen, deadline);
    }
    ulock_lock(&lock);
    /* An answer that arrived as the deadline passed is still an answer. */
    if (serial_ready) {
        int status = serial_answer.status;
        if (answer != NULL)
            *answer = &serial_answer;
        ulock_unlock(&lock);
        return status;
    }
    if (inflight) {
        /* The call is abandoned and its session with it, so that a late answer
         * to it cannot be taken for an answer to the next one: the poll matches
         * by cookie and the cookies only go up, so an answer to a call this
         * client has stopped waiting for is discarded where it arrives. */
        inflight = false;
        (void)drop_session();
    }
    ulock_unlock(&lock);
    return AETHER_TIMED_OUT;
}

/* Issue one call, or hand back the answer it already has. */
static int submit(uint32_t operation, uint64_t inode, uint64_t offset,
                  const char *name, uint32_t length,
                  const struct fsclient_fields *fields, uint8_t *destination,
                  const struct fsclient_answer **answer) {
    if (answer != NULL)
        *answer = NULL;
    uint16_t name_length = 0;
    if (name != NULL) {
        size_t counted = strlen(name);
        if (counted == 0 || counted > AETHER_FS_NAME_MAX)
            return AETHER_INVALID;
        name_length = (uint16_t)counted;
        if (length < (uint32_t)counted + 1)
            length = (uint32_t)counted + 1;
    }
    if (replay < transcript_count) {
        const struct fsclient_answer *known = &transcript[replay];
        if (!same_key(known, operation, inode, offset, name, length,
                      name_length, fields))
            return AETHER_INVALID;
        ++replay;
        if (answer != NULL)
            *answer = known;
        return known->status;
    }
    /* Everything from here is the client's own state: the call that is in
     * flight, the cookie it is in flight under, the transcript the replay reads
     * and the scratch buffer a name is copied into. */
    ulock_lock(&lock);
    if (inflight) {
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    int cached_status;
    struct aether_fs_stat cached_stat = {0};
    if (fs_metadata_get(&metadata_cache, operation, inode, name, &cached_status,
                        &cached_stat)) {
        if (!serial && transcript_count == FSCLIENT_TRANSCRIPT_LIMIT) {
            ulock_unlock(&lock);
            return AETHER_LIMIT;
        }
        struct fsclient_answer *known =
            serial ? &serial_answer : &transcript[transcript_count++];
        if (serial) {
            ufree(serial_answer.dirents);
            if (directory_batch == &serial_answer)
                directory_batch = NULL;
        }
        *known = (struct fsclient_answer){
            .operation = operation,
            .status = cached_status,
            .inode = inode,
            .offset = offset,
            .length = length,
            .name_length = name_length,
            .received = cached_status == AETHER_OK ? sizeof(cached_stat) : 0,
            .reply.stat = cached_stat};
        if (name_length != 0)
            memcpy(known->name, name, (size_t)name_length + 1);
        if (!serial)
            ++replay;
        if (answer != NULL)
            *answer = known;
        ulock_unlock(&lock);
        return cached_status;
    }
    fs_metadata_invalidate(&metadata_cache, operation, inode);
    if (session == 0 && mounted) {
        /* Mounted and its service not there: the call is frozen rather than
         * failed, and runs again once the service is. */
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    if (serial) {
        /* A serial hold appends nothing, so its limit is not the transcript's
         * and it is not a size at all: what bounds this call is the service
         * answering, and what bounds the load is the memory the bytes are read
         * into. */
        if (name_length != 0)
            memcpy(scratch, name, (size_t)name_length + 1);
        uint64_t cookie = next_cookie++;
        inflight_cookie = cookie;
        ufree(serial_answer.dirents);
        if (directory_batch == &serial_answer)
            directory_batch = NULL;
        serial_answer = (struct fsclient_answer){.operation = operation,
                                                 .status = AETHER_BUSY,
                                                 .inode = inode,
                                                 .offset = offset,
                                                 .length = length,
                                                 .name_length = name_length,
                                                 .destination = destination};
        if (name_length != 0)
            memcpy(serial_answer.name, name, (size_t)name_length + 1);
        serial_ready = false;
        int sent =
            fields == NULL
                ? aether_fs_request(session, operation, inode, offset,
                                    length == 0 ? 0 : memory, length, cookie)
                : aether_fs_identity(
                      session, operation, inode, length == 0 ? 0 : memory,
                      length, fields->mode, fields->uid, fields->gid, cookie);
        if (sent != AETHER_OK) {
            /* Nothing was issued, so there is nothing to wait for: the caller
             * is handed the failure and the session is let go of if that is
             * what the failure says. */
            if (sent == AETHER_CLOSED && state == FSCLIENT_READY)
                (void)drop_session();
            ulock_unlock(&lock);
            return sent;
        }
        inflight = true;
        ulock_unlock(&lock);
        return serial_wait(answer);
    }
    if (transcript_count == FSCLIENT_TRANSCRIPT_LIMIT) {
        ulock_unlock(&lock);
        return AETHER_LIMIT;
    }
    if (name_length != 0)
        memcpy(scratch, name, (size_t)name_length + 1);
    uint64_t cookie = next_cookie++;
    inflight_cookie = cookie;
    int result =
        fields == NULL
            ? aether_fs_request(session, operation, inode, offset,
                                length == 0 ? 0 : memory, length, cookie)
            : aether_fs_identity(session, operation, inode,
                                 length == 0 ? 0 : memory, length, fields->mode,
                                 fields->uid, fields->gid, cookie);
    if (result != AETHER_OK) {
        /* A call that could not be sent at all is a session that is over, and
         * it has to be let go of here for the reason the poll lets go of one: a
         * session kept is every later call refused without ever reaching the
         * service, which is a filesystem gone for the rest of the boot. */
        if (result == AETHER_CLOSED && state == FSCLIENT_READY)
            drop_session();
        /* A service that is not there is not an answer: a call made just as it
         * went away is frozen like any other. */
        if (result == AETHER_CLOSED && mounted)
            result = AETHER_BUSY;
        ulock_unlock(&lock);
        return result;
    }
    struct fsclient_answer *pending = &transcript[transcript_count++];
    *pending = (struct fsclient_answer){.operation = operation,
                                        .status = AETHER_BUSY,
                                        .inode = inode,
                                        .offset = offset,
                                        .length = length,
                                        .name_length = name_length,
                                        .destination = destination};
    if (fields != NULL)
        pending->fields = *fields;
    if (name_length != 0)
        memcpy(pending->name, name, (size_t)name_length + 1);
    inflight = true;
    ulock_unlock(&lock);
    return AETHER_BUSY;
}

/* --------------------------------------------------------------- the paths */

static bool tagged(uint64_t identifier) {
    return (identifier & ~FSCLIENT_INODE_MASK) == FSCLIENT_TAG;
}

static uint64_t inode_of(uint64_t identifier) {
    return identifier & FSCLIENT_INODE_MASK;
}

static uint32_t type_mode(uint16_t type) {
    switch (type) {
    case 1:
        return 0100000U;
    case 2:
        return 0040000U;
    case 3:
        return 0020000U;
    case 4:
        return 0060000U;
    case 5:
        return 0010000U;
    case 6:
        return 0140000U;
    case 7:
        return 0120000U;
    default:
        return 0;
    }
}

/* Remember how a directory was reached, so that it can name itself later. */
static void remember(uint64_t identifier, uint64_t parent, const char *name,
                     size_t length) {
    if (identifier == parent ||
        (name[0] == '.' && (length == 1 || (length == 2 && name[1] == '.'))))
        return;
    size_t slot = FSCLIENT_NAME_LIMIT;
    size_t oldest = 0;
    for (size_t index = 0; index < name_count; ++index) {
        if (names[index].identifier == identifier)
            slot = index;
        else if (names[index].used < names[oldest].used)
            oldest = index;
    }
    if (slot == FSCLIENT_NAME_LIMIT) {
        if (name_count < FSCLIENT_NAME_LIMIT)
            slot = name_count++;
        else
            slot = oldest;
    }
    names[slot] = (struct fsclient_name){
        .identifier = identifier, .parent = parent, .used = ++name_clock};
    memcpy(names[slot].name, name, length);
    names[slot].name[length] = 0;
}

static const struct fsclient_name *named(uint64_t identifier) {
    for (size_t index = 0; index < name_count; ++index)
        if (names[index].identifier == identifier)
            return &names[index];
    return NULL;
}

/* Drop what was remembered about one name in one directory. */
static void forget(uint64_t parent, const char *name) {
    for (size_t index = 0; index < name_count; ++index) {
        if (names[index].parent != (FSCLIENT_TAG | parent) ||
            !same(names[index].name, name))
            continue;
        names[index] = names[--name_count];
        --index;
    }
}

/* Resolve a single component under `inode`. */
static int step(uint64_t inode, const char *component, size_t length,
                uint64_t *found, struct aether_fs_stat *stat) {
    char name[AETHER_POSIX_NAME_MAX];
    if (length == 0 || length >= sizeof(name))
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(name, component, length);
    name[length] = 0;
    const struct fsclient_answer *answer;
    int result =
        submit(AETHER_FS_LOOKUP, inode, 0, name,
               (uint32_t)sizeof(struct aether_fs_stat), NULL, NULL, &answer);
    if (result != AETHER_OK)
        return result;
    *stat = answer->reply.stat;
    *found = stat->inode;
    if (*found == 0)
        return AETHER_NOT_FOUND;
    if ((stat->mode & 0170000U) == 0040000U)
        remember(FSCLIENT_TAG | *found, FSCLIENT_TAG | inode, name, length);
    return AETHER_OK;
}

/* Walk the path between `from` and `end`, which is relative to the mount
 * point, starting at the mount's own root. */
static int walk(const char *path, size_t from, size_t end, uint64_t *inode,
                struct aether_fs_stat *stat) {
    uint64_t current = FSCLIENT_ROOT;
    struct aether_fs_stat current_stat;
    const struct fsclient_answer *answer;
    int result =
        submit(AETHER_FS_STAT, current, 0, NULL,
               (uint32_t)sizeof(struct aether_fs_stat), NULL, NULL, &answer);
    if (result != AETHER_OK)
        return result;
    current_stat = answer->reply.stat;
    size_t index = from;
    while (index < end) {
        while (index < end && path[index] == '/')
            ++index;
        if (index == end)
            break;
        size_t start = index;
        while (index < end && path[index] != '/')
            ++index;
        result =
            step(current, path + start, index - start, &current, &current_stat);
        if (result != AETHER_OK)
            return result;
    }
    *inode = current;
    *stat = current_stat;
    return AETHER_OK;
}

static int describe(const struct aether_fs_stat *stat,
                    struct aether_archive_entry *entry) {
    entry->name = NULL;
    entry->data = NULL;
    entry->size = (size_t)stat->size;
    entry->mode = stat->mode;
    entry->uid = stat->uid;
    entry->gid = stat->gid;
    entry->links = stat->links;
    entry->modified = (uint32_t)stat->mtime;
    entry->identifier = FSCLIENT_TAG | stat->inode;
    entry->device = 0;
    return AETHER_OK;
}

static int fsclient_lookup(void *context, const char *path,
                           struct aether_archive_entry *entry) {
    (void)context;
    const char *relative = posix_vfs_name_relative(&mount_names, path);
    if (relative == NULL)
        return AETHER_NOT_FOUND;
    size_t length = strlen(relative);
    uint64_t inode;
    struct aether_fs_stat stat;
    int result = walk(relative, 0, length, &inode, &stat);
    if (result != AETHER_OK)
        return result;
    result = describe(&stat, entry);
    if (result != AETHER_OK)
        return result;
    if ((stat.mode & 0170000U) != 0120000U)
        return AETHER_OK;
    if (stat.size == 0 || stat.size > FSCLIENT_LINK_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;
    const struct fsclient_answer *answer;
    result = submit(AETHER_FS_READ, inode, 0, NULL, (uint32_t)stat.size, NULL,
                    NULL, &answer);
    if (result != AETHER_OK)
        return result;
    if (answer->received != stat.size)
        return AETHER_INVALID;
    entry->data = answer->reply.link;
    entry->size = (size_t)stat.size;
    return AETHER_OK;
}

static int fsclient_next(void *context, const char *path, uint64_t *position,
                         struct aether_archive_entry *entry,
                         char name[AETHER_POSIX_NAME_MAX]) {
    (void)context;
    const char *relative = posix_vfs_name_relative(&mount_names, path);
    if (relative == NULL)
        return AETHER_NOT_FOUND;
    uint64_t inode = directory_inode;
    int result;
    /* Resolve once per hold; replay starts with an empty path cache. */
    if (inode == 0 || !same(directory_path, relative)) {
        struct aether_fs_stat stat;
        size_t length = strlen(relative);
        if (length >= sizeof(directory_path))
            return AETHER_POSIX_NAME_TOO_LONG;
        result = walk(relative, 0, length, &inode, &stat);
        if (result != AETHER_OK)
            return result;
        if ((stat.mode & 0170000U) != 0040000U)
            return AETHER_POSIX_NOT_DIRECTORY;
        memcpy(directory_path, relative, length + 1);
        directory_inode = inode;
    }
    const struct aether_fs_dirent *dirent = NULL;
    if (directory_batch != NULL && directory_batch->inode == inode) {
        size_t count =
            directory_batch->received / sizeof(struct aether_fs_dirent);
        if (*position < directory_cursor) {
            directory_index = 0;
            directory_cursor = directory_batch->offset;
        }
        while (directory_index < count && directory_cursor < *position)
            directory_cursor = directory_batch->dirents[directory_index++].next;
        if (directory_index < count && directory_cursor == *position)
            dirent = &directory_batch->dirents[directory_index];
    }
    if (dirent == NULL) {
        const struct fsclient_answer *answer;
        result = submit(AETHER_FS_READDIR, inode, *position, NULL,
                        FSCLIENT_DIRECTORY_BATCH *
                            (uint32_t)sizeof(struct aether_fs_dirent),
                        NULL, NULL, &answer);
        if (result != AETHER_OK)
            return result;
        if (answer->received == 0)
            return AETHER_NOT_FOUND;
        directory_batch = answer;
        directory_index = 0;
        directory_cursor = answer->offset;
        dirent = answer->dirents;
    }
    if (dirent->inode == 0 || dirent->name_length == 0 ||
        dirent->name_length > AETHER_FS_NAME_MAX || dirent->next <= *position)
        return AETHER_INVALID;
    if ((size_t)dirent->name_length >= AETHER_POSIX_NAME_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(name, dirent->name, dirent->name_length);
    name[dirent->name_length] = 0;
    *position = dirent->next;
    entry->name = NULL;
    entry->data = NULL;
    entry->size = 0;
    /* A directory entry carries the kind of thing the name is, not the
       permissions it has; reading those is what STAT is for. */
    entry->mode = type_mode(dirent->type);
    entry->uid = 0;
    entry->gid = 0;
    entry->links = 1;
    entry->modified = 0;
    entry->identifier = FSCLIENT_TAG | dirent->inode;
    entry->device = 0;
    if ((entry->mode & 0170000U) == 0040000U)
        remember(entry->identifier, FSCLIENT_TAG | inode, name,
                 dirent->name_length);
    return AETHER_OK;
}

/* The inode the parent directory of `path` has, and the last component of the
 * path, which is what the mutating calls take. */
static int split(const char *path, uint64_t *parent, char *name,
                 size_t capacity) {
    const char *relative = posix_vfs_name_relative(&mount_names, path);
    if (relative == NULL || relative[0] == 0)
        return AETHER_POSIX_READ_ONLY;
    size_t length = strlen(relative);
    while (length > 0 && relative[length - 1] == '/')
        --length;
    size_t start = length;
    while (start > 0 && relative[start - 1] != '/')
        --start;
    size_t counted = length - start;
    if (counted == 0 || counted > AETHER_FS_NAME_MAX || counted >= capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(name, relative + start, counted);
    name[counted] = 0;
    size_t prefix = start > 0 ? start - 1 : 0;
    while (prefix > 0 && relative[prefix - 1] == '/')
        --prefix;
    uint64_t inode;
    struct aether_fs_stat stat;
    int result = walk(relative, 0, prefix, &inode, &stat);
    if (result != AETHER_OK)
        return result;
    *parent = inode;
    return AETHER_OK;
}

static int fsclient_create(void *context, const char *path, uint32_t mode,
                           struct posix_owner owner,
                           struct aether_archive_entry *entry) {
    (void)context;
    char name[AETHER_POSIX_NAME_MAX];
    uint64_t parent;
    int result = split(path, &parent, name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    /* Which of the two calls this is comes from the mode, because the mode is
     * what the caller had: a program that opens a name with a mode says whether
     * it meant a file or a directory with the type bits, and those bits are
     * dropped here rather than travelling. */
    uint32_t operation =
        (mode & 0170000U) == 0040000U ? AETHER_FS_MKDIR : AETHER_FS_CREATE;
    const struct fsclient_fields fields = {
        .mode = mode & 07777U, .uid = owner.uid, .gid = owner.gid};
    const struct fsclient_answer *answer;
    result =
        submit(operation, parent, 0, name,
               (uint32_t)sizeof(struct aether_fs_stat), &fields, NULL, &answer);
    if (result != AETHER_OK)
        return result;
    return describe(&answer->reply.stat, entry);
}

static int fsclient_unlink(void *context, const char *path, bool directory) {
    (void)context;
    (void)directory;
    char name[AETHER_POSIX_NAME_MAX];
    uint64_t parent;
    int result = split(path, &parent, name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    const struct fsclient_answer *answer;
    return submit(AETHER_FS_UNLINK, parent, 0, name,
                  (uint32_t)sizeof(struct aether_fs_stat), NULL, NULL, &answer);
}

static bool fsclient_owns(void *context, uint64_t identifier) {
    (void)context;
    return tagged(identifier) && inode_of(identifier) >= FSCLIENT_ROOT;
}

/* Who a file belongs to. */
static int fsclient_chown(void *context, uint64_t identifier, uint32_t uid,
                          uint32_t gid) {
    (void)context;
    if (!fsclient_owns(NULL, identifier))
        return AETHER_NOT_FOUND;
    const struct fsclient_fields fields = {.uid = uid, .gid = gid};
    const struct fsclient_answer *answer;
    return submit(AETHER_FS_CHOWN, inode_of(identifier), 0, NULL, 0, &fields,
                  NULL, &answer);
}

static int fsclient_stat(void *context, uint64_t identifier,
                         struct aether_archive_entry *entry) {
    (void)context;
    if (!fsclient_owns(NULL, identifier))
        return AETHER_NOT_FOUND;
    const struct fsclient_answer *answer;
    int result =
        submit(AETHER_FS_STAT, inode_of(identifier), 0, NULL,
               (uint32_t)sizeof(struct aether_fs_stat), NULL, NULL, &answer);
    if (result != AETHER_OK)
        return result;
    return describe(&answer->reply.stat, entry);
}

/* How much room the filesystem has, as its driver counts it. */
static int fsclient_stats(void *context, struct posix_filesystem_space *space) {
    (void)context;
    const struct fsclient_answer *answer;
    int result =
        submit(AETHER_FS_STATS, 0, 0, NULL,
               (uint32_t)sizeof(struct aether_fs_space), NULL, NULL, &answer);
    if (result != AETHER_OK)
        return result;
    const struct aether_fs_space *found = &answer->reply.space;
    /* Every count is a 64 bit field on both sides, so nothing here is a
     * decision about range: the driver's answer is what the filesystem said
     * about itself, moved across field for field. */
    *space = (struct posix_filesystem_space){.block_size = found->block_size,
                                             .blocks = found->blocks,
                                             .free_blocks = found->free_blocks,
                                             .reserved_blocks =
                                                 found->reserved_blocks,
                                             .inodes = found->inodes,
                                             .free_inodes = found->free_inodes};
    return AETHER_OK;
}

/* --------------------------------------------------------------- the bytes */

static int fsclient_read(void *context, uint64_t identifier, uint64_t offset,
                         uint8_t *bytes, size_t length, size_t *actual) {
    (void)context;
    if (length == 0)
        return AETHER_INVALID;
    if (length > scratch_size)
        length = scratch_size;
    const struct fsclient_answer *answer;
    int result = submit(AETHER_FS_READ, inode_of(identifier), offset, NULL,
                        (uint32_t)length, NULL, bytes, &answer);
    if (result != AETHER_OK)
        return result;
    if (answer->received > length)
        return AETHER_INVALID;
    /* Nothing is copied here: the bytes went into `bytes` as they arrived,
     * because that is where this call asked for them to be put. */
    *actual = answer->received;
    return AETHER_OK;
}

static int fsclient_write(void *context, uint64_t identifier, uint64_t offset,
                          const uint8_t *bytes, size_t length, size_t *actual) {
    (void)context;
    if (length == 0)
        return AETHER_INVALID;
    if (length > scratch_size)
        length = scratch_size;
    memcpy(scratch, bytes, length);
    const struct fsclient_answer *answer;
    int result = submit(AETHER_FS_WRITE, inode_of(identifier), offset, NULL,
                        (uint32_t)length, NULL, NULL, &answer);
    if (result != AETHER_OK)
        return result;
    if (answer->received > length)
        return AETHER_INVALID;
    *actual = answer->received;
    return AETHER_OK;
}

static int fsclient_truncate(void *context, uint64_t identifier,
                             uint64_t length) {
    (void)context;
    const struct fsclient_answer *answer;
    return submit(AETHER_FS_TRUNCATE, inode_of(identifier), length, NULL, 0,
                  NULL, NULL, &answer);
}

/* The mode travels where a truncate's length travels -- in the call's offset --
 * because it is the same kind of argument: a number the driver writes into the
 * inode rather than bytes it moves. */
static int fsclient_chmod(void *context, uint64_t identifier, uint32_t mode) {
    (void)context;
    const struct fsclient_answer *answer;
    return submit(AETHER_FS_CHMOD, inode_of(identifier), mode, NULL, 0, NULL,
                  NULL, &answer);
}

/* The two times, which do not fit in a number and so travel the way bytes do:
 * through the region. */
static int fsclient_utimens(void *context, uint64_t identifier,
                            const int64_t times[4]) {
    (void)context;
    struct aether_fs_times asked = {.atime_seconds = times[0],
                                    .atime_nanoseconds = times[1],
                                    .mtime_seconds = times[2],
                                    .mtime_nanoseconds = times[3]};
    memcpy(scratch, &asked, sizeof(asked));
    const struct fsclient_answer *answer;
    return submit(AETHER_FS_UTIMENS, inode_of(identifier), 0, NULL,
                  (uint32_t)sizeof(asked), NULL, NULL, &answer);
}

/* A rename is the one call whose refusals are about a pair of entries, and the
 * driver answers those with the three names it has for them. */
static int rename_answer(int result) {
    switch (result) {
    case AETHER_FS_NOT_DIRECTORY:
        return AETHER_POSIX_NOT_DIRECTORY;
    case AETHER_FS_IS_DIRECTORY:
        return AETHER_POSIX_IS_DIRECTORY;
    case AETHER_FS_NOT_EMPTY:
        return AETHER_POSIX_NOT_EMPTY;
    default:
        return result;
    }
}

/* Giving a path a different one. */
static int fsclient_rename(void *context, const char *from, const char *to) {
    (void)context;
    char from_name[AETHER_POSIX_NAME_MAX];
    char to_name[AETHER_POSIX_NAME_MAX];
    uint64_t from_parent;
    uint64_t to_parent;
    int result = split(from, &from_parent, from_name, sizeof(from_name));
    if (result != AETHER_OK)
        return result;
    result = split(to, &to_parent, to_name, sizeof(to_name));
    if (result != AETHER_OK)
        return result;
    /* Both names travel in the region, one after the other, each with its
     * terminator -- a rename is the one call that has two of everything, and
     * the second is not an argument beside the first but a peer of it. */
    size_t from_length = strlen(from_name);
    size_t to_length = strlen(to_name);
    size_t total = from_length + 1 + to_length + 1;
    if (total > scratch_size)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(scratch, from_name, from_length + 1);
    memcpy(scratch + from_length + 1, to_name, to_length + 1);
    const struct fsclient_answer *answer;
    result = submit(AETHER_FS_RENAME, to_parent, from_parent, NULL,
                    (uint32_t)total, NULL, NULL, &answer);
    if (result != AETHER_OK)
        return rename_answer(result);
    /* What was remembered about the two names is no longer true: one of them no
     * longer names anything, and the other may now name something else. */
    forget((uint32_t)from_parent, from_name);
    forget((uint32_t)to_parent, to_name);
    return AETHER_OK;
}

/* Write back what the device is still holding. */
static int fsclient_flush(void *context, uint64_t identifier) {
    (void)context;
    (void)identifier;
    const struct fsclient_answer *answer;
    return submit(AETHER_FS_FLUSH, 0, 0, NULL, 0, NULL, NULL, &answer);
}

static int fsclient_path(void *context, uint64_t identifier, char *path,
                         size_t capacity) {
    (void)context;
    if (!fsclient_owns(NULL, identifier))
        return AETHER_NOT_FOUND;
    const struct fsclient_name *chain[FSCLIENT_NAME_LIMIT];
    size_t depth = 0;
    uint64_t current = identifier;
    while (current != (FSCLIENT_TAG | FSCLIENT_ROOT)) {
        const struct fsclient_name *record = named(current);
        if (record == NULL || depth == FSCLIENT_NAME_LIMIT)
            return AETHER_NOT_FOUND;
        chain[depth++] = record;
        current = record->parent;
    }
    size_t length = mount_names.lengths[0];
    if (length + 1 > capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(path, mount_names.paths[0], length);
    size_t used = length;
    for (size_t index = depth; index > 0; --index) {
        size_t counted = strlen(chain[index - 1]->name);
        if (used + counted + 2 > capacity)
            return AETHER_POSIX_NAME_TOO_LONG;
        if (path[used - 1] != '/')
            path[used++] = '/';
        memcpy(path + used, chain[index - 1]->name, counted);
        used += counted;
    }
    path[used] = 0;
    return AETHER_OK;
}

/* Being told where this filesystem answers is being told how to read the paths
 * it will be given: the same bytes are under a second name, and the name it
 * started from stays until it is taken away again. */
static int fsclient_attach(void *context, const char *path) {
    (void)context;
    return posix_vfs_name_add(&mount_names, path);
}

static int fsclient_detach(void *context, const char *path) {
    (void)context;
    return posix_vfs_name_remove(&mount_names, path);
}

const struct posix_filesystem posix_fsclient_filesystem = {
    .name = "ext2",
    .read_only = false,
    .lookup = fsclient_lookup,
    .next = fsclient_next,
    .create = fsclient_create,
    .chown = fsclient_chown,
    .unlink = fsclient_unlink,
    .owns = fsclient_owns,
    .stat = fsclient_stat,
    .read = fsclient_read,
    .write = fsclient_write,
    .truncate = fsclient_truncate,
    .chmod = fsclient_chmod,
    .rename = fsclient_rename,
    .utimens = fsclient_utimens,
    .flush = fsclient_flush,
    .stats = fsclient_stats,
    .path = fsclient_path,
    .attach = fsclient_attach,
    .detach = fsclient_detach,
};
