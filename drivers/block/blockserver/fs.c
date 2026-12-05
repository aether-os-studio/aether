#include "fs.h"
#include <blockfs.h>
#include <aether/ambus.h>
#include <aether/block.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct fs_session;

struct filesystem {
    struct filesystem *next;
    struct block_device *block;
    struct blockfs fs;
    struct blockfs_request mount;
    aether_handle_t bus;
    aether_handle_t queue;
    aether_handle_t channel;
    uintptr_t mapping;
    unsigned int index;
    bool mounted;
    bool registration_sent;
    bool registered;
    bool alias_sent;
    char name[AMBUS_NAME_SIZE], alias[AMBUS_NAME_SIZE];
    int64_t deadline;
    struct fs_session *mutator;
    uint32_t page_size;
};

struct fs_session {
    struct fs_session *next;
    struct filesystem *filesystem;
    struct blockfs_request request;
    aether_handle_t queue;
    aether_handle_t channel;
    aether_handle_t reply;
    aether_handle_t memory;
    uintptr_t queue_mapping;
    uintptr_t mapping;
    uintptr_t buffer;
    size_t buffer_size;
    bool responding;
    bool closing;
    bool waiting;
    int64_t deadline;
    int64_t probe_at;
    struct aether_fs_control control;
    struct aether_message response;
};

static struct filesystem *filesystems;
static struct fs_session *sessions;

static int read_disk(void *disk, uint64_t sector, uint32_t length,
                     void *context, blockfs_io_done complete) {
    return block_device_submit(disk, BLOCK_DEVICE_READ, sector, NULL, length,
                               context, complete);
}

static int write_disk(void *disk, uint64_t sector, uint32_t length,
                      const void *data, void *context,
                      blockfs_io_done complete) {
    return block_device_submit(disk, BLOCK_DEVICE_WRITE, sector, data, length,
                               context, complete);
}

static int flush_disk(void *disk, void *context, blockfs_io_done complete) {
    return block_device_submit(disk, BLOCK_DEVICE_FLUSH, 0, NULL, 0, context,
                               complete);
}

static bool mutating(uint32_t operation) {
    return operation >= AETHER_FS_CREATE && operation <= AETHER_FS_FLUSH;
}

static bool bufferless(uint32_t operation) {
    return operation == AETHER_FS_TRUNCATE || operation == AETHER_FS_CHMOD ||
           operation == AETHER_FS_FLUSH || operation == AETHER_FS_CHOWN;
}

static void mounted(void *context, int result, uint32_t length) {
    (void)length;
    struct filesystem *filesystem = context;
    filesystem->mounted = result == AETHER_OK;
    filesystem->deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
}

int blockserver_fs_attach(struct block_device *block, aether_handle_t bus,
                          unsigned int index, uint32_t page_size) {
    if (page_size == 0 || (page_size & (page_size - 1U)) != 0)
        return AETHER_INVALID;
    struct filesystem *filesystem = ucalloc(1, sizeof(*filesystem));
    if (filesystem == NULL)
        return AETHER_NO_MEMORY;
    filesystem->block = block;
    aether_block_name(filesystem->name, "fs", block->info.identifier,
                      block->info.stable);
    filesystem->index = index;
    filesystem->bus = bus;
    filesystem->page_size = page_size;
    /* A read-only device still mounts; it simply refuses every mutation. */
    int result = blockfs_mount(&filesystem->fs, &filesystem->mount, read_disk,
                               block->info.readonly ? NULL : write_disk,
                               block->info.flush ? flush_disk : NULL, block,
                               block->info.sectors, mounted, filesystem);
    if (result != AETHER_OK) {
        ufree(filesystem);
        return result;
    }
    filesystem->next = filesystems;
    filesystems = filesystem;
    return AETHER_OK;
}

static void release_memory(struct fs_session *session) {
    if (session->buffer_size != 0)
        (void)aether_unmap(0, session->mapping, session->buffer_size);
    if (session->memory != 0)
        (void)aether_destroy_handle(session->memory);
    session->buffer_size = 0;
    session->mapping = 0;
    session->buffer = 0;
    session->memory = 0;
}

static void close_session(struct fs_session *session) {
    if (session->filesystem->mutator == session)
        session->filesystem->mutator = NULL;
    release_memory(session);
    if (session->queue_mapping != 0) {
        const struct aether_queue_header *header =
            (void *)session->queue_mapping;
        (void)aether_unmap(0, session->queue_mapping, header->mapping_size);
    }
    if (session->queue != 0)
        (void)aether_destroy_handle(session->queue);
    if (session->channel != 0) {
        (void)aether_channel_close(session->channel);
        (void)aether_destroy_handle(session->channel);
    }
    if (session->reply != 0)
        (void)aether_destroy_handle(session->reply);
    *session = (struct fs_session){.next = session->next};
}

