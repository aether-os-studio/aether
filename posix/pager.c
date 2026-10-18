#include "pager.h"

#include "files.h"
#include "fsclient.h"
#include "sessions.h"
#include "vfs.h"

#include <aether/info.h>
#include <aether/string.h>
#include <aether/syscall.h>

/* What the pager's own hold on the filesystem client is called. */
#define PAGER_COOKIE UINT64_C(1)

/* The demands that may be in flight. */
#define PAGER_QUEUE 128U
/* Maximum read ahead; random access starts with one page. */
#define PAGER_CHUNK AETHER_POSIX_TRANSFER_MAX
/* How many demands one turn answers, so that a machine loading a library does
 * not keep the server from answering the program that is loading it. */
#define PAGER_TURN 32U

struct pager_owner {
    struct pager_owner *next;
    struct posix_process *process;
};

struct pager_entry {
    struct session_link link;
    bool used;
    uint64_t cookie;
    uint8_t *filled;
    uint64_t next_page;
    size_t read_ahead;
    uint64_t pending_page;
    size_t pending_pages;
    struct pager_owner *owners;
    struct posix_description *description;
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
};

static struct session_pool entries = {
    .id_limit = UINT32_MAX,
    .element_size = sizeof(struct pager_entry),
    .chunk = SESSION_CHUNK,
};
static uint32_t generation;
static struct pager_demand waiting[PAGER_QUEUE];
static size_t waiting_count;
static aether_handle_t queue;
static uint64_t queue_mapping;
static aether_handle_t channel;
static aether_handle_t scratch;
static uint64_t scratch_address;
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
    scratch = pending_scratch;
    scratch_address = pending_address;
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

/* Grow only across sequential misses. Under pressure leave room for the page
 * tables, COW writes and servers that will complete the outstanding I/O. */
