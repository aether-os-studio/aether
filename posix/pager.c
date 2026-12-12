#include "pager.h"

#include "files.h"
#include "fsclient.h"
#include "sessions.h"
#include "vfs.h"

#include <aether/format.h>
#include <aether/info.h>
#include <aether/string.h>
#include <aether/syscall.h>

/* Leave half the filesystem sessions available to ordinary requests. */
#define PAGER_READS (POSIX_FSCLIENT_SESSIONS / 2U)
#define PAGER_COOKIE(slot) (UINT64_MAX - (slot))

/* The demands that may be in flight. */
#define PAGER_QUEUE 128U
/* Maximum read ahead; isolated faults fetch a small neighboring run. */
#define PAGER_CHUNK AETHER_POSIX_TRANSFER_MAX
/* How many demands one turn answers, so that a machine loading a library does
 * not keep the server from answering the program that is loading it. */
#define PAGER_TURN 32U
#define PAGER_COLLECT_INTERVAL UINT64_C(1000000000)
#define PREFETCH_QUEUE 8U
#define PREFETCH_LIMIT (256U * 1024U * 1024U)
#define PREFETCH_COOKIE PAGER_COOKIE(PAGER_READS)

struct pager_entry {
    struct session_link link;
    bool used;
    uint64_t cookie;
    uint8_t *filled;
    uint64_t next_page;
    size_t read_ahead;
    uint64_t pending_page;
    size_t pending_pages;
    struct posix_description *description;
    bool shareable;
    bool shared_file;
    uint64_t data_generation;
    uint64_t base;
    uint64_t length;
    /* The size of the object these pages are copied into, which is the mapped
     * length and not the file's: a chunk reaches past both. */
    uint64_t size;
    uint32_t protections;
    aether_handle_t memory;
};

/* A demand whose read asked the filesystem client and was not answered yet. */
struct pager_demand {
    uint64_t cookie;
    uint64_t page;
    size_t slot;
};

struct pager_buffer {
    aether_handle_t memory;
    uint64_t address;
    bool busy;
};

static struct session_pool entries = {
    .id_limit = UINT32_MAX,
    .element_size = sizeof(struct pager_entry),
    .chunk = SESSION_CHUNK,
};
static uint32_t generation;
static uint64_t next_collection;
static struct pager_demand waiting[PAGER_QUEUE];
static size_t waiting_count;
static aether_handle_t queue;
static uint64_t queue_mapping;
static aether_handle_t channel;
static struct pager_buffer buffers[PAGER_READS];
static struct ulock start_lock;
static aether_handle_t sync_scratch;
static uint32_t page;

static void map_note(const char *message) {
    (void)aether_log_print(AETHER_LOG_WARN, message, strlen(message));
}

static uint64_t align_down(uint64_t value) {
    return value & ~((uint64_t)page - 1);
}

static uint64_t align_up(uint64_t value) {
    return align_down(value + page - 1);
}

int posix_pager_init(uint32_t page_size) {
    if (page_size == 0 || (page_size & (page_size - 1)) != 0 ||
        page_size > PAGER_CHUNK)
        return AETHER_INVALID;
    page = page_size;
    return AETHER_OK;
}

/* Resident archive views need none of these resources. Publish the queue only
 * after the complete pager is ready, so a failed allocation can be retried. */
