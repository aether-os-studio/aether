#include "blockclient.h"

#include "nodes.h"

#include <aether/ambus.h>
#include <aether/block.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdatomic.h>

/* A request moves whole sectors, and says how much it moves in bytes. */
#define BLOCK_SECTOR 512U

/* How often the walk asks about a name nothing has answered to. */
#define BLOCK_RETRY_INTERVAL UINT64_C(1000000000)

/* The bus prefix the walk watches, so a device arriving later wakes it. */
#define BLOCK_PREFIX "block/"

/* The cookies the bus and the connect use live below the range the requests
 * carry, and the connect's is one the walk never takes, so that a reply can be
 * told apart by its cookie alone. */
#define BLOCK_CONNECT_COOKIE UINT64_C(1)
#define BLOCK_LOOKUP_COOKIE (BLOCK_CONNECT_COOKIE + 1)
#define BLOCK_COOKIE_BASE (UINT64_C(1) << 32)

/* How long an answered transfer is kept for the request that asked for it. */
#define BLOCK_ANSWER_TIMEOUT UINT64_C(1000000000)

enum blockclient_phase {
    BLOCK_IDLE,
    BLOCK_RESOLVING,
    BLOCK_CONNECTING,
};

enum block_job_state {
    BLOCK_JOB_NONE,
    BLOCK_JOB_OUT,
    BLOCK_JOB_DONE,
};

struct block_device {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    aether_handle_t endpoint;
    aether_handle_t session;
    uint64_t sectors;
    uint32_t max_transfer;
    bool readonly, stable;
    uint8_t identifier[16];
    char service[AMBUS_NAME_SIZE];
    /* 0 for a disk; a disk's place among disks names it. */
    uint32_t partition;
    size_t disk_number;
    bool numbered;
    /* The devtmpfs node published for it, empty while it has none. */
    char node[AMBUS_NAME_SIZE];
};

/* One transfer, from the call that starts it to the call that takes its answer.
 */
struct block_job {
    uint64_t request;
    uint64_t wire;
    uint64_t sector;
    uint32_t index;
    uint32_t skip;
    uint32_t span;
    uint32_t served;
    aether_handle_t transfer_memory;
    uint64_t transfer_offset;
    bool write;
    bool merging;
    bool direct;
    int status;
};

static aether_handle_t bus;
static aether_handle_t queue;
static aether_handle_t reply;
static uintptr_t queue_mapping;
static aether_handle_t memory;
static uint64_t retry_at;
static bool watching;
static uint64_t lookup_cookie = BLOCK_LOOKUP_COOKIE;
static uint64_t next_cookie = BLOCK_COOKIE_BASE;
static enum blockclient_phase phase;
static char scan_after[AMBUS_NAME_SIZE];
/* The block devices found so far, in a pool rather than a table of fixed
 * length. */
static struct session_pool device_pool = {.live = NULL,
                                          .free = NULL,
                                          .table = NULL,
                                          .table_capacity = 0,
                                          .next_id = 0,
                                          .id_limit = UINT32_MAX,
                                          .element_size =
                                              sizeof(struct block_device),
                                          .chunk = 1U,
                                          .live_count = 0};
/* The channel to the device being connected to, held between the bus naming it
 * and its session answering. */
static aether_handle_t connecting;
/* The device a connect answers for, plus one: zero is one the walk has just
 * found, anything else one already known that answered again. */
static size_t connecting_for;
/* A notice named something under the prefix, so the devices already known are
 * asked about again: the one that changed may be one of them. */
static bool recheck_pending;
static size_t recheck_next;
/* The device the lookup in flight is asking about, which is none of the walk's
 * own questions about a name nothing has answered to yet. */
static bool lookup_is_recheck;
static size_t lookup_index;
static struct block_job job;
static _Atomic enum block_job_state job_state;
static uint64_t job_deadline;
static struct ulock job_lock;

/* The device a number names, read under the pool's lock and handed back as the
 * room it is: no reference, because nothing here gives a device back. */
