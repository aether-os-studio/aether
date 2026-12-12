#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../posix/pager.c"

static unsigned char file[64 * 4096], supplied[64 * 4096], buffer[PAGER_CHUNK];
static unsigned char writeback[PAGER_CHUNK];
static bool sync_allocation, parallel_allocation;
static unsigned char parallel_buffers[PAGER_READS][PAGER_CHUNK];
static size_t parallel_allocated;
static bool asynchronous, provider_frozen;
static bool memory_busy;
static size_t description_holds, description_puts;
static uint64_t file_generation;
static bool creating_file_mapping;
static bool writable_mapping;
static size_t file_mappings;
const struct posix_filesystem posix_fsclient_filesystem = {0};
uint32_t posix_vfs_held_mount_flags(const void *hold) {
    (void)hold;
    return 0;
}
bool posix_fsclient_frozen(void) { return provider_frozen; }
bool posix_fsclient_data_generation(uint64_t *generation) {
    *generation = file_generation;
    return !provider_frozen;
}
static size_t selected_slot;
static size_t releases;
static struct {
    aether_handle_t destination;
    uint64_t destination_offset;
    uint64_t position;
    size_t length;
    bool pending, ready;
} pending_reads[PAGER_READS];
static uint64_t available = 4096;
static size_t reads, read_bytes, file_end = sizeof(file);
static int io_result = AETHER_OK;
static unsigned int starts, closes;
static int fail_start;
static struct {
    struct aether_queue_header header;
    struct aether_queue_consumer consumer;
    struct aether_queue_control control;
} test_queue = {
    .header = {.tail = 7,
               .mapping_size = 4096,
               .consumer_offset = offsetof(__typeof__(test_queue), consumer),
               .control_offset = offsetof(__typeof__(test_queue), control)},
    .consumer = {.head = 7},
    .control = {.generation = 19},
};