static int pager_start(void) {
    if (queue != 0)
        return AETHER_OK;
    int result;
    aether_handle_t pending_queue = 0, pending_channel = 0, pending_scratch = 0;
    uint64_t pending_mapping = 0, pending_address = 0;
    int64_t created = aether_queue_create(PAGER_QUEUE);
    if (created < 0)
        return (int)created;
    pending_queue = (aether_handle_t)created;
    int64_t mapped = aether_queue_map(pending_queue, 0, 0);
    if (mapped < 0) {
        result = (int)mapped;
        goto failed;
    }
    pending_mapping = (uint64_t)mapped;
    int64_t handlers = aether_channel_create(pending_queue);
    if (handlers < 0) {
        result = (int)handlers;
        goto failed;
    }
    pending_channel = (aether_handle_t)handlers;
    int64_t buffer =
        aether_memory_create(PAGER_CHUNK, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (buffer < 0) {
        result = (int)buffer;
        goto failed;
    }
    pending_scratch = (aether_handle_t)buffer;
    int64_t window = aether_map_any(0, pending_scratch, 0, PAGER_CHUNK,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0) {
        result = (int)window;
        goto failed;
    }
    pending_address = (uint64_t)window;
    queue = pending_queue;
    queue_mapping = pending_mapping;
    channel = pending_channel;
    buffers[0].memory = pending_scratch;
    buffers[0].address = pending_address;
    return AETHER_OK;
failed:
    if (pending_scratch != 0)
        (void)aether_destroy_handle(pending_scratch);
    if (pending_channel != 0)
        (void)aether_destroy_handle(pending_channel);
    if (pending_mapping != 0) {
        const struct aether_queue_header *header =
            (const void *)pending_mapping;
        (void)aether_unmap(0, pending_mapping, header->mapping_size);
    }
    (void)aether_destroy_handle(pending_queue);
    return result;
}

static bool page_filled(const struct pager_entry *entry, uint64_t index) {
    return (entry->filled[index / 8] & (1U << (index % 8))) != 0;
}

int posix_pager_written(uint64_t inode, uint64_t offset, aether_handle_t memory,
                        size_t length) {
    uint64_t end = offset + length;
    int result = AETHER_OK;
    ulock_lock(&entries.lock);
    for (struct session_link *link = entries.live; link != NULL;
         link = link->next) {
        struct pager_entry *entry = (void *)link;
        if (!entry->shared_file ||
            entry->description->entry.identifier != inode)
            continue;
        if (end > entry->length)
            entry->length = end;
        uint64_t first = offset > entry->base ? offset : entry->base;
        uint64_t map_end = entry->base + entry->size;
        uint64_t limit = end < map_end ? end : map_end;
        for (uint64_t at = first; at < limit;) {
            uint64_t within = at - entry->base;
            size_t bytes = page - (size_t)(within % page);
            if (bytes > limit - at)
                bytes = (size_t)(limit - at);
            if (page_filled(entry, within / page)) {
                result = aether_memory_copy(memory, at - offset, entry->memory,
                                            within, bytes);
                if (result != AETHER_OK)
                    goto done;
            }
            at += bytes;
        }
    }
done:
    ulock_unlock(&entries.lock);
    return result;
}

/* Grow only across sequential misses. Under pressure leave room for the page
 * tables, COW writes and servers that will complete the outstanding I/O. */
static size_t read_ahead(struct pager_entry *entry, uint64_t index) {
    size_t pages = 4;
    if (entry->read_ahead != 0 && index == entry->next_page)
        pages = entry->read_ahead < PAGER_CHUNK / page ? entry->read_ahead * 2
                                                       : PAGER_CHUNK / page;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) ==
        sizeof(info)) {
        if (info.available_pages < 256 ||
            info.available_pages < info.total_pages / 16)
            pages = 1;
        else if (info.available_pages < 512 && pages > 4)
            pages = 4;
    }
    return pages;
}

/* Fill a consecutive run of missing pages. Never reread an already supplied
 * page: it may contain writes made through a shared mapping. */