static const struct block_device *device_of(size_t index) {
    ulock_lock(&device_pool.lock);
    const struct block_device *device =
        (const struct block_device *)session_pool_find_locked(&device_pool,
                                                              index);
    ulock_unlock(&device_pool.lock);
    return device;
}

/* The same room, for the pass that has to write to it. */
static struct block_device *device_at(size_t index) {
    ulock_lock(&device_pool.lock);
    struct block_device *device =
        (struct block_device *)session_pool_find_locked(&device_pool, index);
    ulock_unlock(&device_pool.lock);
    return device;
}

/* Whether a device is one the bus still answers for. */
static bool device_live(size_t index) {
    ulock_lock(&device_pool.lock);
    const struct block_device *device =
        (const struct block_device *)session_pool_find_locked(&device_pool,
                                                              index);
    bool live = device != NULL && device->session != 0;
    ulock_unlock(&device_pool.lock);
    return live;
}

static size_t next_disk;

/* A disk is vd<letters> in the order disks were found; a partition is its
 * disk's name and number, as vda2. False while the disk is not known yet. */
static bool node_name(char *name, const struct block_device *device) {
    const struct block_device *disk = device;
    if (device->partition != 0) {
        disk = NULL;
        for (size_t index = 0; index < device_pool.live_count && disk == NULL;
             ++index) {
            const struct block_device *candidate = device_of(index);
            uint8_t derived[16];
            if (candidate == NULL || candidate->partition != 0 ||
                !candidate->numbered)
                continue;
            aether_block_partition_identifier(derived, candidate->identifier,
                                              device->partition);
            if (memcmp(derived, device->identifier, 16) == 0)
                disk = candidate;
        }
        if (disk == NULL)
            return false;
    }
    memcpy(name, "vd", 2);
    char digits[16];
    size_t count = 0, at = 2, index = disk->disk_number;
    do {
        digits[count++] = (char)('a' + index % 26U);
        if (index < 26U)
            break;
        index = index / 26U - 1U;
    } while (count < sizeof(digits));
    while (count != 0)
        name[at++] = digits[--count];
    for (uint32_t value = device->partition; value != 0; value /= 10U)
        digits[count++] = (char)('0' + value % 10U);
    while (count != 0)
        name[at++] = digits[--count];
    name[at] = 0;
    return true;
}

static void publish_node(struct block_device *device, size_t number) {
    struct posix_device node = {
        .mode = 0060666U,
        .device = AETHER_DEVICE(AETHER_MAJOR_BLOCK, (uint32_t)number),
        .size = device->sectors * BLOCK_SECTOR,
        .subsystem = "block"};
    if (device->node[0] != 0 || !node_name(node.name, device))
        return;
    if (posix_nodes_devtmpfs_publish(&node) == AETHER_OK)
        memcpy(device->node, node.name, sizeof(device->node));
}

static void identity_node(char *name, const struct block_device *device) {
    char service[AMBUS_NAME_SIZE];
    aether_block_name(service, "block", device->identifier, true);
    memcpy(name, "disk/by-id/", 11);
    memcpy(name + 11, service + 9, 33);
}

int posix_blockclient_filesystem(uint64_t number, char name[AMBUS_NAME_SIZE]) {
    if (AETHER_DEVICE_MAJOR(number) != AETHER_MAJOR_BLOCK)
        return AETHER_NOT_FOUND;
    const struct block_device *device = device_of(AETHER_DEVICE_MINOR(number));
    if (device == NULL || device->session == 0)
        return AETHER_NOT_FOUND;
    aether_block_name(name, "fs", device->identifier, device->stable);
    return AETHER_OK;
}

