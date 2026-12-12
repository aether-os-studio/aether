#include "fsclient.h"
#include "fscache.h"
#include "work.h"
#include "state.h"

#include <aether/ambus.h>
#include <aether/fs.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

/* Each session preserves its request sequence while other sessions progress. */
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

/* How long a mount waits for its filesystem; a device without one never has
 * it, and holding the one mount slot would block every other device. */
#define FSCLIENT_MOUNT_TIMEOUT UINT64_C(5000000000)

/* Each lookup and its subsequent connect use one cookie below the range
 * for filesystem calls. Cookie zero is reserved for bus notices. */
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
    void *data;
    aether_handle_t destination;
    struct fsclient_fields fields;
    char name[AETHER_FS_NAME_MAX + 1];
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

/* Where this filesystem answers for. */
static struct posix_mount_names mount_names;
static _Atomic bool mounted;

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
static _Atomic bool wanted;
static uint64_t wanted_deadline;
/* A mount given up on, answered NOT_FOUND once when its request comes back. */
static _Atomic bool abandoned;
static char abandoned_service[POSIX_FSCLIENT_SERVICE_MAX];

/* The byte functions this build of the C library carries, and nothing else: two
 * strings are the same when they are as long as each other and the bytes agree.
 */
static bool same(const char *text, const char *other) {
    size_t length = strlen(other);
    return strlen(text) == length && memcmp(text, other, length) == 0;
}

struct fsclient {
    int state;
    aether_handle_t service, session, queue, reply, memory;
    /* File data can be sent directly to the VFS memory handle while a request
     * is in flight. */
    aether_handle_t transfer_memory;
    uint64_t transfer_offset;
    aether_handle_t read_destination;
    uintptr_t queue_mapping;
    uint8_t *scratch;
    size_t scratch_size;
    uint64_t lookup_cookie, retry_at;
    bool watching;
    struct fsclient_answer *transcript;
    _Atomic size_t transcript_count;
    size_t transcript_capacity;
    size_t replay;
    const struct fsclient_answer *directory_batch;
    size_t directory_index;
    uint64_t directory_cursor, directory_inode;
    char directory_path[AETHER_POSIX_PATH_MAX];
    _Atomic bool inflight;
    uint64_t inflight_cookie, next_cookie;
    _Atomic uint64_t active_cookie;
    _Atomic bool holding;
    uint64_t order;
    bool serial;
    struct fsclient_answer serial_answer;
    bool serial_ready;
    _Atomic uint32_t serial_word;
    uint32_t serial_generation;
    uint64_t cache_generation;
};

static struct fsclient clients[POSIX_FSCLIENT_SESSIONS];
/* A worker keeps its binding across a replay. The last slot is the dispatcher.
 */
static struct fsclient *bindings[POSIX_WORK_DISPATCHER_SLOT + 1];
static struct fs_metadata_cache metadata_cache;
static struct fs_data_cache data_cache;
static uint64_t cache_generation;
static size_t mutations;

static struct fsclient *current_client(void) {
    return bindings[posix_work_current_slot()];
}

static struct fsclient_name names[FSCLIENT_NAME_LIMIT];
static size_t name_count;
static uint64_t name_clock;

/* Protect session transitions and the shared metadata cache, never an I/O wait.
 */
static struct ulock lock;
static struct ulock mount_lock;

static int start_mount(aether_handle_t bus);

/* ------------------------------------------------------------ the session */

static void release(struct fsclient *client) {
    if (client->scratch != NULL)
        (void)aether_unmap(0, (uintptr_t)client->scratch, client->scratch_size);
    if (client->memory != 0)
        (void)aether_destroy_handle(client->memory);
    if (client->queue_mapping != 0) {
        const struct aether_queue_header *header =
            (const struct aether_queue_header *)client->queue_mapping;
        (void)aether_unmap(0, client->queue_mapping, header->mapping_size);
    }
    if (client->reply != 0)
        (void)aether_destroy_handle(client->reply);
    if (client->queue != 0)
        (void)aether_destroy_handle(client->queue);
    if (client->session != 0)
        (void)aether_destroy_handle(client->session);
    if (client->service != 0)
        (void)aether_destroy_handle(client->service);
    client->service = 0;
    client->session = 0;
    client->queue = 0;
    client->reply = 0;
    client->queue_mapping = 0;
    client->memory = 0;
    client->transfer_memory = 0;
    client->transfer_offset = 0;
    client->scratch = NULL;
    client->scratch_size = 0;
    client->watching = false;
}

/* The queue, the scratch memory and the channel the service answers on. */
static bool open_ends(struct fsclient *client) {
    int64_t handle = aether_queue_create(16);
    if (handle < 0)
        return false;
    client->queue = (aether_handle_t)handle;
    handle = aether_queue_map(client->queue, 0, 0);
    if (handle < 0) {
        release(client);
        return false;
    }
    client->queue_mapping = (uintptr_t)handle;
    /* Everything the bus and the service say comes back here: the request for
     * the service goes out with this as its reply, and the session it names
     * carries on the same queue. */
    handle = aether_channel_create(client->queue);
    if (handle < 0) {
        release(client);
        return false;
    }
    client->reply = (aether_handle_t)handle;
    return true;
}

static bool open_buffer(struct fsclient *client) {
    int64_t handle = aether_memory_create(AETHER_FS_MAX_TRANSFER,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0) {
        release(client);
        return false;
    }
    client->memory = (aether_handle_t)handle;
    handle = aether_map_any(0, client->memory, 0, AETHER_FS_MAX_TRANSFER,
                            AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0) {
        release(client);
        return false;
    }
    client->scratch = (uint8_t *)handle;
    client->scratch_size = AETHER_FS_MAX_TRANSFER;
    return true;
}

