#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../posix/fsclient.c"

static _Thread_local size_t worker;
static uint8_t buffers[POSIX_FSCLIENT_SESSIONS][AETHER_FS_MAX_TRANSFER];
static struct aether_queue_header headers[POSIX_FSCLIENT_SESSIONS];
static struct aether_completion replies[POSIX_FSCLIENT_SESSIONS];
static bool queued[POSIX_FSCLIENT_SESSIONS], closed[POSIX_FSCLIENT_SESSIONS];
static _Atomic int64_t now;
static struct aether_message requests[POSIX_FSCLIENT_SESSIONS];
static atomic_uint sends[POSIX_FSCLIENT_SESSIONS];
static unsigned int unmaps;
static uint8_t memory_destinations[POSIX_FSCLIENT_SESSIONS * 2][16];
static uint8_t transcript_bytes[POSIX_FSCLIENT_SESSIONS][128];
static unsigned int transcript_handles;
static int copy_error;
static unsigned int memory_copies;

static size_t target_index(aether_handle_t memory) {
    assert(memory >= 1000 && memory < 1000 + POSIX_FSCLIENT_SESSIONS * 2);
    return (size_t)(memory - 1000);
}

int aether_memory_copy(aether_handle_t source, uint64_t source_offset,
                       aether_handle_t destination, uint64_t destination_offset,
                       size_t length) {
    assert(length <= 16);
    if (copy_error != AETHER_OK)
        return copy_error;
    size_t index = 0;
    while (index < POSIX_FSCLIENT_SESSIONS && clients[index].memory != source)
        ++index;
    if (index < POSIX_FSCLIENT_SESSIONS) {
        assert(source_offset == 0);
        if (destination == clients[index].transcript_memory) {
            assert(destination_offset + length <=
                   sizeof(transcript_bytes[index]));
            memcpy(transcript_bytes[index] + destination_offset,
                   clients[index].scratch, length);
            return AETHER_OK;
        }
        assert(destination >= 1000 &&
               destination < 1000 + POSIX_FSCLIENT_SESSIONS * 2 &&
               destination_offset + length <= 16);
        ++memory_copies;
        memcpy(memory_destinations[destination - 1000] + destination_offset,
               clients[index].scratch, length);
        return AETHER_OK;
    }
    index = 0;
    while (index < POSIX_FSCLIENT_SESSIONS &&
           clients[index].transcript_memory != source)
        ++index;
    if (index < POSIX_FSCLIENT_SESSIONS) {
        assert(source_offset + length <= sizeof(transcript_bytes[index]));
        if (destination == clients[index].memory) {
            assert(destination_offset == 0);
            memcpy(clients[index].scratch,
                   transcript_bytes[index] + source_offset, length);
        } else {
            size_t target = target_index(destination);
            assert(clients[index].transfer_memory == destination);
            assert(destination_offset + length <= 16);
            ++memory_copies;
            memcpy(memory_destinations[target] + destination_offset,
                   transcript_bytes[index] + source_offset, length);
        }
        return AETHER_OK;
    }
    assert(source >= 1000 && source < 1000 + POSIX_FSCLIENT_SESSIONS * 2 &&
           source_offset + length <= 16);
    index = 0;
    while (index < POSIX_FSCLIENT_SESSIONS &&
           clients[index].transfer_memory != source)
        ++index;
    if (index < POSIX_FSCLIENT_SESSIONS) {
        assert(destination == clients[index].transcript_memory &&
               destination_offset + length <= sizeof(transcript_bytes[index]));
        memcpy(transcript_bytes[index] + destination_offset,
               memory_destinations[target_index(source)] + source_offset,
               length);
        return AETHER_OK;
    }
    assert(destination_offset == 0);
    index = 0;
    while (index < POSIX_FSCLIENT_SESSIONS &&
           clients[index].memory != destination)
        ++index;
    assert(index < POSIX_FSCLIENT_SESSIONS);
    memcpy(clients[index].scratch,
           memory_destinations[target_index(source)] + source_offset, length);
    return AETHER_OK;
}
int aether_memory_read(aether_handle_t memory, uint64_t offset,
                       void *destination, size_t length) {
    size_t index = 0;
    while (index < POSIX_FSCLIENT_SESSIONS && clients[index].memory != memory)
        ++index;
    assert(index < POSIX_FSCLIENT_SESSIONS &&
           offset + length <= clients[index].scratch_size);
    memcpy(destination, clients[index].scratch + offset, length);
    return AETHER_OK;
}
int aether_memory_write(aether_handle_t memory, uint64_t offset,
                        const void *source, size_t length) {
    size_t index = 0;
    while (index < POSIX_FSCLIENT_SESSIONS && clients[index].memory != memory)
        ++index;
    assert(index < POSIX_FSCLIENT_SESSIONS &&
           offset + length <= clients[index].scratch_size);
    memcpy(clients[index].scratch + offset, source, length);
    return AETHER_OK;
}