static int fill_chunk(struct pager_entry *entry, uint64_t index,
                      const struct pager_buffer *buffer) {
    if (index >= entry->size / page)
        return AETHER_INVALID;
    if (page_filled(entry, index))
        return aether_memory_ready(entry->memory, index, 1);
    if (entry->pending_pages != 0 && entry->pending_page != index)
        return AETHER_BUSY;
    size_t pages = entry->pending_pages;
    if (pages == 0) {
        pages = read_ahead(entry, index);
        uint64_t remaining = entry->size / page - index;
        if (pages > remaining)
            pages = (size_t)remaining;
        for (size_t at = 1; at < pages; ++at) {
            if (page_filled(entry, index + at)) {
                pages = at;
                break;
            }
        }
        /* The filesystem replays asynchronous requests by their arguments.
         * Freeze this run until completion, including across pressure changes.
         */
        entry->pending_page = index;
        entry->pending_pages = pages;
    }
    uint64_t within = index * page;
    uint64_t position = entry->base + within;
    size_t wanted = pages * page;
    if (position >= entry->length)
        wanted = 0;
    else if (wanted > entry->length - position)
        wanted = (size_t)(entry->length - position);
    size_t actual = 0;
    while (actual < wanted) {
        size_t received = 0;
        int result = posix_file_bytes(entry->description, position + actual,
                                      buffer->memory, actual, wanted - actual,
                                      &received);
        if (result != AETHER_OK) {
            if (result != AETHER_BUSY)
                entry->pending_pages = 0;
            return result;
        }
        if (received == 0)
            break;
        if (received > wanted - actual) {
            entry->pending_pages = 0;
            return AETHER_INVALID;
        }
        actual += received;
    }
    /* A short read must not expose scratch bytes left by a previous file. */
    memset((uint8_t *)(uintptr_t)buffer->address + actual, 0,
           pages * page - actual);
    int result = aether_memory_copy(buffer->memory, 0, entry->memory, within,
                                    pages * page);
    entry->pending_pages = 0;
    if (result != AETHER_OK)
        return result;
    for (size_t at = 0; at < pages; ++at)
        entry->filled[(index + at) / 8] |= (uint8_t)(1U << ((index + at) % 8));
    entry->read_ahead = pages;
    entry->next_page = index + pages;
    return aether_memory_ready(entry->memory, index, pages);
}

/* Writeback must not overwrite the destination of an outstanding page read. */
static int sync_buffer(void) {
    if (sync_scratch != 0)
        return AETHER_OK;
    int64_t memory =
        aether_memory_create(PAGER_CHUNK, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    sync_scratch = (aether_handle_t)memory;
    return AETHER_OK;
}

/* Flush a range of a shared file mapping.  The memory object is the pager's
 * source of truth while it is mapped; copy its pages through the kernel into
 * the pager scratch buffer and pass them to the filesystem. */
int posix_pager_sync(struct posix_process *process, uint32_t descriptor,
                     uint64_t offset, uint64_t length) {
    if (length == 0 || offset > UINT64_MAX - length ||
        descriptor >= AETHER_POSIX_FD_LIMIT)
        return AETHER_INVALID;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || !description->file ||
        description->kind == POSIX_DESCRIPTION_MEMFD ||
        description->filesystem == NULL ||
        description->filesystem->write == NULL)
        return AETHER_NOT_SUPPORTED;
    if ((description->status & AETHER_POSIX_WRITE) == 0)
        return AETHER_BAD_HANDLE;
    uint64_t end = offset + length;
    bool found = false;
    int result = AETHER_OK;
    ulock_lock(&entries.lock);
    for (struct session_link *link = entries.live; link != NULL;
         link = link->next) {
        struct pager_entry *entry = (void *)link;
        if (!entry->used ||
            (entry->description != description &&
             !(entry->shared_file && entry->description->entry.identifier ==
                                         description->entry.identifier)))
            continue;
        uint64_t map_end = entry->base + entry->size;
        if (map_end > entry->length)
            map_end = entry->length;
        uint64_t begin = offset > entry->base ? offset : entry->base;
        uint64_t limit = end < map_end ? end : map_end;
        if (begin >= limit)
            continue;
        found = true;
        if ((entry->protections & AETHER_PROT_WRITE) == 0)
            continue;
        for (uint64_t position = begin; position < limit;) {
            uint64_t first = (position - entry->base) / page;
            uint64_t count = page - ((position - entry->base) % page);
            if (count > limit - position)
                count = limit - position;
            /* Absent pages have no writes to persist. Keep replay independent
             * of reads that complete while this request is parked. */
            if (!page_filled(entry, first)) {
                position += count;
                continue;
            }
            while (
                count < limit - position && count < PAGER_CHUNK &&
                page_filled(entry, (position - entry->base + count) / page)) {
                uint64_t more = limit - position - count;
                if (more > page)
                    more = page;
                if (more > PAGER_CHUNK - count)
                    more = PAGER_CHUNK - count;
                count += more;
            }
            result = sync_buffer();
            if (result != AETHER_OK)
                break;
            result = aether_memory_copy(entry->memory, position - entry->base,
                                        sync_scratch, 0, (size_t)count);
            if (result != AETHER_OK)
                break;
            size_t actual = 0;
            result = description->filesystem->write(
                description->filesystem_context, process,
                description->entry.identifier, position, sync_scratch, 0,
                (size_t)count, &actual);
            if (result != AETHER_OK || actual != (size_t)count) {
                if (result == AETHER_OK)
                    result = AETHER_NO_MEMORY;
                break;
            }
            position += count;
        }
        if (result != AETHER_OK)
            break;
    }
    ulock_unlock(&entries.lock);
    if (!found)
        return AETHER_NOT_FOUND;
    if (result != AETHER_OK)
        return result;
    if (description->filesystem->flush != NULL)
        return description->filesystem->flush(description->filesystem_context,
                                              description->entry.identifier);
    return AETHER_OK;
}