static int request_mount(aether_handle_t bus, const char *bus_name,
                         const char *path, const char *source, uint32_t device,
                         uint32_t flags) {
    if (wanted) {
        if (same(wanted_path, path))
            return start_mount(bus);
        /* One disk filesystem is reached at a time. */
        if (!mounted)
            return AETHER_BUSY;
        return posix_vfs_bind_mount(wanted_path, path);
    }
    if (abandoned) {
        abandoned = false;
        if (same(abandoned_service, bus_name))
            return AETHER_NOT_FOUND;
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
    wanted_deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + FSCLIENT_MOUNT_TIMEOUT;
    wanted = true;
    return start_mount(bus);
}

static int start_client(struct fsclient *client, aether_handle_t bus) {
    if (!wanted)
        return AETHER_BUSY;
    /* Asking is decided under the lock and the state the asking leaves behind
     * is written before the question goes out. */
    ulock_lock(&lock);
    if (client->state == FSCLIENT_READY) {
        ulock_unlock(&lock);
        return AETHER_OK;
    }
    if (client->state != FSCLIENT_IDLE) {
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    if ((client->queue_mapping == 0 && !open_ends(client)) ||
        (client->scratch == NULL && !open_buffer(client))) {
        ulock_unlock(&lock);
        return AETHER_LIMIT;
    }
    /* Left with the bus so that the service registering later wakes this wait
     * rather than being asked about on a timer. */
    if (!client->watching && wanted_service[0] != 0 &&
        ambus_watch(bus, client->reply, wanted_service, 0) == AETHER_OK)
        client->watching = true;
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < client->retry_at) {
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    client->retry_at = now + FSCLIENT_RETRY_INTERVAL;
    ++client->lookup_cookie;
    if (client->lookup_cookie >= FSCLIENT_COOKIE_BASE)
        client->lookup_cookie = 1;
    uint64_t cookie = client->lookup_cookie;
    client->state = FSCLIENT_RESOLVING;
    ulock_unlock(&lock);
    int result = ambus_lookup(bus, client->reply, wanted_service, cookie);
    if (result != AETHER_OK) {
        /* Nothing was asked, so the state that said it had been is taken
         * back and the next turn asks again. */
        ulock_lock(&lock);
        if (client->state == FSCLIENT_RESOLVING &&
            client->lookup_cookie == cookie)
            client->state = FSCLIENT_IDLE;
        ulock_unlock(&lock);
        return result;
    }
    return AETHER_BUSY;
}

/* Give up a mount whose filesystem never answered, so another can be asked. */
static void abandon(void) {
    ulock_lock(&lock);
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
        if (clients[index].state != FSCLIENT_READY) {
            release(&clients[index]);
            clients[index].state = FSCLIENT_IDLE;
            clients[index].retry_at = 0;
        }
    ulock_unlock(&lock);
    (void)posix_vfs_name_remove(&mount_names, wanted_path);
    memcpy(abandoned_service, wanted_service, sizeof(abandoned_service));
    wanted_service[0] = 0;
    abandoned = true;
    wanted = false;
}

static int start_mount(aether_handle_t bus) {
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
        (void)start_client(&clients[index], bus);
    if (!wanted || mounted)
        return mounted ? AETHER_EXISTS : AETHER_BUSY;
    bool ready = false;
    ulock_lock(&lock);
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
        ready |= clients[index].state == FSCLIENT_READY;
    ulock_unlock(&lock);
    if (!ready) {
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < wanted_deadline)
            return AETHER_BUSY;
        abandon();
        return AETHER_NOT_FOUND;
    }
    int result =
        posix_vfs_mount(wanted_path, &posix_fsclient_filesystem, NULL,
                        &(struct posix_mount_origin){.source = wanted_source,
                                                     .device = wanted_device,
                                                     .flags = wanted_flags});
    if (result == AETHER_OK || result == AETHER_EXISTS)
        mounted = true;
    return result;
}

int posix_fsclient_start(aether_handle_t bus) {
    ulock_lock(&mount_lock);
    int result = start_mount(bus);
    ulock_unlock(&mount_lock);
    return result;
}

int posix_fsclient_request(aether_handle_t bus, const char *bus_name,
                           const char *path, const char *source,
                           uint32_t device, uint32_t flags) {
    ulock_lock(&mount_lock);
    int result = request_mount(bus, bus_name, path, source, device, flags);
    ulock_unlock(&mount_lock);
    return result;
}

/* Mounted, or given up on: either way a parked mount has its answer. */
bool posix_fsclient_ready(void) { return mounted || abandoned; }

bool posix_fsclient_frozen(void) {
    ulock_lock(&lock);
    bool frozen = mounted;
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
        if (clients[index].state == FSCLIENT_READY)
            frozen = false;
    ulock_unlock(&lock);
    return frozen;
}

size_t posix_fsclient_observe(struct aether_queue_wait *wait) {
    size_t count = 0;
    ulock_lock(&lock);
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index) {
        struct fsclient *client = &clients[index];
        if (client->queue_mapping == 0)
            continue;
        const struct aether_queue_header *header =
            (void *)client->queue_mapping;
        wait[count++] = (struct aether_queue_wait){
            client->queue, aether_queue_sequence(header)};
    }
    ulock_unlock(&lock);
    return count;
}

/* ----------------------------------------------------------- the answers */

/* The bus has answered with a channel to the service. Ask it for a session on
 * the same queue, which is what everything afterwards goes through. */
static void resolved(struct fsclient *client, aether_handle_t capability) {
    client->service = capability;
    int result = aether_fs_connect(client->service, client->reply,
                                   client->lookup_cookie);
    if (result != AETHER_OK) {
        (void)aether_destroy_handle(client->service);
        client->service = 0;
        client->state = FSCLIENT_IDLE;
        return;
    }
    client->state = FSCLIENT_CONNECTING;
}

static bool connects(const struct aether_completion *completion,
                     aether_handle_t capability) {
    if (capability == 0)
        return false;
    struct aether_fs_control control;
    if (aether_fs_decode(completion, &control) != AETHER_OK)
        return false;
    return control.operation == AETHER_FS_CONNECT && control.status == 0;
}

/* Answer a serial caller that is asleep on a call which will never be answered
 * after all. */
static bool fail_waiting(struct fsclient *client, int32_t status) {
    if (!client->serial || client->serial_ready)
        return false;
    client->serial_answer.status = status;
    client->serial_answer.received = 0;
    client->serial_ready = true;
    client->inflight = false;
    atomic_store_explicit(&client->serial_word, ++client->serial_generation,
                          memory_order_release);
    return true;
}

static bool mutating(uint32_t operation) {
    return operation >= AETHER_FS_CREATE && operation <= AETHER_FS_FLUSH;
}

/* What a change does to the bytes that are kept: a write or a truncation is a
 * change to one file, and anything else -- a removal, which frees the inode for
 * reuse, among them -- is let go of wholesale rather than reasoned about. */