size_t posix_work_current_slot(void) { return worker; }
void *umalloc(size_t size) { return malloc(size); }
void *ucalloc(size_t n, size_t size) { return calloc(n, size); }
void ufree(void *pointer) { free(pointer); }
void ulock_lock(struct ulock *guard) {
    while (atomic_exchange_explicit(&guard->word, 1, memory_order_acquire))
        sched_yield();
}
void ulock_unlock(struct ulock *guard) {
    atomic_store_explicit(&guard->word, 0, memory_order_release);
}
int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *data,
                               size_t size) {
    (void)selector;
    (void)offset;
    assert(size == sizeof(struct aether_kernel_info));
    *(struct aether_kernel_info *)data =
        (struct aether_kernel_info){.total_pages = 4096, .page_size = 4096};
    return (int64_t)size;
}
int aether_yield(void) { return sched_yield(); }
int64_t aether_clock(enum aether_clock clock) {
    (void)clock;
    return now;
}
int aether_futex_wait(const uint32_t *word, uint32_t expected,
                      uint64_t deadline) {
    (void)deadline;
    while (atomic_load_explicit((const _Atomic uint32_t *)word,
                                memory_order_acquire) == expected)
        sched_yield();
    return AETHER_OK;
}
int64_t aether_futex_wake(const uint32_t *word, uint32_t count) {
    (void)word;
    (void)count;
    return 0;
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(handle != 0);
    return AETHER_OK;
}
int aether_channel_status(aether_handle_t handle) {
    assert(handle >= 100 && handle < 100 + POSIX_FSCLIENT_SESSIONS);
    return closed[handle - 100] ? AETHER_CLOSED : AETHER_OK;
}
int aether_unmap(aether_handle_t space, uint64_t address, size_t size) {
    (void)space;
    assert(address != 0 && size != 0);
    ++unmaps;
    return AETHER_OK;
}
int64_t aether_queue_create(uint32_t capacity) {
    (void)capacity;
    return AETHER_NO_MEMORY;
}
int64_t aether_queue_map(aether_handle_t queue, aether_handle_t space,
                         uint64_t hint) {
    (void)queue;
    (void)space;
    (void)hint;
    return AETHER_NO_MEMORY;
}
int64_t aether_channel_create(aether_handle_t queue) {
    (void)queue;
    return AETHER_NO_MEMORY;
}
int64_t aether_memory_create(size_t size, uint32_t protections) {
    assert(protections == (AETHER_PROT_READ | AETHER_PROT_WRITE));
    /* Exercise reads on the wire with only transcript storage available. */
    if (size != FSCLIENT_TRANSCRIPT_BYTES)
        return AETHER_NO_MEMORY;
    assert(transcript_handles < 64);
    return 2000 + transcript_handles++;
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, size_t size, uint32_t protections) {
    (void)space;
    (void)memory;
    (void)offset;
    (void)size;
    (void)protections;
    return AETHER_NO_MEMORY;
}
int aether_channel_send(aether_handle_t session,
                        const struct aether_message *message) {
    assert(session >= 100 && session < 100 + POSIX_FSCLIENT_SESSIONS);
    size_t index = session - 100;
    requests[index] = *message;
    atomic_fetch_add_explicit(&sends[index], 1, memory_order_release);
    return AETHER_OK;
}
int aether_queue_receive(aether_handle_t queue,
                         const struct aether_queue_header *mapping,
                         struct aether_completion *completion,
                         aether_handle_t *capability) {
    (void)mapping;
    size_t index = queue - 300;
    assert(index < POSIX_FSCLIENT_SESSIONS);
    *capability = 0;
    if (!queued[index])
        return AETHER_BUSY;
    queued[index] = false;
    *completion = replies[index];
    return AETHER_OK;
}
int posix_vfs_mount(const char *path, const struct posix_filesystem *filesystem,
                    void *context, const struct posix_mount_origin *origin) {
    (void)path;
    (void)filesystem;
    (void)context;
    (void)origin;
    return AETHER_OK;
}
int posix_vfs_bind_mount(const char *from, const char *to) {
    (void)from;
    (void)to;
    return AETHER_OK;
}
int posix_vfs_name_add(struct posix_mount_names *names, const char *path) {
    (void)names;
    (void)path;
    return AETHER_OK;
}
int posix_vfs_name_remove(struct posix_mount_names *names, const char *path) {
    (void)names;
    (void)path;
    return AETHER_OK;
}
const char *posix_vfs_name_relative(const struct posix_mount_names *names,
                                    const char *path) {
    (void)names;
    return path;
}