/* The queue, the scratch object and the channel every answer comes back on. */
static bool open_ends(void) {
    int64_t handle = aether_queue_create(16);
    if (handle < 0)
        return false;
    queue = (aether_handle_t)handle;
    handle = aether_queue_map(queue, 0, 0);
    if (handle < 0)
        return false;
    queue_mapping = (uintptr_t)handle;
    handle = aether_memory_create(AETHER_BLOCK_MAX_TRANSFER,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return false;
    memory = (aether_handle_t)handle;
    /* Everything said to this client comes back here: the request for a device
     * goes out with this as its reply, and the session the device names carries
     * on the same queue. */
    handle = aether_channel_create(queue);
    if (handle < 0)
        return false;
    reply = (aether_handle_t)handle;
    return true;
}

/* Ask the bus about the next name. The answer is caught by the poll, so a
 * name nothing answers to costs a message and no waiting at all. */
static int ask(void) {
    if (phase != BLOCK_IDLE)
        return AETHER_BUSY;
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < retry_at)
        return AETHER_BUSY;
    retry_at = now + BLOCK_RETRY_INTERVAL;
    /* The next name to ask about is the one after the devices already found:
     * a device's place in the walk is the number it will be given. */

    ++lookup_cookie;
    if (lookup_cookie == BLOCK_CONNECT_COOKIE ||
        lookup_cookie >= BLOCK_COOKIE_BASE)
        lookup_cookie = BLOCK_LOOKUP_COOKIE;
    int result =
        ambus_enumerate(bus, reply, BLOCK_PREFIX, scan_after, lookup_cookie);
    if (result != AETHER_OK)
        return result;
    lookup_is_recheck = false;
    phase = BLOCK_RESOLVING;
    return AETHER_BUSY;
}

/* Ask the bus whether a device found before is still answered for: a name
 * nothing answers to is a device that went away. */
static int recheck(void) {
    if (phase != BLOCK_IDLE)
        return AETHER_BUSY;
    while (recheck_next < device_pool.live_count) {
        size_t index = recheck_next++;
        const struct block_device *device = device_of(index);
        if (device == NULL)
            continue;
        ++lookup_cookie;
        if (lookup_cookie == BLOCK_CONNECT_COOKIE ||
            lookup_cookie >= BLOCK_COOKIE_BASE)
            lookup_cookie = BLOCK_LOOKUP_COOKIE;
        int result = ambus_lookup(bus, reply, device->service, lookup_cookie);
        if (result != AETHER_OK)
            continue;
        lookup_is_recheck = true;
        lookup_index = index;
        phase = BLOCK_RESOLVING;
        return AETHER_BUSY;
    }
    recheck_pending = false;
    return AETHER_BUSY;
}

int posix_blockclient_start(aether_handle_t endpoint) {
    bus = endpoint;
    if (queue_mapping == 0 && !open_ends())
        return AETHER_LIMIT;
    /* Asking the bus to call back is what makes a device that arrives after
     * the walk give up polling for it; a bus that refuses leaves the walk. */
    if (!watching && ambus_watch(bus, reply, BLOCK_PREFIX, 0) == AETHER_OK)
        watching = true;
    int result = ask();
    if (recheck_pending)
        result = recheck();
    return result;
}

bool posix_blockclient_pending(void) { return job_state == BLOCK_JOB_OUT; }

bool posix_blockclient_busy(void) { return job_state != BLOCK_JOB_NONE; }

bool posix_blockclient_watching(void) { return queue_mapping != 0; }

bool posix_blockclient_owns(uint64_t device) {
    if (AETHER_DEVICE_MAJOR(device) != AETHER_MAJOR_BLOCK)
        return false;
    const struct block_device *found = device_of(AETHER_DEVICE_MINOR(device));
    return found != NULL && found->session != 0;
}

void posix_blockclient_observe(struct aether_queue_wait *wait) {
    if (queue_mapping == 0) {
        *wait = (struct aether_queue_wait){0, 0};
        return;
    }
    const struct aether_queue_header *header =
        (const struct aether_queue_header *)queue_mapping;
    *wait = (struct aether_queue_wait){queue, aether_queue_sequence(header)};
}

/* What a device answered, written where its number says it belongs: the
 * session it is reached by, and the node it is. */