static void responded(void *context, int result, uint32_t length) {
    struct fs_session *session = context;
    if (session->filesystem->mutator == session)
        session->filesystem->mutator = NULL;
    release_memory(session);
    session->control.version = AETHER_FS_VERSION;
    /* What the answer must not carry back is what the request was made of: a
     * creation's mode and owner are the caller's, and a client reading them out
     * of an answer would be reading its own request. */
    session->control.mode = 0;
    session->control.uid = 0;
    session->control.gid = 0;
    session->control.status = result;
    session->control.length = length;
    session->control.flags = session->filesystem->fs.write == NULL
                                 ? AETHER_FS_READONLY
                                 : AETHER_FS_WRITABLE;
    memcpy(session->response.control, &session->control,
           sizeof(session->control));
    session->response.control_length = sizeof(session->control);
    session->responding = true;
    session->deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
}

static int connect(struct filesystem *filesystem, aether_handle_t reply,
                   uint64_t cookie) {
    struct fs_session *session = ucalloc(1, sizeof(*session));
    if (session == NULL)
        return AETHER_NO_MEMORY;
    session->next = sessions;
    sessions = session;
    session->filesystem = filesystem;
    session->reply = reply;
    session->control =
        (struct aether_fs_control){.version = AETHER_FS_VERSION,
                                   .operation = AETHER_FS_CONNECT,
                                   .inode = 2};
    session->response.cookie = cookie;
    int64_t handle = aether_queue_create(16);
    int result = handle < 0 ? (int)handle : AETHER_OK;
    if (result == AETHER_OK) {
        session->queue = (uint64_t)handle;
        int64_t address = aether_queue_map(session->queue, 0, 0);
        result = address < 0 ? (int)address : AETHER_OK;
        if (result == AETHER_OK)
            session->queue_mapping = (uintptr_t)address;
    }
    if (result == AETHER_OK) {
        handle = aether_channel_create(session->queue);
        result = handle < 0 ? (int)handle : AETHER_OK;
        if (result == AETHER_OK) {
            session->channel = (uint64_t)handle;
            session->response.capability = (uint64_t)handle;
            session->response.rights = AMBUS_CHANNEL_RIGHTS;
        }
    }
    session->closing = result != AETHER_OK;
    responded(session, result, 0);
    return AETHER_OK;
}

static int poll_filesystem(struct filesystem *filesystem) {
    if (!filesystem->mounted)
        return AETHER_OK;
    if (filesystem->queue == 0) {
        int64_t handle = aether_queue_create(32);
        if (handle < 0)
            return (int)handle;
        filesystem->queue = (uint64_t)handle;
        int64_t endpoint = aether_queue_map(filesystem->queue, 0, 0);
        if (endpoint < 0)
            return (int)endpoint;
        filesystem->mapping = (uintptr_t)endpoint;
        handle = aether_channel_create(filesystem->queue);
        if (handle < 0)
            return (int)handle;
        filesystem->channel = (uint64_t)handle;
    }
    if (!filesystem->registration_sent) {
        memcpy(filesystem->alias, "fs/", 3);
        char *name = filesystem->alias;
        char digits[10];
        unsigned int value = filesystem->index;
        size_t count = 0, at = 3;
        do {
            digits[count++] = (char)('0' + value % 10U);
            value /= 10U;
        } while (value != 0);
        while (count != 0)
            name[at++] = digits[--count];
        name[at] = 0;
        int result = ambus_register(filesystem->bus, filesystem->channel,
                                    filesystem->name, filesystem->index + 1U);
        if (result == AETHER_BUSY &&
            aether_clock(AETHER_CLOCK_MONOTONIC) < filesystem->deadline)
            return AETHER_OK;
        if (result != AETHER_OK)
            return result;
        filesystem->registration_sent = true;
    }
    if (filesystem->registered && !filesystem->alias_sent) {
        int result = ambus_register(filesystem->bus, filesystem->channel,
                                    filesystem->alias, 0);
        if (result != AETHER_OK && result != AETHER_BUSY)
            return result;
        filesystem->alias_sent = result == AETHER_OK;
    }
    struct aether_completion completion;
    aether_handle_t capability;
    int result =
        aether_queue_receive(filesystem->queue, (void *)filesystem->mapping,
                             &completion, &capability);
    if (result == AETHER_BUSY)
        return AETHER_OK;
    if (result != AETHER_OK)
        return result;
    struct ambus_control bus;
    if (capability == 0 && ambus_decode(&completion, &bus) == AETHER_OK) {
        if (!filesystem->registered && bus.operation == AMBUS_REGISTER &&
            completion.cookie == filesystem->index + 1U) {
            if (bus.status != AETHER_OK)
                return bus.status;
            filesystem->registered = true;
        }
        return AETHER_OK;
    }
    struct aether_fs_control control;
    result = aether_fs_decode(&completion, &control);
    if (completion.flags == AETHER_COMPLETION_CHANNEL) {
        if (result == AETHER_OK && control.operation == AETHER_FS_CONNECT &&
            control.status == 0 && control.flags == 0 && control.inode == 0 &&
            control.offset == 0 && control.length == 0) {
            result = connect(filesystem, capability, completion.cookie);
            if (result == AETHER_OK)
                return AETHER_OK;
        } else {
            result = AETHER_INVALID;
        }
        struct aether_fs_control error = {.version = AETHER_FS_VERSION,
                                          .operation = AETHER_FS_CONNECT,
                                          .status = result};
        struct aether_message response = {.cookie = completion.cookie,
                                          .control_length = sizeof(error)};
        memcpy(response.control, &error, sizeof(error));
        (void)aether_channel_send(capability, &response);
    }
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    return AETHER_OK;
}