void *umalloc(size_t size) { return malloc(size); }
void *ucalloc(size_t count, size_t size) { return calloc(count, size); }
void *urealloc(void *ptr, size_t size) { return realloc(ptr, size); }
void ufree(void *ptr) { free(ptr); }
void ulock_lock(struct ulock *lock) { (void)lock; }
void ulock_unlock(struct ulock *lock) { (void)lock; }
int usnprintf(char *buffer, size_t size, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = vsnprintf(buffer, size, format, arguments);
    va_end(arguments);
    return result;
}
int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *data,
                               size_t size) {
    (void)offset;
    assert(selector == AETHER_INFO_BASIC &&
           size == sizeof(struct aether_kernel_info));
    *(struct aether_kernel_info *)data = (struct aether_kernel_info){
        .total_pages = 4096, .available_pages = available};
    return (int64_t)size;
}
int posix_file_bytes(struct posix_description *description, uint64_t position,
                     aether_handle_t memory, uint64_t memory_offset,
                     size_t length, size_t *actual) {
    (void)description;
    ++reads;
    if (asynchronous) {
        if (!pending_reads[selected_slot].pending) {
            pending_reads[selected_slot].destination = memory;
            pending_reads[selected_slot].destination_offset = memory_offset;
            pending_reads[selected_slot].position = position;
            pending_reads[selected_slot].length = length;
            pending_reads[selected_slot].pending = true;
        }
        assert(pending_reads[selected_slot].destination == memory &&
               pending_reads[selected_slot].destination_offset ==
                   memory_offset &&
               pending_reads[selected_slot].position == position &&
               pending_reads[selected_slot].length == length);
        if (!pending_reads[selected_slot].ready)
            return AETHER_BUSY;
        *actual = length;
        return AETHER_OK;
    }
    if (io_result != AETHER_OK)
        return io_result;
    *actual = position >= file_end           ? 0
              : length < file_end - position ? length
                                             : file_end - (size_t)position;
    uint8_t *destination = memory == 1 ? buffer
                           : memory >= 10 && memory < 10 + PAGER_READS
                               ? parallel_buffers[memory - 10]
                               : writeback;
    memcpy(destination + memory_offset, file + position, *actual);
    read_bytes += *actual;
    return AETHER_OK;
}
int aether_memory_copy(aether_handle_t from, uint64_t source_offset,
                       aether_handle_t to, uint64_t destination_offset,
                       size_t length) {
    if (from == 2 && to == 3) {
        assert(destination_offset == 0 &&
               source_offset + length <= sizeof(supplied));
        memcpy(writeback, supplied + source_offset, length);
        return AETHER_OK;
    }
    assert((from == 1 || (from >= 10 && from < 10 + PAGER_READS)) && to == 2 &&
           source_offset == 0);
    assert(destination_offset + length <= sizeof(supplied));
    memcpy(supplied + destination_offset,
           from == 1 ? buffer : parallel_buffers[from - 10], length);
    return AETHER_OK;
}
int aether_memory_ready(aether_handle_t memory, uint64_t first, size_t count) {
    assert(memory == 2 && first + count <= sizeof(supplied) / 4096);
    return AETHER_OK;
}
int64_t aether_queue_create(uint32_t capacity) {
    assert(capacity == PAGER_QUEUE);
    ++starts;
    return fail_start == 1 ? AETHER_NO_MEMORY : 3;
}
int64_t aether_queue_map(aether_handle_t object, aether_handle_t space,
                         uint64_t address) {
    (void)space;
    (void)address;
    assert(object == 3);
    return fail_start == 2 ? AETHER_NO_MEMORY : (int64_t)(uintptr_t)&test_queue;
}
int64_t aether_channel_create(aether_handle_t object) {
    assert(object == 3);
    return fail_start == 3 ? AETHER_NO_MEMORY : 4;
}
int64_t aether_memory_create(size_t size, uint32_t protections) {
    (void)protections;
    if (creating_file_mapping) {
        assert(size == AETHER_PAGE_SIZE);
        ++file_mappings;
        return 2;
    }
    assert(size == PAGER_CHUNK);
    if (parallel_allocation)
        return (int64_t)(10 + parallel_allocated++);
    return fail_start == 4 ? AETHER_NO_MEMORY : sync_allocation ? 3 : 1;
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, size_t size, uint32_t protections) {
    (void)space;
    (void)offset;
    (void)size;
    (void)protections;
    if (memory >= 10)
        return (int64_t)(uintptr_t)parallel_buffers[memory - 10];
    return fail_start == 5
               ? AETHER_NO_MEMORY
               : (int64_t)(uintptr_t)(memory == 3 ? writeback : buffer);
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(handle);
    ++closes;
    return AETHER_OK;
}
int aether_memory_busy(aether_handle_t memory) {
    assert(memory == 2);
    return memory_busy;
}
int64_t aether_duplicate_handle(aether_handle_t memory,
                                aether_handle_t destination, uint32_t rights) {
    assert(memory == 2 && destination == 0);
    uint32_t expected =
        AETHER_RIGHT_MAP | AETHER_RIGHT_READ | AETHER_RIGHT_TRANSFER;
    if (writable_mapping)
        expected |= AETHER_RIGHT_WRITE;
    assert(rights == expected);
    memory_busy = true;
    return 5;
}
int aether_unmap(aether_handle_t space, uint64_t address, size_t size) {
    (void)space;
    assert(address && size);
    return AETHER_OK;
}
int aether_memory_pager(aether_handle_t memory, aether_handle_t endpoint,
                        uint64_t cookie) {
    (void)memory;
    (void)endpoint;
    (void)cookie;
    return AETHER_OK;
}
int aether_log_print(enum aether_log_level level, const char *message,
                     size_t size) {
    (void)level;
    (void)message;
    (void)size;
    return AETHER_OK;
}
int aether_queue_receive(aether_handle_t object,
                         const struct aether_queue_header *mapping,
                         struct aether_completion *completion,
                         aether_handle_t *capability) {
    (void)object;
    (void)mapping;
    (void)completion;
    (void)capability;
    return AETHER_BUSY;
}
int posix_fsclient_begin(uint64_t cookie) {
    selected_slot = (size_t)(UINT64_MAX - cookie);
    assert(selected_slot <= PAGER_READS);
    return AETHER_OK;
}
int posix_fsclient_begin_file(uint64_t cookie, uint64_t order, bool serial) {
    assert(!serial && (order == 0 || order == 2));
    return posix_fsclient_begin(cookie);
}
void posix_fsclient_release(uint64_t cookie) {
    assert((size_t)(UINT64_MAX - cookie) <= PAGER_READS);
    ++releases;
}
void posix_description_hold(struct posix_description *description) {
    (void)description;
    ++description_holds;
}
void posix_description_put(struct posix_description *description) {
    (void)description;
    ++description_puts;
}
int64_t posix_vfs_image_view(const void *data, size_t file_size, size_t total,
                             size_t prefix, uint32_t protections) {
    (void)data;
    (void)file_size;
    (void)total;
    (void)prefix;
    (void)protections;
    return AETHER_NOT_SUPPORTED;
}