static struct pager_entry *find_entry(uint64_t cookie) {
    uint32_t slot = (uint32_t)cookie;
    if (slot == 0)
        return NULL;
    struct pager_entry *entry = session_pool_find_locked(&entries, slot - 1);
    return entry != NULL && entry->used && entry->cookie == cookie ? entry
                                                                   : NULL;
}

static void remember(uint64_t cookie, uint64_t index) {
    waiting[waiting_count++] = (struct pager_demand){
        .cookie = cookie, .page = index, .slot = PAGER_READS};
}

/* Name the demand queue in the wait the server sleeps on. */
void posix_pager_observe(struct aether_queue_wait *wait) {
    if (queue_mapping == 0) {
        *wait = (struct aether_queue_wait){0, 0};
        return;
    }
    const struct aether_queue_header *header =
        (const struct aether_queue_header *)queue_mapping;
    *wait = (struct aether_queue_wait){queue, aether_queue_sequence(header)};
}

static int read_buffer(struct pager_buffer *buffer) {
    if (buffer->memory != 0)
        return AETHER_OK;
    int64_t memory =
        aether_memory_create(PAGER_CHUNK, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int64_t address = aether_map_any(0, (aether_handle_t)memory, 0, PAGER_CHUNK,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle((aether_handle_t)memory);
        return (int)address;
    }
    buffer->memory = (aether_handle_t)memory;
    buffer->address = (uint64_t)address;
    return AETHER_OK;
}

struct prefetch_request {
    struct posix_description *description;
    uint64_t offset, remaining;
};

static struct prefetch_request prefetches[PREFETCH_QUEUE];
static size_t prefetch_count;
static struct pager_buffer prefetch_buffer;
static struct ulock prefetch_lock;

int posix_pager_readahead(struct posix_description *description,
                          uint64_t offset, uint64_t length) {
    if (length == 0 || offset >= description->entry.size ||
        description->filesystem != &posix_fsclient_filesystem)
        return AETHER_OK;
    if (length > description->entry.size - offset)
        length = description->entry.size - offset;
    if (length > PREFETCH_LIMIT)
        length = PREFETCH_LIMIT;
    ulock_lock(&prefetch_lock);
    /* Advice is best effort. A full queue must never delay a foreground call.
     */
    if (prefetch_count < PREFETCH_QUEUE) {
        posix_description_hold(description);
        prefetches[prefetch_count++] = (struct prefetch_request){
            .description = description, .offset = offset, .remaining = length};
    }
    ulock_unlock(&prefetch_lock);
    return AETHER_OK;
}

static bool prefetch_serve(void) {
    ulock_lock(&prefetch_lock);
    if (prefetch_count == 0) {
        ulock_unlock(&prefetch_lock);
        return false;
    }
    struct prefetch_request *request = &prefetches[0];
    int result = AETHER_CLOSED;
    size_t actual = 0;
    size_t length = request->remaining < PAGER_CHUNK
                        ? (size_t)request->remaining
                        : PAGER_CHUNK;
    if (!posix_fsclient_frozen()) {
        result = read_buffer(&prefetch_buffer);
        if (result == AETHER_OK)
            result = posix_fsclient_begin(PREFETCH_COOKIE);
        if (result == AETHER_OK)
            result =
                posix_file_bytes(request->description, request->offset,
                                 prefetch_buffer.memory, 0, length, &actual);
    }
    if (result == AETHER_BUSY) {
        ulock_unlock(&prefetch_lock);
        return false;
    }
    posix_fsclient_release(PREFETCH_COOKIE);
    if (result == AETHER_OK && actual != 0 && actual <= length) {
        request->offset += actual;
        request->remaining -= actual;
    } else {
        request->remaining = 0;
    }
    if (request->remaining == 0) {
        posix_description_put(request->description);
        for (size_t index = 1; index < prefetch_count; ++index)
            prefetches[index - 1] = prefetches[index];
        --prefetch_count;
    }
    ulock_unlock(&prefetch_lock);
    return true;
}

static void forget(size_t index) {
    size_t slot = waiting[index].slot;
    if (slot < PAGER_READS) {
        posix_fsclient_release(PAGER_COOKIE(slot));
        buffers[slot].busy = false;
    }
    for (size_t at = index + 1; at < waiting_count; ++at)
        waiting[at - 1] = waiting[at];
    --waiting_count;
}

bool posix_pager_serve(void) {
    if (queue_mapping == 0)
        return prefetch_serve();
    bool work = false;
    for (size_t served = 0; served < PAGER_TURN && waiting_count < PAGER_QUEUE;
         ++served) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        int result = aether_queue_receive(
            queue, (const struct aether_queue_header *)queue_mapping,
            &completion, &capability);
        if (result != AETHER_OK)
            break;
        work = true;
        ulock_lock(&entries.lock);
        bool valid = find_entry(completion.cookie) != NULL;
        ulock_unlock(&entries.lock);
        if (valid)
            remember(completion.cookie, completion.offset);
    }
    size_t served = 0;
    for (size_t index = 0; index < waiting_count && served < PAGER_TURN;) {
        struct pager_demand *demand = &waiting[index];
        bool ordered = true;
        for (size_t before = 0; before < index; ++before)
            if (waiting[before].cookie == demand->cookie)
                ordered = false;
        if (!ordered) {
            ++index;
            continue;
        }
        ulock_lock(&entries.lock);
        struct pager_entry *entry = find_entry(demand->cookie);
        if (entry == NULL) {
            ulock_unlock(&entries.lock);
            forget(index);
            work = true;
            continue;
        }
        if (demand->slot == PAGER_READS) {
            for (size_t slot = 0; slot < PAGER_READS; ++slot) {
                if (buffers[slot].busy ||
                    read_buffer(&buffers[slot]) != AETHER_OK)
                    continue;
                buffers[slot].busy = true;
                demand->slot = slot;
                break;
            }
        }
        int result = AETHER_BUSY;
        /* Complete a shared page read before writes can update its inode. */
        uint64_t inode =
            entry->shared_file ? entry->description->entry.identifier : 0;
        if (demand->slot < PAGER_READS &&
            posix_fsclient_begin_file(PAGER_COOKIE(demand->slot), inode,
                                      false) == AETHER_OK)
            result = fill_chunk(entry, demand->page, &buffers[demand->slot]);
        ulock_unlock(&entries.lock);
        if (result == AETHER_BUSY) {
            ++index;
            continue;
        }
        forget(index);
        ++served;
        work = true;
    }
    return prefetch_serve() || work;
}