static void poll_session(struct fs_session *session, int64_t now) {
    if (session->request.busy)
        return;
    if (session->responding) {
        int result = aether_channel_send(session->reply, &session->response);
        if (result == AETHER_BUSY &&
            aether_clock(AETHER_CLOCK_MONOTONIC) < session->deadline)
            return;
        if (result != AETHER_OK || session->closing) {
            close_session(session);
            return;
        }
        /* The deadline was put there by `responded` for the send above, and the
         * next answer puts another one there. */
        session->responding = false;
        session->response = (struct aether_message){0};
    }
    struct aether_fs_control *control = &session->control;
    int result = AETHER_OK;
    if (!session->waiting) {
        struct aether_completion completion;
        aether_handle_t memory;
        result =
            aether_queue_receive(session->queue, (void *)session->queue_mapping,
                                 &completion, &memory);
        if (result != AETHER_OK) {
            /* A session with nothing to do is a session whose client is there:
             * an idle machine asks its filesystem nothing, and a server that
             * gave up on it would be taking a live client's filesystem away. */
            if (result != AETHER_BUSY) {
                close_session(session);
            } else if (now >= session->probe_at) {
                session->probe_at = now + INT64_C(1000000000);
                if (aether_channel_status(session->reply) != AETHER_OK)
                    close_session(session);
            }
            return;
        }
        session->memory = memory;
        session->response.cookie = completion.cookie;
        session->control =
            (struct aether_fs_control){.version = AETHER_FS_VERSION};
        result = aether_fs_decode(&completion, &session->control);
        /* What a creation is made of is checked here rather than only where it
         * is used, because the two are not the same check: the fields are 64
         * bits on the wire and 32 in the filesystem, and narrowing one that
         * does not fit would turn a request naming an identity no process has
         * into a request naming a different one. */
        if (result == AETHER_OK &&
            (control->status != 0 ||
             (control->flags & ~AETHER_FS_WRITABLE) != 0 ||
             control->mode > UINT32_MAX || control->uid > UINT32_MAX ||
             control->gid > UINT32_MAX))
            result = AETHER_INVALID;
        if (result == AETHER_OK && control->operation == AETHER_FS_CLOSE) {
            if (memory != 0 || control->length != 0 || control->offset != 0 ||
                control->inode != 0)
                result = AETHER_INVALID;
            else
                session->closing = true;
            responded(session, result, 0);
            return;
        }
        if (result == AETHER_OK) {
            bool plain = bufferless(control->operation);
            if (control->length > AETHER_FS_MAX_TRANSFER ||
                (plain && (memory != 0 || completion.flags != 0 ||
                           control->length != 0 || completion.offset != 0)) ||
                (!plain && (completion.flags != AETHER_COMPLETION_MEMORY ||
                            completion.length != control->length ||
                            control->length == 0)))
                result = AETHER_INVALID;
        }
        if (result == AETHER_OK && !bufferless(control->operation)) {
            size_t page = session->filesystem->page_size;
            size_t within = (size_t)(completion.offset % page);
            size_t size =
                (within + (size_t)control->length + page - 1) & ~(page - 1);
            uint64_t offset = completion.offset - within;
            int64_t buffer = aether_map_any(
                0, memory, (size_t)offset, size,
                AETHER_PROT_READ |
                    (control->operation == AETHER_FS_WRITE ||
                             control->operation == AETHER_FS_UNLINK ||
                             control->operation == AETHER_FS_RENAME ||
                             control->operation == AETHER_FS_UTIMENS
                         ? 0U
                         : AETHER_PROT_WRITE));
            result = buffer < 0 ? (int)buffer : AETHER_OK;
            if (result == AETHER_OK) {
                session->mapping = (uintptr_t)buffer;
                session->buffer = session->mapping + within;
                session->buffer_size = size;
            }
        }
        if (result != AETHER_OK) {
            responded(session, result, 0);
            return;
        }
        session->waiting = true;
    }
    /* Another session is mid-mutation: leave this one staged and try again on
       the next poll. */
    if (mutating(control->operation) && session->filesystem->mutator != NULL &&
        session->filesystem->mutator != session)
        return;
    result = blockfs_start(
        &session->filesystem->fs, &session->request, control->operation,
        control->inode, control->offset, (uint32_t)control->mode,
        (uint32_t)control->uid, (uint32_t)control->gid,
        bufferless(control->operation) ? NULL : (void *)session->buffer,
        (uint32_t)control->length, responded, session);
    session->waiting = false;
    if (result == AETHER_OK) {
        if (mutating(control->operation))
            session->filesystem->mutator = session;
        return;
    }
    responded(session, result, 0);
}