static size_t client_index(uint64_t cookie) {
    struct fsclient *client = find_client(cookie);
    assert(client != NULL);
    return (size_t)(client - clients);
}
static void respond(size_t index, int status, const void *data,
                    uint32_t length) {
    struct aether_fs_control control;
    memcpy(&control, requests[index].control, sizeof(control));
    control.status = status;
    control.length = length;
    if (data != NULL) {
        if (requests[index].memory >= 1000 &&
            requests[index].memory < 1000 + POSIX_FSCLIENT_SESSIONS * 2)
            memcpy(memory_destinations[target_index(requests[index].memory)] +
                       requests[index].offset,
                   data, length);
        else
            memcpy(clients[index].scratch, data, length);
    }
    replies[index] = (struct aether_completion){
        .cookie = requests[index].cookie, .control_length = sizeof(control)};
    memcpy(replies[index].control, &control, sizeof(control));
    queued[index] = true;
    assert(posix_fsclient_poll());
}
static void initialize(void) {
    fs_metadata_clear(&metadata_cache);
    memset(clients, 0, sizeof(clients));
    memset(bindings, 0, sizeof(bindings));
    memset(queued, 0, sizeof(queued));
    memset(closed, 0, sizeof(closed));
    memset(transcript_bytes, 0, sizeof(transcript_bytes));
    memset(memory_destinations, 0xa5, sizeof(memory_destinations));
    transcript_handles = 0;
    copy_error = AETHER_OK;
    mutations = 0;
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index) {
        clients[index] =
            (struct fsclient){.state = FSCLIENT_READY,
                              .session = 100 + index,
                              .memory = 200 + index,
                              .queue = 300 + index,
                              .queue_mapping = (uintptr_t)&headers[index],
                              .scratch = buffers[index],
                              .scratch_size = sizeof(buffers[index])};
        atomic_store(&sends[index], 0);
    }
    mounted = true;
    wanted = true;
}
static void *load_program(void *unused) {
    (void)unused;
    worker = 1;
    assert(posix_fsclient_begin_serial(1000) == AETHER_OK);
    size_t actual;
    assert(fsclient_read(NULL, FSCLIENT_TAG | 99, 0, 1000, 0, 4, &actual) ==
           AETHER_OK);
    assert(actual == 4 && memcmp(memory_destinations[0], "exec", 4) == 0);
    posix_fsclient_finish();
    return NULL;
}
static void parallel_and_backpressure(void) {
    initialize();
    pthread_t loader;
    assert(pthread_create(&loader, NULL, load_program, NULL) == 0);
    while (!atomic_load_explicit(&sends[0], memory_order_acquire))
        sched_yield();
    worker = 2;
    size_t actual;
    assert(posix_fsclient_begin(1001) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 100, 0, 1001, 0, 4, &actual) ==
           AETHER_BUSY);
    assert(posix_fsclient_pending(1000));
    assert(posix_fsclient_pending(1001));
    respond(1, AETHER_OK, "read", 4);
    assert(posix_fsclient_pending(1000));
    assert(!posix_fsclient_pending(1001));
    assert(posix_fsclient_begin(1001) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 100, 0, 1001, 0, 4, &actual) ==
           AETHER_OK);
    assert(actual == 4 && memcmp(memory_destinations[1], "read", 4) == 0);
    for (size_t index = 2; index < POSIX_FSCLIENT_SESSIONS; ++index)
        assert(posix_fsclient_begin(1000 + index) == AETHER_OK);
    assert(posix_fsclient_owned_by(2000, 0));
    assert(posix_fsclient_begin(2000) == AETHER_BUSY);
    assert(!posix_fsclient_pending(2000));
    posix_fsclient_release(1001);
    assert(!posix_fsclient_owned_by(2000, 0));
    assert(posix_fsclient_begin(2000) == AETHER_OK);
    posix_fsclient_release(2000);
    for (size_t index = 2; index < POSIX_FSCLIENT_SESSIONS; ++index)
        posix_fsclient_release(1000 + index);
    respond(0, AETHER_OK, "exec", 4);
    assert(pthread_join(loader, NULL) == 0);
    assert(posix_fsclient_begin_file(3000, 99, false) == AETHER_OK);
    assert(posix_fsclient_owned_by(3001, 99));
    assert(posix_fsclient_begin_file(3001, 99, false) == AETHER_BUSY);
    assert(posix_fsclient_begin_file(3002, 100, false) == AETHER_OK);
    posix_fsclient_release(3000);
    assert(!posix_fsclient_owned_by(3001, 99));
    posix_fsclient_release(3002);
    puts("fsclient: a blocked exec permits independent I/O; bounded sessions "
         "and file ordering passed");
}
static void out_of_order_reads(void) {
    initialize();
    size_t actual;
    worker = 2;
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index) {
        assert(posix_fsclient_begin(4000 + index) == AETHER_OK);
        assert(fsclient_read(NULL, FSCLIENT_TAG | (200 + index), 0,
                             1000 + index, 0, 4, &actual) == AETHER_BUSY);
        assert(requests[index].memory == 1000 + index);
    }
    for (size_t index = POSIX_FSCLIENT_SESSIONS; index-- > 0;) {
        uint8_t bytes[4] = {(uint8_t)index, 42, 71, 99};
        respond(index, AETHER_OK, bytes, 4);
    }
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index) {
        assert(posix_fsclient_begin(4000 + index) == AETHER_OK);
        assert(fsclient_read(NULL, FSCLIENT_TAG | (200 + index), 0,
                             1000 + index, 0, 4, &actual) == AETHER_OK);
        assert(actual == 4 && memory_destinations[index][0] == index &&
               memory_destinations[index][3] == 99);
        posix_fsclient_release(4000 + index);
    }
    puts("fsclient: eight outstanding reads completed in reverse order without "
         "mixing buffers");
}