static void data_changed(uint32_t operation, uint64_t inode) {
    if (!mutating(operation))
        return;
    if (operation == AETHER_FS_WRITE || operation == AETHER_FS_TRUNCATE)
        fs_data_forget(&data_cache, inode);
    else
        fs_data_clear(&data_cache);
}

static void sent_call(struct fsclient *client, uint32_t operation) {
    client->cache_generation = cache_generation;
    client->inflight = true;
    if (mutating(operation)) {
        ++mutations;
        ++cache_generation;
    }
}

static void completed_call(struct fsclient *client) {
    if (!client->inflight)
        return;
    const struct fsclient_answer *answer =
        client->serial ? &client->serial_answer
                       : &client->transcript[client->transcript_count - 1];
    if (mutating(answer->operation)) {
        --mutations;
        ++cache_generation;
        fs_metadata_invalidate(&metadata_cache, answer->operation,
                               answer->inode);
        data_changed(answer->operation, answer->inode);
    }
    client->inflight = false;
}

static bool drop_session(struct fsclient *client) {
    fs_metadata_clear(&metadata_cache);
    fs_data_clear(&data_cache);
    bool pending = client->inflight;
    completed_call(client);
    if (pending && !client->serial && client->transcript_count != 0) {
        struct fsclient_answer *last =
            &client->transcript[client->transcript_count - 1];
        /* An unacknowledged rename or unlink may already have changed the
         * directory. Reads, fixed-offset writes and flushes can be reissued. */
        if (mutating(last->operation) && last->operation != AETHER_FS_WRITE &&
            last->operation != AETHER_FS_FLUSH)
            last->status = AETHER_CLOSED;
        else
            --client->transcript_count;
    }
    bool waking =
        pending && fail_waiting(client, mounted ? AETHER_BUSY : AETHER_CLOSED);
    if (client->session != 0)
        (void)aether_destroy_handle(client->session);
    client->session = 0;
    if (client->service != 0)
        (void)aether_destroy_handle(client->service);
    client->service = 0;
    /* A disconnected provider may still own the old transfer memory. */
    if (client->scratch != NULL)
        (void)aether_unmap(0, (uintptr_t)client->scratch, client->scratch_size);
    if (client->memory != 0)
        (void)aether_destroy_handle(client->memory);
    client->scratch = NULL;
    client->scratch_size = 0;
    client->memory = 0;
    client->transfer_memory = 0;
    client->transfer_offset = 0;
    ++cache_generation;
    client->state = FSCLIENT_IDLE;
    return waking;
}

static bool poll_client(struct fsclient *client, bool probe_peer) {
    /* The answers collected here are appended to the transcript a turn is
     * replaying, so this is the same state `submit` writes and takes the same
     * lock. */
    ulock_lock(&lock);
    if (client->queue_mapping == 0) {
        ulock_unlock(&lock);
        return false;
    }
    bool work = false;
    bool waking = false;
    for (size_t count = 0; count < 8; ++count) {
        struct aether_completion completion;
        aether_handle_t capability;
        int result = aether_queue_receive(
            client->queue,
            (const struct aether_queue_header *)client->queue_mapping,
            &completion, &capability);
        if (result != AETHER_OK) {
            /* The provider owns the request channel. Its disappearance
             * leaves our own reply queue open and empty. Drain replies
             * before checking it so an already completed call is kept. */
            aether_handle_t peer = 0;
            if (client->state == FSCLIENT_CONNECTING)
                peer = client->service;
            else if (!client->holding || client->inflight)
                peer = client->session;
            if ((result == AETHER_CLOSED && client->state == FSCLIENT_READY) ||
                (result == AETHER_BUSY && probe_peer && peer != 0 &&
                 aether_channel_status(peer) == AETHER_CLOSED)) {
                waking |= drop_session(client);
                work = true;
            }
            break;
        }
        work = true;
        /* Nothing this client asks for carries cookie zero: that is the
         * subscription's reply and the notices the name makes. */
        if (completion.cookie == 0) {
            struct ambus_control notice;
            if (ambus_decode(&completion, &notice) == AETHER_OK &&
                notice.operation == AMBUS_NOTICE)
                client->retry_at = 0;
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        if ((client->state == FSCLIENT_RESOLVING ||
             client->state == FSCLIENT_CONNECTING) &&
            completion.cookie != client->lookup_cookie) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        if (client->state == FSCLIENT_RESOLVING) {
            struct ambus_control control = {0};
            if (capability != 0 &&
                completion.flags == AETHER_COMPLETION_CHANNEL &&
                ambus_decode(&completion, &control) == AETHER_OK &&
                control.operation == AMBUS_LOOKUP &&
                control.status == AETHER_OK) {
                resolved(client, capability);
            } else {
                /* No such service yet, or no answer worth having; the next
                   attempt asks again. */
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                client->state = FSCLIENT_IDLE;
            }
            continue;
        }
        if (client->state == FSCLIENT_CONNECTING) {
            if (connects(&completion, capability)) {
                client->session = capability;
                client->state = FSCLIENT_READY;
            } else {
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                if (client->service != 0)
                    (void)aether_destroy_handle(client->service);
                client->service = 0;
                client->state = FSCLIENT_IDLE;
            }
            continue;
        }
        if (!client->inflight || completion.cookie != client->inflight_cookie ||
            completion.offset != 0) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        struct aether_fs_control control;
        if (aether_fs_decode(&completion, &control) != AETHER_OK) {
            control = (struct aether_fs_control){.status = AETHER_INVALID};
        }
        if (control.status == AETHER_CLOSED) {
            waking |= drop_session(client);
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        /* File data may have been written directly into the VFS handle rather
         * than the session scratch handle. */
        aether_handle_t response_memory = client->transfer_memory != 0
                                              ? client->transfer_memory
                                              : client->memory;
        /* Where the answer goes depends on who asked for it. */
        struct fsclient_answer *answer =
            client->serial ? &client->serial_answer
                           : &client->transcript[client->transcript_count - 1];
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
                    memcpy(&answer->reply.stat, client->scratch,
                           sizeof(struct aether_fs_stat));
                break;
            case AETHER_FS_STATS:
                if (control.length >= sizeof(struct aether_fs_space))
                    memcpy(&answer->reply.space, client->scratch,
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
                        memcpy(answer->dirents, client->scratch,
                               (size_t)control.length);
                }
                break;
            case AETHER_FS_READ:
                if (control.length > answer->length ||
                    control.length > client->scratch_size) {
                    answer->status = AETHER_INVALID;
                    break;
                }
                if (!client->serial && control.length != 0 &&
                    answer->destination == 0) {
                    answer->data = umalloc((size_t)control.length);
                    if (answer->data == NULL) {
                        answer->status = AETHER_NO_MEMORY;
                        break;
                    }
                    answer->status = aether_memory_read(
                        response_memory,
                        client->transfer_memory != 0 ? client->transfer_offset
                                                     : 0,
                        answer->data, (size_t)control.length);
                }
                break;
            default:
                break;
            }
        }
        completed_call(client);
        if (mutations == 0 && client->cache_generation == cache_generation &&
            (answer->operation == AETHER_FS_STAT ||
             answer->operation == AETHER_FS_LOOKUP) &&
            (answer->status != AETHER_OK ||
             answer->received == sizeof(struct aether_fs_stat)))
            fs_metadata_put(&metadata_cache, answer->operation, answer->inode,
                            answer->name_length != 0 ? answer->name : NULL,
                            answer->status, &answer->reply.stat);
        /* The bytes are kept under the rule the records are: only when nothing
         * changed while the read was on the wire. */
        if (answer->operation == AETHER_FS_READ &&
            answer->status == AETHER_OK && mutations == 0 &&
            client->cache_generation == cache_generation)
            fs_data_fill(&data_cache, answer->inode, answer->offset,
                         answer->length, answer->received, response_memory,
                         client->transfer_memory != 0 ? client->transfer_offset
                                                      : 0);
        if (client->serial) {
            /* The answer is on the slot and the caller is asleep on the word;
             * the bump is inside the same critical section as the answer, so a
             * waiter that read the word cannot have missed what it is for. */
            client->serial_ready = true;
            atomic_store_explicit(&client->serial_word,
                                  ++client->serial_generation,
                                  memory_order_release);
            waking = true;
        }
    }
    ulock_unlock(&lock);
    /* Woken after the lock is given up, so that the caller whose answer this
     * is does not wake into a lock the loop is still holding. */
    if (waking)
        (void)aether_futex_wake((const uint32_t *)&client->serial_word, 1);
    return work;
}