void posix_pager_collect(uint64_t now) {
    if (now < next_collection)
        return;
    next_collection = now + PAGER_COLLECT_INTERVAL;
    ulock_lock(&entries.lock);
    struct session_link *link = entries.live;
    while (link != NULL) {
        struct pager_entry *entry = (void *)link;
        link = link->next;
        if (aether_memory_busy(entry->memory) != 0)
            continue;
        (void)aether_destroy_handle(entry->memory);
        posix_description_put(entry->description);
        ufree(entry->filled);
        session_pool_release_locked(&entries, entry);
    }
    ulock_unlock(&entries.lock);
}

static void map_response(struct posix_process *process, aether_handle_t memory,
                         size_t size, uint32_t rights) {
    process->request->response.memory = memory;
    process->request->response.offset = 0;
    process->request->response.length = size;
    process->request->response.rights = rights;
    process->request->response_owned = memory;
}

static uint32_t map_rights(uint32_t protections) {
    return AETHER_RIGHT_MAP | AETHER_RIGHT_READ |
           ((protections & AETHER_PROT_WRITE) != 0 ? AETHER_RIGHT_WRITE : 0) |
           ((protections & AETHER_PROT_EXECUTE) != 0 ? AETHER_RIGHT_EXECUTE
                                                     : 0);
}