static void cached_reads_during_write(void) {
    initialize();
    worker = 2;
    struct aether_fs_stat library = {.inode = 18, .size = 1024};
    struct aether_fs_stat profile = {.inode = 99, .size = 1};
    fs_metadata_put(&metadata_cache, AETHER_FS_LOOKUP, 2, "library", AETHER_OK,
                    &library);
    fs_metadata_put(&metadata_cache, AETHER_FS_STAT, 99, NULL, AETHER_OK,
                    &profile);
    assert(posix_fsclient_begin(10) == AETHER_OK);
    uint8_t data[4] = {1, 2, 3, 4};
    memcpy(memory_destinations[0], data, sizeof(data));
    size_t actual;
    assert(fsclient_write(NULL, NULL, FSCLIENT_TAG | 99, 0, 1000, 0, 4,
                          &actual) == AETHER_BUSY);
    size_t writer = client_index(10);
    assert(posix_fsclient_begin(11) == AETHER_OK);
    const struct fsclient_answer *answer;
    assert(submit(current_client(), AETHER_FS_LOOKUP, 2, 0, "library",
                  sizeof(library), NULL, &answer) == AETHER_OK);
    assert(answer->reply.stat.inode == 18 && answer->reply.stat.size == 1024);
    assert(atomic_load(&sends[client_index(11)]) == 0);
    /* The inode being written must still go to the provider. */
    assert(submit(current_client(), AETHER_FS_STAT, 99, 0, NULL,
                  sizeof(profile), NULL, &answer) == AETHER_BUSY);
    assert(atomic_load(&sends[client_index(11)]) == 1);
    profile.size = 4;
    respond(writer, AETHER_OK, NULL, 4);
    respond(client_index(11), AETHER_OK, &profile, sizeof(profile));
    posix_fsclient_release(10);
    posix_fsclient_release(11);
    puts("fsclient: unrelated cached lookups progress during write; changed "
         "inode stays uncached");
}