static size_t read_ahead(struct pager_entry *entry, uint64_t index) {
    size_t pages = 1;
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
static int fill_chunk(struct pager_entry *entry, uint64_t index) {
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
        int result =
            posix_file_bytes(entry->description, position + actual,
                             (uint8_t *)(uintptr_t)scratch_address + actual,
                             wanted - actual, &received);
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
    memset((uint8_t *)(uintptr_t)scratch_address + actual, 0,
           pages * page - actual);
    int result =
        aether_memory_copy(scratch, 0, entry->memory, within, pages * page);
    if (result != AETHER_OK)
        return result;
    for (size_t at = 0; at < pages; ++at)
        entry->filled[(index + at) / 8] |= (uint8_t)(1U << ((index + at) % 8));
    entry->pending_pages = 0;
    entry->read_ahead = pages;
    entry->next_page = index + pages;
    return aether_memory_ready(entry->memory, index, pages);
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
        if (!entry->used || entry->description != description)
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
            result = aether_memory_copy(entry->memory, position - entry->base,
                                        scratch, 0, (size_t)count);
            if (result != AETHER_OK)
                break;
            size_t actual = 0;
            result = description->filesystem->write(
                description->filesystem_context, description->entry.identifier,
                position, (const uint8_t *)(uintptr_t)scratch_address,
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
    if (waiting_count == PAGER_QUEUE)
        return;
    waiting[waiting_count++] = (struct pager_demand){cookie, index};
}

/* Name the demand queue in the wait the server sleeps on. */
void posix_pager_observe(struct aether_queue_wait *wait) {
    if (queue_mapping == 0) {
        *wait = (struct aether_queue_wait){0, 0};
        return;
    }
    const struct aether_queue_header *header =
        (const struct aether_queue_header *)queue_mapping;
    const struct aether_queue_consumer *consumer =
        (const void *)((const uint8_t *)queue_mapping +
                       header->consumer_offset);
    *wait = (struct aether_queue_wait){
        queue, atomic_load_explicit(&consumer->head, memory_order_acquire)};
}

/* Take the demand at the front out of the queue, keeping the order of the ones
 * behind it: the client's calls are answered in the order they were made, and a
 * demand that moved would be answered the call that asked for another page. */
static void forget_first(void) {
    for (size_t at = 1; at < waiting_count; ++at)
        waiting[at - 1] = waiting[at];
    --waiting_count;
}

bool posix_pager_serve(void) {
    if (queue_mapping == 0)
        return false;
    bool work = false;
    for (size_t served = 0; served < PAGER_TURN; ++served) {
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
        if (!valid)
            continue;
        remember(completion.cookie, completion.offset);
    }
    if (waiting_count == 0) {
        /* Nothing of the client's is owed and nothing is left to hold it for:
         * a hold kept with no demand behind it is every request refused. */
        posix_fsclient_release(PAGER_COOKIE);
        return work;
    }
    /* One demand per hold, and the hold kept across the turns its read takes.
     */
    while (waiting_count != 0) {
        if (posix_fsclient_begin(PAGER_COOKIE) != AETHER_OK)
            break;
        ulock_lock(&entries.lock);
        struct pager_entry *entry = find_entry(waiting[0].cookie);
        if (entry == NULL) {
            ulock_unlock(&entries.lock);
            forget_first();
            posix_fsclient_release(PAGER_COOKIE);
            continue;
        }
        int result = fill_chunk(entry, waiting[0].page);
        ulock_unlock(&entries.lock);
        if (result == AETHER_BUSY)
            break;
        forget_first();
        posix_fsclient_release(PAGER_COOKIE);
        work = true;
    }
    return work;
}

static void map_response(struct posix_process *process,
                         const struct pager_entry *entry) {
    process->request->response.memory = entry->memory;
    process->request->response.offset = 0;
    process->request->response.length = entry->size;
    process->request->response.rights =
        AETHER_RIGHT_MAP | AETHER_RIGHT_READ |
        ((entry->protections & AETHER_PROT_WRITE) != 0 ? AETHER_RIGHT_WRITE
                                                       : 0) |
        ((entry->protections & AETHER_PROT_EXECUTE) != 0 ? AETHER_RIGHT_EXECUTE
                                                         : 0);
}

int posix_map_file(struct posix_process *process,
                   struct aether_posix_control *control) {
    uint64_t *arguments = control->arguments;
    uint64_t descriptor = arguments[AETHER_POSIX_MAP_FILE_DESCRIPTOR];
    uint64_t offset = arguments[AETHER_POSIX_MAP_FILE_OFFSET];
    uint64_t length = arguments[AETHER_POSIX_MAP_FILE_LENGTH];
    uint32_t protections =
        (uint32_t)arguments[AETHER_POSIX_MAP_FILE_PROTECTIONS];
    if (descriptor >= AETHER_POSIX_FD_LIMIT || length == 0 ||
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
    /* Only a file whose bytes are somewhere else than here. */
    if (description == NULL || !description->file ||
        description->kind == POSIX_DESCRIPTION_MEMFD ||
        description->pipe != NULL || description->entry.device != 0) {
        map_note("posix map_file: descriptor is not a file\n");
        return AETHER_NOT_SUPPORTED;
    }
    size_t size = (size_t)align_up(length);
    if (description->initramfs && offset < description->entry.size) {
        size_t remaining = (size_t)(description->entry.size - offset);
        size_t bytes = length < remaining ? (size_t)length : remaining;
        int64_t view = posix_vfs_image_view(description->entry.data + offset,
                                            bytes, size, 0, protections);
        if (view >= 0) {
            struct pager_entry resident = {.memory = (aether_handle_t)view,
                                           .size = size,
                                           .protections = protections};
            map_response(process, &resident);
            process->request->response_owned = (aether_handle_t)view;
            return AETHER_OK;
        }
        if (view != AETHER_NOT_SUPPORTED)
            return (int)view;
    }
    /* Archive bytes are immutable. Concurrent readers can use one pager. */
    if (description->initramfs && (protections & AETHER_PROT_WRITE) == 0) {
        ulock_lock(&entries.lock);
        for (struct session_link *link = entries.live; link != NULL;
             link = link->next) {
            struct pager_entry *entry = (void *)link;
            if (!entry->used || !entry->description->initramfs ||
                entry->description->entry.data != description->entry.data ||
                entry->base != offset || entry->size != size ||
                entry->protections != protections)
                continue;
            struct pager_owner *owner = entry->owners;
            while (owner != NULL && owner->process != process)
                owner = owner->next;
            if (owner == NULL) {
                owner = umalloc(sizeof(*owner));
                if (owner == NULL) {
                    ulock_unlock(&entries.lock);
                    return AETHER_NO_MEMORY;
                }
                *owner = (struct pager_owner){entry->owners, process};
                entry->owners = owner;
            }
            map_response(process, entry);
            ulock_unlock(&entries.lock);
            return AETHER_OK;
        }
        ulock_unlock(&entries.lock);
    }
    int started = pager_start();
    if (started != AETHER_OK)
        return started;
    int64_t object = aether_memory_create(size, protections);
    if (object < 0) {
        map_note("posix map_file: memory create failed\n");
        return (int)object;
    }
    size_t pages = size / page;
    uint8_t *filled = ucalloc((pages + 7) / 8, 1);
    struct pager_owner *owner = umalloc(sizeof(*owner));
    if (filled == NULL || owner == NULL) {
        map_note("posix map_file: pager allocation failed\n");
        ufree(filled);
        ufree(owner);
        (void)aether_destroy_handle((aether_handle_t)object);
        return AETHER_NOT_SUPPORTED;
    }
    ulock_lock(&entries.lock);
    size_t slot;
    struct pager_entry *entry = session_pool_acquire_locked(&entries, &slot);
    if (entry == NULL) {
        map_note("posix map_file: pager entry unavailable\n");
        ulock_unlock(&entries.lock);
        ufree(filled);
        ufree(owner);
        (void)aether_destroy_handle((aether_handle_t)object);
        return AETHER_NOT_SUPPORTED;
    }
    if (++generation == 0)
        ++generation;
    uint64_t cookie = ((uint64_t)generation << 32) | (slot + 1);
    *owner = (struct pager_owner){.process = process};
    *entry = (struct pager_entry){.link = entry->link,
                                  .used = true,
                                  .cookie = cookie,
                                  .filled = filled,
                                  .owners = owner,
                                  .description = description,
                                  .base = offset,
                                  .length = description->entry.size,
                                  .size = size,
                                  .protections = protections,
                                  .memory = (aether_handle_t)object};
    posix_description_hold(description);
    int result = aether_memory_pager((aether_handle_t)object, channel, cookie);
    if (result != AETHER_OK) {
        map_note("posix map_file: memory_pager failed\n");
        posix_description_put(description);
        ufree(filled);
        ufree(owner);
        session_pool_release_locked(&entries, entry);
        ulock_unlock(&entries.lock);
        (void)aether_destroy_handle((aether_handle_t)object);
        return result;
    }
    ulock_unlock(&entries.lock);
    map_response(process, entry);
    return AETHER_OK;
}

int posix_pager_inherit(struct posix_process *child,
                        struct posix_process *parent) {
    int result = AETHER_OK;
    ulock_lock(&entries.lock);
    for (struct session_link *link = entries.live; link != NULL;
         link = link->next) {
        struct pager_entry *entry = (void *)link;
        struct pager_owner *owner = entry->owners;
        while (owner != NULL && owner->process != parent)
            owner = owner->next;
        if (owner == NULL)
            continue;
        owner = umalloc(sizeof(*owner));
        if (owner == NULL) {
            result = AETHER_NO_MEMORY;
            break;
        }
        *owner = (struct pager_owner){entry->owners, child};
        entry->owners = owner;
    }
    ulock_unlock(&entries.lock);
    if (result != AETHER_OK)
        posix_pager_release(child);
    return result;
}

void posix_pager_release(struct posix_process *process) {
    ulock_lock(&entries.lock);
    struct session_link *link = entries.live;
    while (link != NULL) {
        struct pager_entry *entry = (void *)link;
        link = link->next;
        if (!entry->used)
            continue;
        struct pager_owner **owner = &entry->owners;
        while (*owner != NULL && (*owner)->process != process)
            owner = &(*owner)->next;
        if (*owner == NULL)
            continue;
        struct pager_owner *retired = *owner;
        *owner = retired->next;
        ufree(retired);
        if (entry->owners != NULL)
            continue;
        (void)aether_destroy_handle(entry->memory);
        posix_description_put(entry->description);
        ufree(entry->filled);
        session_pool_release_locked(&entries, entry);
    }
    ulock_unlock(&entries.lock);
}