size_t blockserver_fs_waits(struct aether_queue_wait *waits, size_t limit) {
    size_t count = 0;
    for (struct filesystem *filesystem = filesystems; filesystem != NULL;
         filesystem = filesystem->next) {
        if (filesystem->queue == 0 || filesystem->mapping == 0)
            continue;
        if (count == limit)
            return count;
        const struct aether_queue_header *header = (void *)filesystem->mapping;
        waits[count++] = (struct aether_queue_wait){
            filesystem->queue, aether_queue_sequence(header)};
    }
    for (struct fs_session *session = sessions; session != NULL;
         session = session->next) {
        if (session->queue == 0 || session->queue_mapping == 0)
            continue;
        if (count == limit)
            return count;
        const struct aether_queue_header *header =
            (void *)session->queue_mapping;
        waits[count++] = (struct aether_queue_wait){
            session->queue, aether_queue_sequence(header)};
    }
    return count;
}

bool blockserver_fs_listens(aether_handle_t queue) {
    for (struct filesystem *filesystem = filesystems; filesystem != NULL;
         filesystem = filesystem->next)
        if (filesystem->queue == queue && filesystem->mapping != 0)
            return true;
    for (struct fs_session *session = sessions; session != NULL;
         session = session->next)
        if (session->queue == queue && session->queue_mapping != 0)
            return true;
    return false;
}

int blockserver_fs_poll(void) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    for (struct filesystem *filesystem = filesystems; filesystem != NULL;
         filesystem = filesystem->next) {
        int result = poll_filesystem(filesystem);
        if (result != AETHER_OK)
            return result;
    }
    for (struct fs_session *session = sessions; session != NULL;
         session = session->next) {
        if (session->filesystem != NULL)
            poll_session(session, now);
    }
    for (struct fs_session **link = &sessions; *link != NULL;) {
        struct fs_session *session = *link;
        if (session->filesystem == NULL) {
            *link = session->next;
            ufree(session);
        } else {
            link = &session->next;
        }
    }
    return AETHER_OK;
}

void blockserver_fs_detach(struct block_device *block) {
    for (struct filesystem **link = &filesystems; *link != NULL;) {
        struct filesystem *filesystem = *link;
        if (filesystem->block != block) {
            link = &filesystem->next;
            continue;
        }
        for (struct fs_session *session = sessions; session != NULL;
             session = session->next)
            if (session->filesystem == filesystem)
                close_session(session);
        if (filesystem->channel != 0) {
            if (filesystem->registration_sent)
                (void)ambus_unregister(filesystem->bus, filesystem->channel,
                                       filesystem->name, 0);
            if (filesystem->alias_sent)
                (void)ambus_unregister(filesystem->bus, filesystem->channel,
                                       filesystem->alias, 0);
            (void)aether_channel_close(filesystem->channel);
            (void)aether_destroy_handle(filesystem->channel);
        }
        if (filesystem->mapping != 0) {
            const struct aether_queue_header *header =
                (void *)filesystem->mapping;
            (void)aether_unmap(0, filesystem->mapping, header->mapping_size);
        }
        if (filesystem->queue != 0)
            (void)aether_destroy_handle(filesystem->queue);
        *link = filesystem->next;
        ufree(filesystem);
    }
}