static void metadata_and_disconnect(void) {
    initialize();
    worker = 2;
    struct aether_fs_stat old = {.inode = 99, .size = 1};
    const struct fsclient_answer *answer;
    assert(posix_fsclient_begin(1) == AETHER_OK);
    assert(submit(current_client(), AETHER_FS_STAT, 99, 0, NULL, sizeof(old),
                  NULL, &answer) == AETHER_BUSY);
    size_t reader = client_index(1);
    assert(posix_fsclient_begin(2) == AETHER_OK);
    uint8_t bytes[4] = {1, 2, 3, 4};
    memcpy(memory_destinations[0], bytes, sizeof(bytes));
    size_t actual;
    assert(fsclient_write(NULL, NULL, FSCLIENT_TAG | 99, 0, 1000, 0, 4,
                          &actual) == AETHER_BUSY);
    respond(client_index(2), AETHER_OK, NULL, 4);
    respond(reader, AETHER_OK, &old, sizeof(old));
    int status;
    struct aether_fs_stat observed;
    assert(!fs_metadata_get(&metadata_cache, AETHER_FS_STAT, 99, NULL, &status,
                            &observed));
    posix_fsclient_release(1);
    posix_fsclient_release(2);
    assert(posix_fsclient_begin(3) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 99, 0, 1000, 0, 4, &actual) ==
           AETHER_BUSY);
    size_t index = client_index(3);
    unsigned int before = unmaps;
    closed[index] = true;
    now += FSCLIENT_RETRY_INTERVAL;
    (void)posix_fsclient_poll();
    assert(unmaps == before + 1 && clients[index].scratch == NULL);
    assert(clients[index].transcript_count == 0);
    assert(posix_fsclient_pending(3));
    assert(!posix_fsclient_pending(4));
    struct aether_completion late = {.cookie = requests[index].cookie,
                                     .control_length =
                                         sizeof(struct aether_fs_control)};
    struct aether_fs_control old_reply = {.version = AETHER_FS_VERSION,
                                          .operation = AETHER_FS_READ,
                                          .status = AETHER_OK,
                                          .length = 4};
    memcpy(late.control, &old_reply, sizeof(old_reply));
    static uint8_t fresh_buffer[AETHER_FS_MAX_TRANSFER];
    clients[index].scratch = fresh_buffer;
    clients[index].scratch_size = sizeof(fresh_buffer);
    clients[index].memory = 500 + index;
    clients[index].session = 100 + index;
    clients[index].state = FSCLIENT_READY;
    closed[index] = false;
    assert(posix_fsclient_begin(3) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 99, 0, 1000, 0, 4, &actual) ==
           AETHER_BUSY);
    replies[index] = late;
    queued[index] = true;
    assert(posix_fsclient_poll());
    assert(posix_fsclient_pending(3));
    respond(index, AETHER_OK, "new!", 4);
    assert(posix_fsclient_begin(3) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 99, 0, 1000, 0, 4, &actual) ==
           AETHER_OK);
    assert(memcmp(memory_destinations[0], "new!", 4) == 0);
    posix_fsclient_release(3);
    /* A CLOSED reply has the same replay semantics as a lost request
     * channel, even though it has the outstanding read's cookie. */
    assert(posix_fsclient_begin(5) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 117, 0, 1000, 0, 4, &actual) ==
           AETHER_BUSY);
    size_t explicit_close = client_index(5);
    respond(explicit_close, AETHER_CLOSED, NULL, 0);
    assert(clients[explicit_close].state == FSCLIENT_IDLE &&
           clients[explicit_close].transcript_count == 0 &&
           posix_fsclient_pending(5));
    posix_fsclient_release(5);
    // An abandoned mutation must release cache accounting as well.
    assert(posix_fsclient_begin(4) == AETHER_OK);
    assert(fsclient_write(NULL, NULL, FSCLIENT_TAG | 100, 0, 1000, 0, 4,
                          &actual) == AETHER_BUSY);
    size_t write_index = client_index(4);
    assert(requests[write_index].memory == 1000 &&
           requests[write_index].offset == 0);
    assert(mutations == 1);
    posix_fsclient_release(4);
    assert(mutations == 0);
    puts("fsclient: stale metadata replies, disconnect replay, and "
         "cancellation passed");
}