/* Keep a reference in the pending reply until its transfer completes. The
 * collector holds this same lock while testing whether an object is unused. */
static int reply_with_pager(struct posix_process *process,
                            const struct pager_entry *entry) {
    uint32_t rights = map_rights(entry->protections);
    int64_t handle = aether_duplicate_handle(entry->memory, 0,
                                             rights | AETHER_RIGHT_TRANSFER);
    if (handle < 0)
        return (int)handle;
    map_response(process, (aether_handle_t)handle, entry->size, rights);
    return AETHER_OK;
}

int posix_map_file(struct posix_process *process,
                   struct aether_posix_control *control) {
    uint64_t *arguments = control->arguments;
    uint64_t descriptor = arguments[AETHER_POSIX_MAP_FILE_DESCRIPTOR];
    uint64_t offset = arguments[AETHER_POSIX_MAP_FILE_OFFSET];
    uint64_t length = arguments[AETHER_POSIX_MAP_FILE_LENGTH];
    uint64_t flags = arguments[AETHER_POSIX_MAP_FILE_FLAGS];
    uint32_t protections =
        (uint32_t)arguments[AETHER_POSIX_MAP_FILE_PROTECTIONS];
    if (descriptor >= AETHER_POSIX_FD_LIMIT || length == 0 ||
        (flags & ~(uint64_t)AETHER_POSIX_MAP_FILE_SHARED) != 0 ||
        length > SIZE_MAX - (page - 1) ||
        (offset & ((uint64_t)page - 1)) != 0 || offset > UINT64_MAX - length) {
        map_note("posix map_file: invalid arguments\n");
        return AETHER_INVALID;
    }
    const uint32_t valid =
        AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE;
    if (protections == 0 || (protections & ~valid) != 0 ||
        (protections & AETHER_PROT_READ) == 0 ||
        (protections & (AETHER_PROT_WRITE | AETHER_PROT_EXECUTE)) ==
            (AETHER_PROT_WRITE | AETHER_PROT_EXECUTE)) {
        map_note("posix map_file: invalid protections\n");
        return AETHER_INVALID;
    }
    struct posix_description *description =
        process->descriptors[descriptor].description;
    /* Memory-backed files and devices use their own mapping paths. */
    if (description == NULL || !description->file ||
        description->kind == POSIX_DESCRIPTION_MEMFD ||
        description->pipe != NULL || description->entry.device != 0)
        return AETHER_NOT_SUPPORTED;
    if ((protections & AETHER_PROT_EXECUTE) != 0 &&
        (posix_vfs_held_mount_flags(description->filesystem_hold) &
         AETHER_POSIX_MOUNT_NOEXEC) != 0)
        return AETHER_POSIX_ACCESS;
    bool shared = (flags & AETHER_POSIX_MAP_FILE_SHARED) != 0;
    if (shared && ((description->status & AETHER_POSIX_READ) == 0 ||
                   ((protections & AETHER_PROT_WRITE) != 0 &&
                    (description->status & AETHER_POSIX_WRITE) == 0)))
        return AETHER_POSIX_ACCESS;
    bool shared_file = shared &&
                       description->filesystem == &posix_fsclient_filesystem &&
                       (description->entry.mode & 0170000U) == 0100000U;
    size_t size = (size_t)align_up(length);
    if (description->initramfs && offset < description->entry.size) {
        size_t remaining = (size_t)(description->entry.size - offset);
        size_t bytes = length < remaining ? (size_t)length : remaining;
        int64_t view = posix_vfs_image_view(description->entry.data + offset,
                                            bytes, size, 0, protections);
        if (view >= 0) {
            map_response(process, (aether_handle_t)view, size,
                         map_rights(protections));
            return AETHER_OK;
        }
        if (view != AETHER_NOT_SUPPORTED)
            return (int)view;
    }
    ulock_lock(&start_lock);
    int started = pager_start();
    ulock_unlock(&start_lock);
    if (started != AETHER_OK)
        return started;
    ulock_lock(&entries.lock);
    uint64_t data_generation = 0;
    bool shareable = shared_file ||
                     ((protections & AETHER_PROT_WRITE) == 0 &&
                      (description->initramfs ||
                       (description->filesystem == &posix_fsclient_filesystem &&
                        posix_fsclient_data_generation(&data_generation))));
    if (shareable) {
        for (struct session_link *link = entries.live; link != NULL;
             link = link->next) {
            struct pager_entry *entry = (void *)link;
            const struct posix_description *source = entry->description;
            if (!entry->shareable || entry->shared_file != shared_file ||
                source->initramfs != description->initramfs ||
                (!shared_file && (entry->data_generation != data_generation ||
                                  entry->length != description->entry.size)) ||
                entry->base != offset || entry->size != size ||
                entry->protections != protections)
                continue;
            bool same_file =
                description->initramfs
                    ? source->entry.data == description->entry.data
                    : source->entry.identifier == description->entry.identifier;
            if (!same_file)
                continue;
            int result = reply_with_pager(process, entry);
            ulock_unlock(&entries.lock);
            return result;
        }
    }
    int64_t object = aether_memory_create(size, protections);
    if (object < 0) {
        ulock_unlock(&entries.lock);
        struct aether_kernel_info info = {0};
        (void)aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info));
        char message[192];
        usnprintf(message, sizeof(message),
                  "posix map_file: memory create failed (%s, pid %u, size %zu, "
                  "protections %#x, status %d, free pages %llu)\n",
                  process->comm, process->pid, size, protections, (int)object,
                  (unsigned long long)info.available_pages);
        map_note(message);
        return (int)object;
    }
    size_t pages = size / page;
    uint8_t *filled = ucalloc((pages + 7) / 8, 1);
    if (filled == NULL) {
        ulock_unlock(&entries.lock);
        map_note("posix map_file: pager allocation failed\n");
        (void)aether_destroy_handle((aether_handle_t)object);
        return AETHER_NO_MEMORY;
    }
    size_t slot;
    struct pager_entry *entry = session_pool_acquire_locked(&entries, &slot);
    if (entry == NULL) {
        map_note("posix map_file: pager entry unavailable\n");
        ulock_unlock(&entries.lock);
        ufree(filled);
        (void)aether_destroy_handle((aether_handle_t)object);
        return AETHER_NOT_SUPPORTED;
    }
    if (++generation == 0)
        ++generation;
    uint64_t cookie = ((uint64_t)generation << 32) | (slot + 1);
    *entry = (struct pager_entry){.link = entry->link,
                                  .used = true,
                                  .cookie = cookie,
                                  .filled = filled,
                                  .description = description,
                                  .shareable = shareable,
                                  .shared_file = shared_file,
                                  .data_generation = data_generation,
                                  .base = offset,
                                  .length = description->entry.size,
                                  .size = size,
                                  .protections = protections,
                                  .memory = (aether_handle_t)object};
    int result = aether_memory_pager((aether_handle_t)object, channel, cookie);
    if (result == AETHER_OK)
        result = reply_with_pager(process, entry);
    if (result != AETHER_OK) {
        ufree(filled);
        session_pool_release_locked(&entries, entry);
        (void)aether_destroy_handle((aether_handle_t)object);
    } else
        posix_description_hold(description);
    ulock_unlock(&entries.lock);
    return result;
}