static int write_pages(void *context, const struct posix_process *process,
                       uint64_t identifier, uint64_t offset,
                       aether_handle_t memory, uint64_t memory_offset,
                       size_t length, size_t *actual) {
    (void)context;
    (void)process;
    (void)identifier;
    /* Complete an unrelated read while writeback is using its buffer. */
    memset(buffer, 0xee, sizeof(buffer));
    assert(memory == 3 && memory_offset == 0);
    assert(memcmp(writeback, supplied + offset, length) == 0);
    *actual = length;
    return AETHER_OK;
}

int main(void) {
    assert(posix_pager_init(4096) == AETHER_OK && starts == 0);
    assert(!posix_pager_serve());
    struct aether_queue_wait wait;
    posix_pager_observe(&wait);
    assert(wait.queue == 0);
    for (fail_start = 1; fail_start <= 5; ++fail_start) {
        assert(pager_start() == AETHER_NO_MEMORY);
        assert(queue == 0 && buffers[0].address == 0 && queue_mapping == 0);
    }
    assert(closes == 7);
    fail_start = 0;
    assert(pager_start() == AETHER_OK);
    assert(pager_start() == AETHER_OK && starts == 6);
    posix_pager_observe(&wait);
    assert(wait.queue == 3 && wait.sequence == 19);
    uint8_t filled[8] = {0};
    struct pager_entry entry = {.filled = filled,
                                .size = sizeof(supplied),
                                .length = sizeof(file),
                                .memory = 2};
    for (size_t at = 0; at < sizeof(file); ++at)
        file[at] = (unsigned char)(at / 4096 + 1);
    assert(fill_chunk(&entry, 0, &buffers[0]) == AETHER_OK &&
           read_bytes == 4 * 4096);
    size_t initial_reads = reads;
    assert(fill_chunk(&entry, 1, &buffers[0]) == AETHER_OK &&
           reads == initial_reads);
    assert(fill_chunk(&entry, 4, &buffers[0]) == AETHER_OK &&
           read_bytes == 12 * 4096);
    assert(fill_chunk(&entry, 12, &buffers[0]) == AETHER_OK &&
           read_bytes == 28 * 4096);
    memset(supplied + 40 * 4096, 0xa5, 4096);
    filled[40 / 8] |= 1U << (40 % 8);
    assert(fill_chunk(&entry, 28, &buffers[0]) == AETHER_OK &&
           page_filled(&entry, 39));
    assert(!page_filled(&entry, 41));
    for (size_t at = 40 * 4096; at < 41 * 4096; ++at)
        assert(supplied[at] == 0xa5);
    size_t before = reads;
    assert(fill_chunk(&entry, 40, &buffers[0]) == AETHER_OK && reads == before);
    available = 128;
    assert(fill_chunk(&entry, 41, &buffers[0]) == AETHER_OK &&
           !page_filled(&entry, 42));
    available = 4096;
    file_end = 50 * 4096 + 13;
    entry.read_ahead = 0;
    memset(buffer, 0xff, sizeof(buffer));
    assert(fill_chunk(&entry, 50, &buffers[0]) == AETHER_OK);
    assert(supplied[50 * 4096 + 12] == 51 && supplied[50 * 4096 + 13] == 0);
    entry.next_page = 48;
    entry.read_ahead = 4;
    file_end = sizeof(file);
    io_result = AETHER_BUSY;
    size_t ahead = entry.read_ahead;
    uint64_t next = entry.next_page;
    assert(fill_chunk(&entry, 48, &buffers[0]) == AETHER_BUSY &&
           !page_filled(&entry, 48));
    assert(entry.read_ahead == ahead && entry.next_page == next);
    assert(entry.pending_pages == 2);
    available = 1;
    io_result = AETHER_OK;
    assert(fill_chunk(&entry, 48, &buffers[0]) == AETHER_OK);
    assert(entry.pending_pages == 0 && page_filled(&entry, 48));
    file_end = 50 * 4096 + 13;
    assert(fill_chunk(&entry, 55, &buffers[0]) == AETHER_OK);
    for (size_t at = 55 * 4096; at < 56 * 4096; ++at)
        assert(supplied[at] == 0);
    struct posix_filesystem filesystem = {.write = write_pages};
    struct posix_description description = {
        .file = true, .filesystem = &filesystem, .status = AETHER_POSIX_WRITE};
    struct posix_process *process = calloc(1, sizeof(*process));
    assert(process != NULL);
    process->descriptors[0].description = &description;
    entry.used = true;
    entry.description = &description;
    entry.protections = AETHER_PROT_READ | AETHER_PROT_WRITE;
    entry.length = entry.size;
    entry.link.next = NULL;
    entries.live = &entry.link;
    sync_allocation = true;
    memset(supplied, 0x35, 4096);
    assert(posix_pager_sync(process, 0, 0, 4096) == AETHER_OK);
    assert(buffer[0] == 0xee && writeback[0] == 0x35);
    free(process);
    entries.live = NULL;
    parallel_allocation = asynchronous = true;
    available = 4096;
    struct pager_entry *left, *right;
    size_t left_id, right_id;
    left = session_pool_acquire_locked(&entries, &left_id);
    right = session_pool_acquire_locked(&entries, &right_id);
    assert(left != NULL && right != NULL);
    uint8_t left_filled[8] = {0}, right_filled[8] = {0};
    *left = (struct pager_entry){.link = left->link,
                                 .used = true,
                                 .cookie = (UINT64_C(1) << 32) | (left_id + 1),
                                 .filled = left_filled,
                                 .memory = 2,
                                 .size = sizeof(file),
                                 .length = sizeof(file)};
    *right =
        (struct pager_entry){.link = right->link,
                             .used = true,
                             .cookie = (UINT64_C(1) << 32) | (right_id + 1),
                             .filled = right_filled,
                             .memory = 2,
                             .size = sizeof(file),
                             .length = sizeof(file)};
    remember(left->cookie, 0);
    remember(left->cookie, 4);
    remember(right->cookie, 16);
    (void)posix_pager_serve();
    assert(waiting_count == 3 && pending_reads[0].pending &&
           pending_reads[1].pending);
    assert(pending_reads[0].destination != pending_reads[1].destination);
    uint8_t *target = pending_reads[1].destination == 1
                          ? buffer
                          : parallel_buffers[pending_reads[1].destination - 10];
    memcpy(target + pending_reads[1].destination_offset,
           file + pending_reads[1].position, pending_reads[1].length);
    pending_reads[1].ready = true;
    assert(posix_pager_serve());
    assert(waiting_count == 2 && !page_filled(left, 0) &&
           page_filled(right, 16) && supplied[16 * 4096] == 17);
    assert(releases == 1);
    /* A retired mapping releases its pending read and its queued successor. */
    left->used = false;
    assert(posix_pager_serve() && waiting_count == 0 && releases == 2);
    for (size_t index = 0; index < PAGER_READS; ++index)
        assert(!buffers[index].busy);
    session_pool_release_locked(&entries, left);
    session_pool_release_locked(&entries, right);
    asynchronous = false;
    description.filesystem = &posix_fsclient_filesystem;
    description.entry.size = sizeof(file);
    description.offset = 77;
    size_t before_advice = reads;
    assert(posix_pager_readahead(&description, 0, 2 * page) == AETHER_OK);
    assert(reads == before_advice && prefetch_count == 1 &&
           description_holds == 1);
    io_result = AETHER_BUSY;
    assert(!prefetch_serve() && prefetch_count == 1);
    io_result = AETHER_OK;
    assert(prefetch_serve() && prefetch_count == 0 && description_puts == 1);
    assert(description.offset == 77);
    for (size_t index = 0; index < PREFETCH_QUEUE + 1; ++index)
        assert(posix_pager_readahead(&description, 0, sizeof(file)) ==
               AETHER_OK);
    assert(prefetch_count == PREFETCH_QUEUE &&
           description_holds == PREFETCH_QUEUE + 1);
    provider_frozen = true;
    while (prefetch_count != 0)
        assert(prefetch_serve());
    assert(description_puts == description_holds);
    size_t index;
    struct pager_entry *unused = session_pool_acquire_locked(&entries, &index);
    assert(unused != NULL);
    unused->memory = 2;
    unused->size = page;
    unused->protections = AETHER_PROT_READ;
    unused->description = &description;
    unused->filled = calloc(1, 1);
    assert(unused->filled != NULL);
    struct posix_request reply = {0};
    process = calloc(1, sizeof(*process));
    assert(process != NULL);
    process->request = &reply;
    assert(reply_with_pager(process, unused) == AETHER_OK);
    assert(reply.response.memory == 5 && reply.response_owned == 5);
    posix_pager_collect(0);
    assert(entries.live == &unused->link);
    memory_busy = false;
    unsigned int previous_closes = closes;
    struct pager_entry *held = session_pool_find(&entries, index);
    assert(held == unused);
    posix_pager_collect(PAGER_COLLECT_INTERVAL);
    assert(entries.live == NULL && closes == previous_closes + 1);
    assert(session_pool_find(&entries, index) == NULL);
    session_pool_put(&entries, held);
    assert(session_pool_find(&entries, index) == NULL);

    struct aether_posix_control mapping = {
        .arguments = {0, 0, AETHER_PAGE_SIZE, AETHER_PROT_READ}};
    struct posix_description another = description;
    another.entry.identifier = description.entry.identifier = 2;
    provider_frozen = false;
    creating_file_mapping = true;
    process->descriptors[0].description = &description;
    assert(posix_map_file(process, &mapping) == AETHER_OK);
    process->descriptors[0].description = &another;
    assert(posix_map_file(process, &mapping) == AETHER_OK &&
           file_mappings == 1);
    ++file_generation;
    assert(posix_map_file(process, &mapping) == AETHER_OK &&
           file_mappings == 2);
    provider_frozen = true;
    assert(posix_map_file(process, &mapping) == AETHER_OK &&
           file_mappings == 3);
    memory_busy = false;
    posix_pager_collect(2 * PAGER_COLLECT_INTERVAL);
    assert(entries.live == NULL);

    description.status = another.status =
        AETHER_POSIX_READ | AETHER_POSIX_WRITE;
    description.entry.mode = another.entry.mode = 0100600;
    description.entry.size = another.entry.size = page / 2;
    mapping.arguments[AETHER_POSIX_MAP_FILE_PROTECTIONS] =
        AETHER_PROT_READ | AETHER_PROT_WRITE;
    mapping.arguments[AETHER_POSIX_MAP_FILE_FLAGS] =
        AETHER_POSIX_MAP_FILE_SHARED;
    writable_mapping = true;
    process->descriptors[0].description = &description;
    assert(posix_map_file(process, &mapping) == AETHER_OK &&
           file_mappings == 4);
    process->descriptors[0].description = &another;
    ++file_generation;
    assert(posix_map_file(process, &mapping) == AETHER_OK &&
           file_mappings == 4);
    struct pager_entry *shared = (void *)entries.live;
    assert(shared->shared_file && shared->length == page / 2);
    buffer[0] = 0x6b;
    assert(posix_pager_written(2, page / 2, 1, 1) == AETHER_OK);
    assert(!page_filled(shared, 0) && shared->length == page / 2 + 1);
    shared->filled[0] = 1;
    assert(posix_pager_written(2, page / 2, 1, 1) == AETHER_OK);
    assert(supplied[page / 2] == 0x6b);
    memory_busy = false;
    posix_pager_collect(3 * PAGER_COLLECT_INTERVAL);
    assert(entries.live == NULL);
    free(process);
    puts("pager: advisory reads return before I/O, preserve offsets, bound "
         "backlog and release offline holds");
    puts("pager: independent demand completes before stalled read; same "
         "mapping stays ordered");
    puts("pager: pending reads and writeback use independent buffers");
    puts("pager: sequential read ahead, pressure, dirty pages, short reads, "
         "retry and lazy startup passed");
}