static void interrupted_unlink(void) {
    initialize();
    worker = 2;
    assert(posix_fsclient_begin(30) == AETHER_OK);
    struct fsclient *client = current_client();
    size_t index = client_index(30);
    const struct fsclient_answer *answer;
    assert(submit(client, AETHER_FS_UNLINK, 2, 0, "file",
                  sizeof(struct aether_fs_stat), NULL, &answer) == AETHER_BUSY);
    closed[index] = true;
    now += FSCLIENT_RETRY_INTERVAL;
    assert(posix_fsclient_poll() && client->state == FSCLIENT_IDLE);
    assert(client->transcript_count == 1 && mutations == 0);
    client->state = FSCLIENT_READY;
    assert(posix_fsclient_begin(30) == AETHER_OK);
    assert(submit(client, AETHER_FS_UNLINK, 2, 0, "file",
                  sizeof(struct aether_fs_stat), NULL,
                  &answer) == AETHER_CLOSED);
    assert(atomic_load(&sends[index]) == 1);
    posix_fsclient_finish();
}

static void *interrupted_exec(void *unused) {
    (void)unused;
    worker = 1;
    assert(posix_fsclient_begin_serial(31) == AETHER_OK);
    size_t actual;
    assert(fsclient_read(NULL, FSCLIENT_TAG | 99, 0, 1000, 0, 4, &actual) ==
           AETHER_BUSY);
    posix_fsclient_finish();
    return NULL;
}

static void reconnect_during_exec(void) {
    initialize();
    pthread_t loader;
    assert(pthread_create(&loader, NULL, interrupted_exec, NULL) == 0);
    while (!atomic_load_explicit(&sends[0], memory_order_acquire))
        sched_yield();
    closed[0] = true;
    now += FSCLIENT_RETRY_INTERVAL;
    assert(posix_fsclient_poll());
    assert(pthread_join(loader, NULL) == 0);
    struct fsclient *client = &clients[0];
    assert(client->state == FSCLIENT_IDLE);
    client->state = FSCLIENT_CONNECTING;
    client->service = 100;
    client->lookup_cookie = 2;
    queued[0] = true;
    replies[0].cookie = requests[0].cookie;
    assert(posix_fsclient_poll() && client->state == FSCLIENT_CONNECTING);
    now += FSCLIENT_RETRY_INTERVAL;
    assert(posix_fsclient_poll() && client->state == FSCLIENT_IDLE);
}
static void initramfs_does_not_wait_for_disk(void) {
    initialize();
    mounted = false;
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index)
        clients[index].state = FSCLIENT_IDLE;
    worker = 1;
    assert(posix_fsclient_begin_serial(5000) == AETHER_OK);
    assert(!posix_fsclient_pending(5000));
    posix_fsclient_finish();
}