bool posix_fsclient_poll(void) {
    static uint64_t probe_at;
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    bool probe_peer = now >= probe_at;
    if (probe_peer)
        probe_at = now + FSCLIENT_RETRY_INTERVAL;
    bool work = false;
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
        work = poll_client(&clients[index], probe_peer) || work;
    return work;
}

bool posix_fsclient_data_generation(uint64_t *generation) {
    ulock_lock(&lock);
    bool stable = mounted && mutations == 0;
    *generation = cache_generation;
    ulock_unlock(&lock);
    return stable;
}

static struct fsclient *find_client(uint64_t cookie) {
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
        if (clients[index].holding && clients[index].active_cookie == cookie)
            return &clients[index];
    return NULL;
}

static bool conflicts(const struct fsclient *client, uint64_t order) {
    return client->holding && order != 0 && client->order == order;
}

int posix_fsclient_begin_file(uint64_t cookie, uint64_t order, bool serial) {
    ulock_lock(&lock);
    struct fsclient *client = find_client(cookie);
    if (client != NULL && mounted && client->state != FSCLIENT_READY) {
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    if (client == NULL) {
        for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
            if (conflicts(&clients[index], order)) {
                ulock_unlock(&lock);
                return AETHER_BUSY;
            }
        for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
            if (!clients[index].holding &&
                (clients[index].state == FSCLIENT_READY || !mounted)) {
                client = &clients[index];
                break;
            }
        if (client == NULL) {
            ulock_unlock(&lock);
            return AETHER_BUSY;
        }
        client->active_cookie = cookie;
        client->order = order;
        client->holding = true;
        client->transcript_count = 0;
        client->transcript = &client->serial_answer;
        client->transcript_capacity = 1;
        client->inflight = false;
        client->serial = serial;
        client->serial_ready = false;
    }
    bindings[posix_work_current_slot()] = client;
    client->replay = 0;
    client->read_destination = 0;
    client->directory_batch = NULL;
    client->directory_inode = 0;
    ulock_unlock(&lock);
    return AETHER_OK;
}

int posix_fsclient_begin(uint64_t cookie) {
    return posix_fsclient_begin_file(cookie, 0, false);
}
int posix_fsclient_begin_serial(uint64_t cookie) {
    return posix_fsclient_begin_file(cookie, 0, true);
}

static bool finish_locked(struct fsclient *client) {
    /* A hold given back while its caller is asleep on a call is a caller that
     * would sleep for ever: nothing is left that could answer it. */
    bool waking = client->inflight ? drop_session(client) : false;
    for (size_t index = 0; index < client->transcript_count; ++index) {
        struct fsclient_answer *entry = &client->transcript[index];
        if (entry->dirents != NULL)
            ufree(entry->dirents);
        if (entry->data != NULL)
            ufree(entry->data);
    }
    if (client->serial)
        ufree(client->serial_answer.dirents);
    if (client->transcript != &client->serial_answer)
        ufree(client->transcript);
    client->transcript = NULL;
    client->serial_answer.dirents = NULL;
    client->serial_answer.data = NULL;
    client->directory_batch = NULL;
    client->directory_inode = 0;
    client->holding = false;
    client->active_cookie = 0;
    client->transcript_count = 0;
    client->inflight = false;
    client->transfer_memory = 0;
    client->transfer_offset = 0;
    client->serial = false;
    client->serial_ready = false;
    return waking;
}

void posix_fsclient_release(uint64_t cookie) {
    ulock_lock(&lock);
    struct fsclient *client = find_client(cookie);
    bool waking = client != NULL && finish_locked(client);
    ulock_unlock(&lock);
    if (waking)
        (void)aether_futex_wake((const uint32_t *)&client->serial_word, 1);
}

void posix_fsclient_finish(void) {
    struct fsclient *client = current_client();
    if (client != NULL)
        posix_fsclient_release(client->active_cookie);
}

bool posix_fsclient_owned_by(uint64_t cookie, uint64_t order) {
    ulock_lock(&lock);
    if (find_client(cookie) != NULL) {
        ulock_unlock(&lock);
        return false;
    }
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
        if (conflicts(&clients[index], order)) {
            ulock_unlock(&lock);
            return true;
        }
    bool unavailable = true;
    if (unavailable)
        for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
            if (!clients[index].holding &&
                (clients[index].state == FSCLIENT_READY || !mounted)) {
                unavailable = false;
                break;
            }
    ulock_unlock(&lock);
    return unavailable;
}

bool posix_fsclient_pending(uint64_t cookie) {
    ulock_lock(&lock);
    struct fsclient *client = find_client(cookie);
    bool pending =
        client != NULL &&
        (client->inflight || (mounted && client->state != FSCLIENT_READY));
    ulock_unlock(&lock);
    return pending;
}

bool posix_fsclient_idle(uint64_t cookie) {
    ulock_lock(&lock);
    struct fsclient *client = find_client(cookie);
    bool idle =
        client == NULL || (!client->inflight && client->transcript_count == 0);
    ulock_unlock(&lock);
    return idle;
}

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
static int serial_wait(struct fsclient *client,
                       const struct fsclient_answer **answer) {
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + FSCLIENT_CALL_TIMEOUT;
    for (;;) {
        ulock_lock(&lock);
        if (client->serial_ready) {
            int status = client->serial_answer.status;
            if (answer != NULL)
                *answer = &client->serial_answer;
            ulock_unlock(&lock);
            return status;
        }
        uint32_t seen =
            atomic_load_explicit(&client->serial_word, memory_order_relaxed);
        ulock_unlock(&lock);
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            break;
        (void)aether_futex_wait((const uint32_t *)&client->serial_word, seen,
                                deadline);
    }
    ulock_lock(&lock);
    /* An answer that arrived as the deadline passed is still an answer. */
    if (client->serial_ready) {
        int status = client->serial_answer.status;
        if (answer != NULL)
            *answer = &client->serial_answer;
        ulock_unlock(&lock);
        return status;
    }
    if (client->inflight) {
        /* The call is abandoned and its session with it, so that a late answer
         * to it cannot be taken for an answer to the next one: the poll matches
         * by cookie and the cookies only go up, so an answer to a call this
         * client has stopped waiting for is discarded where it arrives. */
        (void)drop_session(client);
    }
    ulock_unlock(&lock);
    return AETHER_TIMED_OUT;
}

static bool reserve_answer(struct fsclient *client) {
    if (client->transcript_count < client->transcript_capacity)
        return true;
    if (client->transcript_capacity >
        SIZE_MAX / sizeof(*client->transcript) / 2)
        return false;
    size_t capacity = client->transcript_capacity * 2;
    bool embedded = client->transcript == &client->serial_answer;
    size_t batch = client->directory_batch == NULL
                       ? 0
                       : (size_t)(client->directory_batch - client->transcript);
    struct fsclient_answer *grown = urealloc(
        embedded ? NULL : client->transcript, capacity * sizeof(*grown));
    if (grown == NULL)
        return false;
    if (embedded)
        grown[0] = client->serial_answer;
    if (client->directory_batch != NULL)
        client->directory_batch = &grown[batch];
    client->transcript = grown;
    client->transcript_capacity = capacity;
    return true;
}

/* Issue one call, or hand back the answer it already has. */
static int submit(struct fsclient *client, uint32_t operation, uint64_t inode,
                  uint64_t offset, const char *name, uint32_t length,
                  const struct fsclient_fields *fields,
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
    if (client->replay < client->transcript_count) {
        const struct fsclient_answer *known =
            &client->transcript[client->replay];
        if (!same_key(known, operation, inode, offset, name, length,
                      name_length, fields))
            return AETHER_INVALID;
        if (known->operation == AETHER_FS_READ && known->status == AETHER_OK &&
            known->received != 0) {
            aether_handle_t destination = client->transfer_memory != 0
                                              ? client->transfer_memory
                                              : client->memory;
            if (known->destination != 0) {
                if (destination != known->destination ||
                    client->transfer_offset != 0)
                    return AETHER_INVALID;
            } else {
                int copied = aether_memory_write(
                    destination,
                    client->transfer_memory != 0 ? client->transfer_offset : 0,
                    known->data, known->received);
                if (copied != AETHER_OK)
                    return copied;
            }
        }
        ++client->replay;
        if (answer != NULL)
            *answer = known;
        return known->status;
    }
    /* Everything from here is the client's own state: the call that is in
     * flight, the cookie it is in flight under, the transcript the replay reads
     * and the scratch buffer a name is copied into. */
    ulock_lock(&lock);
    if (client->inflight) {
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    if (!client->serial && !reserve_answer(client)) {
        ulock_unlock(&lock);
        return AETHER_NO_MEMORY;
    }
    int cached_status;
    struct aether_fs_stat cached_stat = {0};
    /* Mutations evict their affected entries before submission. Other cached
     * inodes remain valid while a write or flush is on the wire. */
    if (fs_metadata_get(&metadata_cache, operation, inode, name, &cached_status,
                        &cached_stat)) {
        struct fsclient_answer *known =
            client->serial ? &client->serial_answer
                           : &client->transcript[client->transcript_count++];
        if (client->serial) {
            ufree(client->serial_answer.dirents);
            if (client->directory_batch == &client->serial_answer)
                client->directory_batch = NULL;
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
        if (!client->serial)
            ++client->replay;
        if (answer != NULL)
            *answer = known;
        ulock_unlock(&lock);
        return cached_status;
    }
    fs_metadata_invalidate(&metadata_cache, operation, inode);
    data_changed(operation, inode);
    if (client->session == 0 && mounted) {
        /* Mounted and its service not there: the call is frozen rather than
         * failed, and runs again once the service is. */
        ulock_unlock(&lock);
        return AETHER_BUSY;
    }
    if (client->serial) {
        /* A serial hold appends nothing, so its limit is not the transcript's
         * and it is not a size at all: what bounds this call is the service
         * answering, and what bounds the load is the memory the bytes are read
         * into. */
        if (name_length != 0)
            memcpy(client->scratch, name, (size_t)name_length + 1);
        if (client->next_cookie < FSCLIENT_COOKIE_BASE)
            client->next_cookie = FSCLIENT_COOKIE_BASE;
        uint64_t cookie = client->next_cookie++;
        client->inflight_cookie = cookie;
        ufree(client->serial_answer.dirents);
        if (client->directory_batch == &client->serial_answer)
            client->directory_batch = NULL;
        client->serial_answer =
            (struct fsclient_answer){.operation = operation,
                                     .status = AETHER_BUSY,
                                     .inode = inode,
                                     .offset = offset,
                                     .length = length,
                                     .name_length = name_length};
        if (name_length != 0)
            memcpy(client->serial_answer.name, name, (size_t)name_length + 1);
        client->serial_ready = false;
        aether_handle_t transfer = client->transfer_memory != 0
                                       ? client->transfer_memory
                                       : client->memory;
        int sent = fields == NULL
                       ? aether_fs_request(client->session, operation, inode,
                                           offset, length == 0 ? 0 : transfer,
                                           client->transfer_memory != 0
                                               ? client->transfer_offset
                                               : 0,
                                           length, cookie)
                       : aether_fs_identity(client->session, operation, inode,
                                            length == 0 ? 0 : transfer, length,
                                            fields->mode, fields->uid,
                                            fields->gid, cookie);
        if (sent != AETHER_OK) {
            /* Nothing was issued, so there is nothing to wait for: the caller
             * is handed the failure and the session is let go of if that is
             * what the failure says. */
            if (sent == AETHER_CLOSED && client->state == FSCLIENT_READY)
                (void)drop_session(client);
            ulock_unlock(&lock);
            return sent == AETHER_CLOSED && mounted ? AETHER_BUSY : sent;
        }
        sent_call(client, operation);
        ulock_unlock(&lock);
        return serial_wait(client, answer);
    }
    if (name_length != 0)
        memcpy(client->scratch, name, (size_t)name_length + 1);
    if (client->next_cookie < FSCLIENT_COOKIE_BASE)
        client->next_cookie = FSCLIENT_COOKIE_BASE;
    uint64_t cookie = client->next_cookie++;
    client->inflight_cookie = cookie;
    aether_handle_t transfer =
        client->transfer_memory != 0 ? client->transfer_memory : client->memory;
    int result = fields == NULL
                     ? aether_fs_request(client->session, operation, inode,
                                         offset, length == 0 ? 0 : transfer,
                                         client->transfer_memory != 0
                                             ? client->transfer_offset
                                             : 0,
                                         length, cookie)
                     : aether_fs_identity(client->session, operation, inode,
                                          length == 0 ? 0 : transfer, length,
                                          fields->mode, fields->uid,
                                          fields->gid, cookie);
    if (result != AETHER_OK) {
        /* A call that could not be sent at all is a session that is over, and
         * it has to be let go of here for the reason the poll lets go of one: a
         * session kept is every later call refused without ever reaching the
         * service, which is a filesystem gone for the rest of the boot. */
        if (result == AETHER_CLOSED && client->state == FSCLIENT_READY)
            drop_session(client);
        /* A service that is not there is not an answer: a call made just as it
         * went away is frozen like any other. */
        if (result == AETHER_CLOSED && mounted)
            result = AETHER_BUSY;
        ulock_unlock(&lock);
        return result;
    }
    struct fsclient_answer *pending =
        &client->transcript[client->transcript_count++];
    *pending = (struct fsclient_answer){.operation = operation,
                                        .status = AETHER_BUSY,
                                        .inode = inode,
                                        .offset = offset,
                                        .length = length,
                                        .name_length = name_length};
    if (operation == AETHER_FS_READ && client->transfer_offset == 0 &&
        client->transfer_memory == client->read_destination)
        pending->destination = client->read_destination;
    if (fields != NULL)
        pending->fields = *fields;
    if (name_length != 0)
        memcpy(pending->name, name, (size_t)name_length + 1);
    sent_call(client, operation);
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

bool posix_fsclient_read_cached(uint64_t cookie, uint64_t identifier,
                                uint64_t offset, aether_handle_t memory,
                                size_t length, size_t *actual) {
    if (!tagged(identifier))
        return false;
    ulock_lock(&lock);
    /* Only at the end of what the request has asked so far: a request that is
     * replaying its calls would find a call answered here missing from them.
     * A read is the last call its request makes, so nothing is asked after it
     * that a later replay could be thrown off by. */
    struct fsclient *client = find_client(cookie);
    bool fresh = client == NULL || (!client->inflight &&
                                    client->replay == client->transcript_count);
    bool kept = fresh && fs_data_read(&data_cache, inode_of(identifier), offset,
                                      length, memory, 0, actual);
    if (client != NULL && fresh && !kept)
        client->read_destination = memory;
    ulock_unlock(&lock);
    return kept;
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
    ulock_lock(&lock);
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
    ulock_unlock(&lock);
}

static const struct fsclient_name *named(uint64_t identifier) {
    for (size_t index = 0; index < name_count; ++index)
        if (names[index].identifier == identifier)
            return &names[index];
    return NULL;
}

/* Drop what was remembered about one name in one directory. */
static void forget(uint64_t parent, const char *name) {
    ulock_lock(&lock);
    for (size_t index = 0; index < name_count; ++index) {
        if (names[index].parent != (FSCLIENT_TAG | parent) ||
            !same(names[index].name, name))
            continue;
        names[index] = names[--name_count];
        --index;
    }
    ulock_unlock(&lock);
}

/* Resolve a single component under `inode`. */
static int step(struct fsclient *client, uint64_t inode, const char *component,
                size_t length, uint64_t *found, struct aether_fs_stat *stat) {
    char name[AETHER_POSIX_NAME_MAX];
    if (length == 0 || length >= sizeof(name))
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(name, component, length);
    name[length] = 0;
    const struct fsclient_answer *answer;
    int result = submit(client, AETHER_FS_LOOKUP, inode, 0, name,
                        (uint32_t)sizeof(struct aether_fs_stat), NULL, &answer);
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
static int walk(struct fsclient *client, const char *path, size_t from,
                size_t end, uint64_t *inode, struct aether_fs_stat *stat) {
    uint64_t current = FSCLIENT_ROOT;
    struct aether_fs_stat current_stat;
    const struct fsclient_answer *answer;
    int result = submit(client, AETHER_FS_STAT, current, 0, NULL,
                        (uint32_t)sizeof(struct aether_fs_stat), NULL, &answer);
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
        result = step(client, current, path + start, index - start, &current,
                      &current_stat);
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

static const char *relative_path(const char *path) {
    ulock_lock(&lock);
    const char *relative = posix_vfs_name_relative(&mount_names, path);
    ulock_unlock(&lock);
    return relative;
}

static int fsclient_lookup(void *context, const char *path,
                           struct aether_archive_entry *entry) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    const char *relative = relative_path(path);
    if (relative == NULL)
        return AETHER_NOT_FOUND;
    size_t length = strlen(relative);
    uint64_t inode;
    struct aether_fs_stat stat;
    int result = walk(client, relative, 0, length, &inode, &stat);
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
    result = submit(client, AETHER_FS_READ, inode, 0, NULL, (uint32_t)stat.size,
                    NULL, &answer);
    if (result != AETHER_OK)
        return result;
    if (answer->received != stat.size)
        return AETHER_INVALID;
    result = aether_memory_read(client->memory, 0, (void *)answer->reply.link,
                                answer->received);
    if (result != AETHER_OK)
        return result;
    entry->data = answer->reply.link;
    entry->size = (size_t)stat.size;
    return AETHER_OK;
}

static int fsclient_next(void *context, const char *path, uint64_t *position,
                         struct aether_archive_entry *entry,
                         char name[AETHER_POSIX_NAME_MAX]) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    const char *relative = relative_path(path);
    if (relative == NULL)
        return AETHER_NOT_FOUND;
    uint64_t inode = client->directory_inode;
    int result;
    /* Resolve once per hold; replay starts with an empty path cache. */
    if (inode == 0 || !same(client->directory_path, relative)) {
        struct aether_fs_stat stat;
        size_t length = strlen(relative);
        if (length >= sizeof(client->directory_path))
            return AETHER_POSIX_NAME_TOO_LONG;
        result = walk(client, relative, 0, length, &inode, &stat);
        if (result != AETHER_OK)
            return result;
        if ((stat.mode & 0170000U) != 0040000U)
            return AETHER_POSIX_NOT_DIRECTORY;
        memcpy(client->directory_path, relative, length + 1);
        client->directory_inode = inode;
    }
    const struct aether_fs_dirent *dirent = NULL;
    if (client->directory_batch != NULL &&
        client->directory_batch->inode == inode) {
        size_t count =
            client->directory_batch->received / sizeof(struct aether_fs_dirent);
        if (*position < client->directory_cursor) {
            client->directory_index = 0;
            client->directory_cursor = client->directory_batch->offset;
        }
        while (client->directory_index < count &&
               client->directory_cursor < *position)
            client->directory_cursor =
                client->directory_batch->dirents[client->directory_index++]
                    .next;
        if (client->directory_index < count &&
            client->directory_cursor == *position)
            dirent = &client->directory_batch->dirents[client->directory_index];
    }
    if (dirent == NULL) {
        const struct fsclient_answer *answer;
        result = submit(client, AETHER_FS_READDIR, inode, *position, NULL,
                        FSCLIENT_DIRECTORY_BATCH *
                            (uint32_t)sizeof(struct aether_fs_dirent),
                        NULL, &answer);
        if (result != AETHER_OK)
            return result;
        if (answer->received == 0)
            return AETHER_NOT_FOUND;
        client->directory_batch = answer;
        client->directory_index = 0;
        client->directory_cursor = answer->offset;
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
static int split(struct fsclient *client, const char *path, uint64_t *parent,
                 char *name, size_t capacity) {
    const char *relative = relative_path(path);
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
    int result = walk(client, relative, 0, prefix, &inode, &stat);
    if (result != AETHER_OK)
        return result;
    *parent = inode;
    return AETHER_OK;
}

static int fsclient_create(void *context, const char *path, uint32_t mode,
                           struct posix_owner owner,
                           struct aether_archive_entry *entry) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    char name[AETHER_POSIX_NAME_MAX];
    uint64_t parent;
    int result = split(client, path, &parent, name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    uint32_t type = mode & 0170000U;
    uint32_t operation = type == 0040000U ? AETHER_FS_MKDIR : AETHER_FS_CREATE;
    const struct fsclient_fields fields = {
        .mode = (mode & 07777U) | (type == 0140000U ? type : 0),
        .uid = owner.uid,
        .gid = owner.gid};
    const struct fsclient_answer *answer;
    result = submit(client, operation, parent, 0, name,
                    (uint32_t)sizeof(struct aether_fs_stat), &fields, &answer);
    if (result != AETHER_OK)
        return result;
    return describe(&answer->reply.stat, entry);
}

static int fsclient_symlink(void *context, const char *path, const char *target,
                            struct posix_owner owner,
                            struct aether_archive_entry *entry) {
    (void)context;
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    size_t target_length = strnlen(target, FSCLIENT_LINK_MAX + 1);
    if (target_length > FSCLIENT_LINK_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;

    char name[AETHER_POSIX_NAME_MAX];
    uint64_t parent;
    int result = split(client, path, &parent, name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    size_t name_size = strlen(name) + 1;
    size_t size = name_size + target_length + 1;
    if (size < sizeof(struct aether_fs_stat))
        size = sizeof(struct aether_fs_stat);
    memcpy(client->scratch + name_size, target, target_length + 1);
    const struct fsclient_fields fields = {
        .mode = 0120777U, .uid = owner.uid, .gid = owner.gid};
    const struct fsclient_answer *answer;
    result = submit(client, AETHER_FS_CREATE, parent, 0, name, (uint32_t)size,
                    &fields, &answer);
    if (result != AETHER_OK)
        return result;
    return describe(&answer->reply.stat, entry);
}

static int fsclient_unlink(void *context, const char *path, bool directory) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    (void)directory;
    char name[AETHER_POSIX_NAME_MAX];
    uint64_t parent;
    int result = split(client, path, &parent, name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    const struct fsclient_answer *answer;
    return submit(client, AETHER_FS_UNLINK, parent, 0, name,
                  (uint32_t)sizeof(struct aether_fs_stat), NULL, &answer);
}

static bool fsclient_owns(void *context, uint64_t identifier) {
    (void)context;
    return tagged(identifier) && inode_of(identifier) >= FSCLIENT_ROOT;
}

/* Who a file belongs to. */
static int fsclient_chown(void *context, uint64_t identifier, uint32_t uid,
                          uint32_t gid) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    if (!fsclient_owns(NULL, identifier))
        return AETHER_NOT_FOUND;
    const struct fsclient_fields fields = {.uid = uid, .gid = gid};
    const struct fsclient_answer *answer;
    return submit(client, AETHER_FS_CHOWN, inode_of(identifier), 0, NULL, 0,
                  &fields, &answer);
}

static int fsclient_stat(void *context, uint64_t identifier,
                         struct aether_archive_entry *entry) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    if (!fsclient_owns(NULL, identifier))
        return AETHER_NOT_FOUND;
    const struct fsclient_answer *answer;
    int result = submit(client, AETHER_FS_STAT, inode_of(identifier), 0, NULL,
                        (uint32_t)sizeof(struct aether_fs_stat), NULL, &answer);
    if (result != AETHER_OK)
        return result;
    return describe(&answer->reply.stat, entry);
}

/* How much room the filesystem has, as its driver counts it. */
static int fsclient_stats(void *context, struct posix_filesystem_space *space) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    const struct fsclient_answer *answer;
    int result =
        submit(client, AETHER_FS_STATS, 0, 0, NULL,
               (uint32_t)sizeof(struct aether_fs_space), NULL, &answer);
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
                         aether_handle_t memory, uint64_t memory_offset,
                         size_t length, size_t *actual) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    if (length == 0 || memory == 0)
        return AETHER_INVALID;
    if (length > client->scratch_size)
        length = client->scratch_size;
    client->transfer_memory = memory;
    client->transfer_offset = memory_offset;
    const struct fsclient_answer *answer;
    int result = submit(client, AETHER_FS_READ, inode_of(identifier), offset,
                        NULL, (uint32_t)length, NULL, &answer);
    if (result != AETHER_BUSY) {
        client->transfer_memory = 0;
        client->transfer_offset = 0;
    }
    if (result != AETHER_OK)
        return result;
    if (answer->received > length)
        return AETHER_INVALID;
    client->transfer_memory = 0;
    client->transfer_offset = 0;
    *actual = answer->received;
    return AETHER_OK;
}

static int fsclient_write(void *context, const struct posix_process *process,
                          uint64_t identifier, uint64_t offset,
                          aether_handle_t memory, uint64_t memory_offset,
                          size_t length, size_t *actual) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    (void)process;
    if (length == 0)
        return AETHER_INVALID;
    if (length > client->scratch_size)
        length = client->scratch_size;
    if (memory == 0)
        return AETHER_INVALID;
    client->transfer_memory = memory;
    client->transfer_offset = memory_offset;
    const struct fsclient_answer *answer;
    int result = submit(client, AETHER_FS_WRITE, inode_of(identifier), offset,
                        NULL, (uint32_t)length, NULL, &answer);
    if (result != AETHER_BUSY) {
        client->transfer_memory = 0;
        client->transfer_offset = 0;
    }
    if (result != AETHER_OK)
        return result;
    if (answer->received > length)
        return AETHER_INVALID;
    client->transfer_memory = 0;
    client->transfer_offset = 0;
    *actual = answer->received;
    return AETHER_OK;
}

static int fsclient_truncate(void *context, uint64_t identifier,
                             uint64_t length) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    const struct fsclient_answer *answer;
    return submit(client, AETHER_FS_TRUNCATE, inode_of(identifier), length,
                  NULL, 0, NULL, &answer);
}

/* The mode travels where a truncate's length travels -- in the call's offset --
 * because it is the same kind of argument: a number the driver writes into the
 * inode rather than bytes it moves. */
static int fsclient_chmod(void *context, uint64_t identifier, uint32_t mode) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    const struct fsclient_answer *answer;
    return submit(client, AETHER_FS_CHMOD, inode_of(identifier), mode, NULL, 0,
                  NULL, &answer);
}

/* The two times, which do not fit in a number and so travel the way bytes do:
 * through the region. */
static int fsclient_utimens(void *context, uint64_t identifier,
                            const int64_t times[4]) {
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    struct aether_fs_times asked = {.atime_seconds = times[0],
                                    .atime_nanoseconds = times[1],
                                    .mtime_seconds = times[2],
                                    .mtime_nanoseconds = times[3]};
    memcpy(client->scratch, &asked, sizeof(asked));
    const struct fsclient_answer *answer;
    return submit(client, AETHER_FS_UTIMENS, inode_of(identifier), 0, NULL,
                  (uint32_t)sizeof(asked), NULL, &answer);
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
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    char from_name[AETHER_POSIX_NAME_MAX];
    char to_name[AETHER_POSIX_NAME_MAX];
    uint64_t from_parent;
    uint64_t to_parent;
    int result =
        split(client, from, &from_parent, from_name, sizeof(from_name));
    if (result != AETHER_OK)
        return result;
    result = split(client, to, &to_parent, to_name, sizeof(to_name));
    if (result != AETHER_OK)
        return result;
    /* Both names travel in the region, one after the other, each with its
     * terminator -- a rename is the one call that has two of everything, and
     * the second is not an argument beside the first but a peer of it. */
    size_t from_length = strlen(from_name);
    size_t to_length = strlen(to_name);
    size_t total = from_length + 1 + to_length + 1;
    if (total > client->scratch_size)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(client->scratch, from_name, from_length + 1);
    memcpy(client->scratch + from_length + 1, to_name, to_length + 1);
    const struct fsclient_answer *answer;
    result = submit(client, AETHER_FS_RENAME, to_parent, from_parent, NULL,
                    (uint32_t)total, NULL, &answer);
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
    struct fsclient *client = current_client();
    if (client == NULL || client->scratch == NULL)
        return AETHER_BUSY;
    (void)context;
    (void)identifier;
    const struct fsclient_answer *answer;
    return submit(client, AETHER_FS_FLUSH, 0, 0, NULL, 0, NULL, &answer);
}

static int path_locked(void *context, uint64_t identifier, char *path,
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

static int fsclient_path(void *context, uint64_t identifier, char *path,
                         size_t capacity) {
    ulock_lock(&lock);
    int result = path_locked(context, identifier, path, capacity);
    ulock_unlock(&lock);
    return result;
}

/* Being told where this filesystem answers is being told how to read the paths
 * it will be given: the same bytes are under a second name, and the name it
 * started from stays until it is taken away again. */
static int fsclient_attach(void *context, const char *path) {
    (void)context;
    ulock_lock(&lock);
    int result = posix_vfs_name_add(&mount_names, path);
    ulock_unlock(&lock);
    return result;
}

static int fsclient_detach(void *context, const char *path) {
    (void)context;
    ulock_lock(&lock);
    int result = posix_vfs_name_remove(&mount_names, path);
    ulock_unlock(&lock);
    return result;
}

const struct posix_filesystem posix_fsclient_filesystem = {
    .name = "ext2",
    .read_only = false,
    .lookup = fsclient_lookup,
    .next = fsclient_next,
    .create = fsclient_create,
    .symlink = fsclient_symlink,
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