static void record(struct block_device *device, size_t number,
                   const struct aether_block_control *control,
                   aether_handle_t session) {
    memcpy(device->identifier, control->identifier, sizeof(device->identifier));
    device->stable = (control->flags & AETHER_BLOCK_IDENTIFIED) != 0;
    aether_block_name(device->service, "block", device->identifier,
                      device->stable);
    device->endpoint = connecting;
    connecting = 0;
    device->session = session;
    device->sectors = control->sectors;
    device->max_transfer = control->max_transfer > AETHER_BLOCK_MAX_TRANSFER
                               ? AETHER_BLOCK_MAX_TRANSFER
                               : control->max_transfer;
    device->readonly = (control->flags & AETHER_BLOCK_READONLY) != 0;
    if (device->max_transfer < BLOCK_SECTOR)
        device->max_transfer = BLOCK_SECTOR;
    device->partition = (uint32_t)control->sector;
    if (device->partition == 0 && !device->numbered) {
        device->disk_number = next_disk++;
        device->numbered = true;
    }
    publish_node(device, number);
    /* Partitions found before their disk are named now. */
    if (device->partition == 0)
        for (size_t index = 0; index < device_pool.live_count; ++index) {
            struct block_device *other = device_at(index);
            if (other != NULL && other->partition != 0 && other->session != 0)
                publish_node(other, index);
        }
    struct posix_device node = {
        .mode = 0060666U,
        .device = AETHER_DEVICE(AETHER_MAJOR_BLOCK, (uint32_t)number),
        .size = control->sectors * BLOCK_SECTOR,
        .subsystem = "block"};
    if (device->stable) {
        identity_node(node.name, device);
        (void)posix_nodes_devtmpfs_publish(&node);
    }
}

/* The shared reply channel outlives each private session. */
static void close_session(aether_handle_t session) {
    (void)aether_block_request(session, AETHER_BLOCK_CLOSE, 0, 0, 0, 0, 0);
    (void)aether_destroy_handle(session);
}

/* A device has answered with a session, and said how big it is. */
static void found(const struct aether_block_control *control,
                  aether_handle_t session) {
    for (size_t index = 0; index < device_pool.live_count; ++index) {
        struct block_device *known = device_at(index);
        if (known == NULL ||
            memcmp(known->identifier, control->identifier, 16) != 0)
            continue;
        if (known->session == 0) {
            if (known->endpoint != 0)
                (void)aether_destroy_handle(known->endpoint);
            record(known, index, control, session);
        } else {
            close_session(session);
            (void)aether_destroy_handle(connecting);
            connecting = 0;
        }
        return;
    }
    size_t number = 0;
    struct block_device *device = session_pool_acquire(&device_pool, &number);
    if (device == NULL) {
        /* No room to record it, so the device is given up and the walk asks
         * its name again: that is what a device that did not answer is. */
        close_session(session);
        if (connecting != 0) {
            (void)aether_destroy_handle(connecting);
            connecting = 0;
        }
        return;
    }
    record(device, number, control, session);
}

/* A device already known answered again, so what it is reached by is the new
 * session and the old one is let go of: a device put back keeps its place. */
static void refreshed(size_t index, const struct aether_block_control *control,
                      aether_handle_t session) {
    struct block_device *device = device_at(index);
    if (device == NULL ||
        memcmp(device->identifier, control->identifier, 16) != 0 ||
        device->stable != ((control->flags & AETHER_BLOCK_IDENTIFIED) != 0)) {
        close_session(session);
        if (connecting != 0) {
            (void)aether_destroy_handle(connecting);
            connecting = 0;
        }
        return;
    }
    if (device->session != 0)
        close_session(device->session);
    if (device->endpoint != 0)
        (void)aether_destroy_handle(device->endpoint);
    record(device, index, control, session);
}

static void complete_job(int status) {
    job.status = status;
    job_deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + BLOCK_ANSWER_TIMEOUT;
    job_state = BLOCK_JOB_DONE;
}

/* A device the bus no longer answers for: its session and channel are let go
 * of and its node leaves devtmpfs, so a device put back is found again. */