static void memory_reads(void) {
    initialize();
    worker = 2;
    copy_error = AETHER_OK;
    memory_copies = 0;
    memset(memory_destinations, 0xa5, sizeof(memory_destinations));
    size_t actual = 0;
    for (size_t index = 0; index < POSIX_FSCLIENT_SESSIONS; ++index) {
        assert(posix_fsclient_begin(7000 + index) == AETHER_OK);
        assert(fsclient_read(NULL, FSCLIENT_TAG | (100 + index), 0,
                             1000 + index, 3, 16, &actual) == AETHER_BUSY);
        assert(requests[index].memory == 1000 + index &&
               requests[index].offset == 3);
    }
    for (size_t index = POSIX_FSCLIENT_SESSIONS; index-- != 0;) {
        respond(client_index(7000 + index), AETHER_OK, "data", 4);
        assert(memcmp(memory_destinations[index] + 3, "data", 4) == 0);
        assert(posix_fsclient_begin(7000 + index) == AETHER_OK);
        assert(fsclient_read(NULL, FSCLIENT_TAG | (100 + index), 0,
                             1000 + POSIX_FSCLIENT_SESSIONS + index, 3, 16,
                             &actual) == AETHER_OK);
        assert(actual == 4 &&
               memcmp(memory_destinations[POSIX_FSCLIENT_SESSIONS + index] + 3,
                      "data", 4) == 0 &&
               memcmp(memory_destinations[index] + 3, "data", 4) == 0 &&
               memory_destinations[POSIX_FSCLIENT_SESSIONS + index][2] ==
                   0xa5 &&
               memory_destinations[POSIX_FSCLIENT_SESSIONS + index][7] == 0xa5);
        posix_fsclient_finish();
    }
    assert(memory_copies == POSIX_FSCLIENT_SESSIONS);
    assert(posix_fsclient_begin(8000) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 100, 0, 1000, 3, 16, &actual) ==
           AETHER_BUSY);
    copy_error = AETHER_DENIED;
    respond(client_index(8000), AETHER_OK, "fail", 4);
    assert(posix_fsclient_begin(8000) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 100, 0, 1000, 3, 16, &actual) ==
           AETHER_DENIED);
    assert(memcmp(memory_destinations[POSIX_FSCLIENT_SESSIONS] + 3, "data",
                  4) == 0);
    posix_fsclient_finish();
    puts("fsclient: concurrent memory reads preserve short reads and copy "
         "errors");
}

static void replay_preserves_multiple_reads(void) {
    initialize();
    worker = 2;
    size_t actual = 0;
    assert(posix_fsclient_begin(9000) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 99, 0, 1000, 0, 4, &actual) ==
           AETHER_BUSY);
    size_t index = client_index(9000);
    respond(index, AETHER_OK, "one!", 4);

    assert(posix_fsclient_begin(9000) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 99, 0, 1001, 0, 4, &actual) ==
           AETHER_OK);
    assert(memcmp(memory_destinations[1], "one!", 4) == 0);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 100, 0, 1002, 0, 4, &actual) ==
           AETHER_BUSY);
    respond(index, AETHER_OK, "two!", 4);

    assert(posix_fsclient_begin(9000) == AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 99, 0, 1003, 0, 4, &actual) ==
           AETHER_OK);
    assert(fsclient_read(NULL, FSCLIENT_TAG | 100, 0, 1004, 0, 4, &actual) ==
           AETHER_OK);
    assert(memcmp(memory_destinations[3], "one!", 4) == 0);
    assert(memcmp(memory_destinations[4], "two!", 4) == 0);
    posix_fsclient_finish();
    puts("fsclient: replay preserves multiple read answers across scratch "
         "reuse");
}

int main(void) {
    initramfs_does_not_wait_for_disk();
    parallel_and_backpressure();
    out_of_order_reads();
    cached_reads_during_write();
    metadata_and_disconnect();
    interrupted_unlink();
    reconnect_during_exec();
    memory_reads();
    replay_preserves_multiple_reads();
    fs_metadata_clear(&metadata_cache);
    return 0;
}