static void lost(size_t index) {
    ulock_lock(&device_pool.lock);
    struct block_device *device =
        (struct block_device *)session_pool_find_locked(&device_pool, index);
    if (device == NULL || device->session == 0) {
        ulock_unlock(&device_pool.lock);
        return;
    }
    close_session(device->session);
    if (device->endpoint != 0)
        (void)aether_destroy_handle(device->endpoint);
    device->session = 0;
    device->endpoint = 0;
    ulock_unlock(&device_pool.lock);
    /* The old session cannot answer. A pending raw transfer would also
     * keep the dispatcher from retrying other parked file requests. */
    if (job.index == index && (job_state == BLOCK_JOB_OUT ||
                               (job_state == BLOCK_JOB_DONE && job.merging &&
                                job.status == AETHER_OK)))
        complete_job(AETHER_POSIX_NO_DEVICE);
    char node[AMBUS_NAME_SIZE];
    if (device->node[0] != 0) {
        posix_nodes_devtmpfs_unpublish(device->node);
        device->node[0] = 0;
    }
    if (device->stable) {
        identity_node(node, device);
        posix_nodes_devtmpfs_unpublish(node);
    }
    const char *name = device->service;
    const char head[] = "block: ";
    const char tail[] = " is gone";
    char message[sizeof(head) + AMBUS_NAME_SIZE + sizeof(tail)];
    size_t length = 0;
    memcpy(message, head, sizeof(head) - 1);
    length += sizeof(head) - 1;
    size_t name_length = strlen(name);
    memcpy(message + length, name, name_length);
    length += name_length;
    memcpy(message + length, tail, sizeof(tail));
    length += sizeof(tail) - 1;
    (void)aether_log_print(AETHER_LOG_INFO, message, length);
}

/* The bus has answered with a channel to the device. Ask it for a session on
 * the same queue; the answer says how big the device is. */
static void resolved(aether_handle_t capability) {
    connecting = capability;
    int result = aether_block_connect(capability, reply, BLOCK_CONNECT_COOKIE);
    if (result != AETHER_OK) {
        (void)aether_destroy_handle(capability);
        connecting = 0;
        phase = BLOCK_IDLE;
        return;
    }
    phase = BLOCK_CONNECTING;
}

static bool poll_locked(void) {
    if (queue_mapping == 0)
        return false;
    bool work = false;
    for (size_t count = 0; count < 8; ++count) {
        struct aether_completion completion;
        aether_handle_t capability;
        int result = aether_queue_receive(
            queue, (const struct aether_queue_header *)queue_mapping,
            &completion, &capability);
        if (result != AETHER_OK)
            break;
        work = true;
        /* Nothing this client asked for carries cookie zero: that is the
         * subscription's reply and the notices the prefix makes. */
        if (completion.cookie == 0) {
            struct ambus_control notice;
            if (ambus_decode(&completion, &notice) == AETHER_OK &&
                notice.operation == AMBUS_NOTICE) {
                /* A name under the prefix appeared or went away: the walk asks
                 * on, and every device known is asked about again. */
                retry_at = 0;
                scan_after[0] = 0;
                recheck_pending = true;
                recheck_next = 0;
            }
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        if (phase == BLOCK_RESOLVING && completion.cookie == lookup_cookie) {
            struct ambus_control control;
            bool present =
                completion.flags == AETHER_COMPLETION_CHANNEL &&
                ambus_decode(&completion, &control) == AETHER_OK &&
                control.operation ==
                    (lookup_is_recheck ? AMBUS_LOOKUP : AMBUS_ENUMERATE) &&
                control.status == AETHER_OK;
            bool rechecked = lookup_is_recheck;
            size_t index = lookup_index;
            lookup_is_recheck = false;
            if (rechecked) {
                if (present && capability != 0 && !device_live(index)) {
                    /* A device that went away is answering under its name
                     * again: it keeps its place and its new channel. */
                    connecting_for = index + 1;
                    resolved(capability);
                } else {
                    /* A device still there is reached by the session it has:
                     * the channel here is a second way in, not that one. */
                    if (capability != 0)
                        (void)aether_destroy_handle(capability);
                    if (!present)
                        lost(index);
                    phase = BLOCK_IDLE;
                }
            } else if (present && capability != 0) {
                memcpy(scan_after, control.name, sizeof(scan_after));
                retry_at = 0;
                resolved(capability);
            } else {
                /* Nothing answers to that name yet, so the walk stays where it
                 * is: a device registered later is still found, and a machine
                 * that has none pays one message per interval. */
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                scan_after[0] = 0;
                phase = BLOCK_IDLE;
            }
            continue;
        }
        if (phase == BLOCK_CONNECTING &&
            completion.cookie == BLOCK_CONNECT_COOKIE) {
            struct aether_block_control control;
            if (capability != 0 &&
                aether_block_decode(&completion, &control) == AETHER_OK &&
                control.operation == AETHER_BLOCK_CONNECT &&
                control.status == 0 && control.sectors != 0) {
                phase = BLOCK_IDLE;
                if (connecting_for != 0) {
                    size_t index = connecting_for - 1;
                    connecting_for = 0;
                    refreshed(index, &control, capability);
                } else {
                    found(&control, capability);
                }
            } else {
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                if (connecting != 0)
                    (void)aether_destroy_handle(connecting);
                connecting = 0;
                connecting_for = 0;
                phase = BLOCK_IDLE;
            }
            continue;
        }
        if (job_state == BLOCK_JOB_OUT && completion.cookie == job.wire) {
            struct aether_block_control control;
            int status = aether_block_decode(&completion, &control) == AETHER_OK
                             ? control.status
                             : AETHER_INVALID;
            /* An answer to a request answers it and carries nothing: a handle
             * that came with one is the caller's to let go of, and a receive
             * that installed it is the only place that can. */
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            complete_job(status);
            continue;
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
    if (job_state == BLOCK_JOB_OUT) {
        const struct block_device *device = device_of(job.index);
        if (device != NULL && device->session != 0 &&
            aether_channel_status(device->session) == AETHER_CLOSED) {
            lost(job.index);
            retry_at = 0;
            scan_after[0] = 0;
            work = true;
        }
    }
    return work;
}

/* Put one request of the job that is being built on the wire. */
static int submit(uint32_t operation) {
    const struct block_device *device = device_of(job.index);
    if (device == NULL)
        return AETHER_POSIX_NO_DEVICE;
    aether_handle_t transfer_memory = job.direct ? job.transfer_memory : memory;
    uint64_t transfer_offset = job.direct ? job.transfer_offset : 0;
    uint64_t wire = next_cookie++;
    job.wire = wire;
    job_state = BLOCK_JOB_OUT;
    int result =
        aether_block_request(device->session, operation, job.sector,
                             transfer_memory, transfer_offset, job.span, wire);
    if (result != AETHER_OK) {
        /* Nothing went out, so there is nothing to wait for and nothing that
         * can answer. */
        job_state = BLOCK_JOB_NONE;
        return result;
    }
    return AETHER_BUSY;
}

static int transfer_locked(uint64_t cookie, bool write, uint64_t device,
                           uint64_t position, aether_handle_t transfer_memory,
                           uint64_t transfer_offset, size_t count,
                           size_t *actual) {
    *actual = 0;
    if (transfer_memory == 0 || transfer_offset > UINT64_MAX - (uint64_t)count)
        return AETHER_INVALID;
    if (job_state == BLOCK_JOB_DONE && job.request == cookie &&
        job.status != AETHER_OK) {
        job_state = BLOCK_JOB_NONE;
        return job.status;
    }
    uint32_t index = AETHER_DEVICE_MINOR(device);
    const struct block_device *target = device_of(index);
    if (target == NULL || target->session == 0)
        return AETHER_POSIX_NO_DEVICE;
    if (write && target->readonly)
        return AETHER_POSIX_READ_ONLY;
    /* Whatever is out is one request, and nothing else can act on the device
     * until it is answered. */
    if (job_state == BLOCK_JOB_OUT)
        return AETHER_BUSY;
    if (job_state == BLOCK_JOB_DONE) {
        if (job.request != cookie) {
            /* The answer belongs to a request that has not come back for it. */
            if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < job_deadline)
                return AETHER_BUSY;
            job_state = BLOCK_JOB_NONE;
        } else if (job.merging) {
            /* What came back was the read half of a read-modify-write: the
             * caller's bytes go over the old ones in the scratch and the whole
             * span goes out again. */
            int copied =
                aether_memory_copy(job.transfer_memory, job.transfer_offset,
                                   memory, job.skip, job.served);
            if (copied != AETHER_OK) {
                job_state = BLOCK_JOB_NONE;
                return copied;
            }
            job.merging = false;
            return submit(AETHER_BLOCK_WRITE);
        } else {
            int status = job.status;
            if (status == AETHER_OK) {
                if (!job.write && !job.direct) {
                    status = aether_memory_copy(
                        memory, job.skip, job.transfer_memory,
                        job.transfer_offset, job.served);
                    if (status != AETHER_OK) {
                        job_state = BLOCK_JOB_NONE;
                        return status;
                    }
                }
                *actual = job.served;
            }
            job_state = BLOCK_JOB_NONE;
            return status;
        }
    }
    /* Nothing has been asked yet: work out what one request can cover of what
     * the caller asked for. */
    uint64_t first = position / BLOCK_SECTOR;
    uint32_t skip = (uint32_t)(position % BLOCK_SECTOR);
    /* Past the end of the device, where there is nothing to read and nowhere to
     * write. */
    uint64_t left = first < target->sectors ? target->sectors - first : 0;
    uint64_t sectors = (skip + count + BLOCK_SECTOR - 1) / BLOCK_SECTOR;
    uint64_t carry = target->max_transfer / BLOCK_SECTOR;
    if (sectors > carry)
        sectors = carry;
    if (sectors > left)
        sectors = left;
    if (sectors == 0) {
        if (!write)
            return AETHER_OK;
        return AETHER_POSIX_IO_ERROR;
    }
    job = (struct block_job){.request = cookie,
                             .write = write,
                             .index = index,
                             .sector = first,
                             .skip = skip,
                             .span = (uint32_t)(sectors * BLOCK_SECTOR)};
    job.served = job.span - skip;
    if (job.served > count)
        job.served = (uint32_t)count;
    job.transfer_memory = transfer_memory;
    job.transfer_offset = transfer_offset;
    /* The blockserver maps transferred memory at page granularity. A complete
     * sector range can use the caller's object directly when its offset is
     * page aligned; partial sectors still need the scratch read-modify-write.
     */
    job.direct = skip == 0 && job.span == job.served &&
                 transfer_offset % AETHER_PAGE_SIZE == 0;
    if (!write) {
        /* A read takes the sectors its range touches and drops the bytes
         * before it; the caller gets `served` of them. */
        return submit(AETHER_BLOCK_READ);
    }
    if (skip == 0 && job.span == job.served) {
        /* Whole sectors, and the caller named all of them: nothing of what
         * the sectors held is kept. A page-aligned handle can go as-is;
         * otherwise copy it into the scratch object without reading first. */
        if (!job.direct) {
            int copied = aether_memory_copy(transfer_memory, transfer_offset,
                                            memory, 0, job.served);
            if (copied != AETHER_OK)
                return copied;
        }
        return submit(AETHER_BLOCK_WRITE);
    }
    /* A write that does not cover whole sectors is read back first, or the ends
     * of its sectors would take whatever happened to lie beside the caller's
     * bytes. */
    job.merging = true;
    return submit(AETHER_BLOCK_READ);
}

bool posix_blockclient_poll(void) {
    ulock_lock(&job_lock);
    bool work = poll_locked();
    ulock_unlock(&job_lock);
    return work;
}

int posix_blockclient_transfer(uint64_t cookie, bool write, uint64_t device,
                               uint64_t position, aether_handle_t caller_memory,
                               uint64_t memory_offset, size_t count,
                               size_t *actual) {
    ulock_lock(&job_lock);
    int result = transfer_locked(cookie, write, device, position, caller_memory,
                                 memory_offset, count, actual);
    ulock_unlock(&job_lock);
    return result;
}
