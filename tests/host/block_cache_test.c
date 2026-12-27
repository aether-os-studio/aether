#include <block/blockserver/cache.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t allocations;
static size_t large_allocations;
static bool fail_allocation;
int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *data,
                               size_t size) {
    (void)selector;
    (void)offset;
    (void)data;
    (void)size;
    return AETHER_NOT_SUPPORTED;
}
void *umalloc(size_t size) {
    void *pointer = fail_allocation ? NULL : malloc(size);
    allocations += pointer != NULL;
    large_allocations += pointer != NULL && size >= BLOCK_CACHE_BLOCK_SIZE;
    return pointer;
}
void *ucalloc(size_t count, size_t size) {
    void *pointer = fail_allocation ? NULL : calloc(count, size);
    allocations += pointer != NULL;
    return pointer;
}
void ufree(void *pointer) {
    if (pointer != NULL) {
        assert(allocations != 0);
        --allocations;
        free(pointer);
    }
}

struct io {
    struct io *next;
    enum block_device_operation operation;
    uint64_t sector;
    uint32_t length;
    void *context;
    block_device_complete complete;
    unsigned char data[16384];
};
struct disk {
    unsigned char bytes[16384];
    struct io *head, *tail;
    unsigned int reads;
    bool reject, fail_write, reverse;
};

static int submit(void *state, enum block_device_operation operation,
                  uint64_t sector, const void *data, uint32_t length,
                  void *context, block_device_complete complete) {
    struct disk *disk = state;
    if (disk->reject)
        return AETHER_BUSY;
    struct io *io = calloc(1, sizeof(*io));
    assert(io != NULL);
    io->operation = operation;
    io->sector = sector;
    io->length = length;
    io->context = context;
    io->complete = complete;
    if (operation == BLOCK_DEVICE_WRITE)
        memcpy(io->data, data, length);
    if (disk->tail != NULL)
        disk->tail->next = io;
    else
        disk->head = io;
    disk->tail = io;
    disk->reads += operation == BLOCK_DEVICE_READ;
    return AETHER_OK;
}

static int poll(void *state) {
    struct disk *disk = state;
    struct io *io = disk->head;
    disk->head = disk->tail = NULL;
    /* A device may answer out of order: a read can overtake a write. */
    if (disk->reverse) {
        struct io *reversed = NULL;
        while (io != NULL) {
            struct io *next = io->next;
            io->next = reversed;
            reversed = io;
            io = next;
        }
        io = reversed;
    }
    while (io != NULL) {
        struct io *next = io->next;
        if (io->operation == BLOCK_DEVICE_READ)
            memcpy(io->data, disk->bytes + io->sector * 512, io->length);
        else if (io->operation == BLOCK_DEVICE_WRITE && !disk->fail_write)
            memcpy(disk->bytes + io->sector * 512, io->data, io->length);
        int result = io->operation == BLOCK_DEVICE_WRITE && disk->fail_write
                         ? AETHER_FAULT
                         : AETHER_OK;
        io->complete(io->context, result, io->data,
                     result == AETHER_OK ? io->length : 0);
        free(io);
        io = next;
    }
    return AETHER_OK;
}
static bool busy(const void *state) {
    return ((const struct disk *)state)->head != NULL;
}
static void stop(void *state) {
    struct disk *disk = state;
    while (disk->head != NULL) {
        struct io *io = disk->head;
        disk->head = io->next;
        io->complete(io->context, AETHER_CLOSED, NULL, 0);
        free(io);
    }
    disk->tail = NULL;
}
static const struct block_device_ops operations = {
    .submit = submit, .poll = poll, .busy = busy, .stop = stop};
int virtio_block_open(struct block_device *device, aether_handle_t authority,
                      const struct aether_device_info *info) {
    (void)device;
    (void)authority;
    (void)info;
    return AETHER_NOT_FOUND;
}

struct result {
    unsigned int calls;
    int status;
    uint32_t length;
    unsigned char bytes[16384];
};
static void completed(void *context, int status, void *data, uint32_t length) {
    struct result *result = context;
    ++result->calls;
    result->status = status;
    result->length = length;
    if (data != NULL)
        memcpy(result->bytes, data, length);
}
static void read_block(struct block_device *device, unsigned int block,
                       struct result *result) {
    *result = (struct result){0};
    assert(block_device_submit(device, BLOCK_DEVICE_READ, block * 8, NULL, 4096,
                               result, completed) == AETHER_OK);
}

int main(void) {
    struct disk disk = {0};
    memset(disk.bytes, 0x11, sizeof(disk.bytes));
    struct block_device device = {.ops = &operations,
                                  .state = &disk,
                                  .info = {.sectors = 32, .max_transfer = 4096},
                                  .cache_limit = 4200};
    struct result first, second, write, third;
    read_block(&device, 0, &first);
    assert(first.calls == 0 && block_device_busy(&device));
    assert(block_device_poll(&device) == AETHER_OK);
    assert(first.calls == 1 && first.status == AETHER_OK && disk.reads == 1);
    read_block(&device, 0, &second);
    assert(second.calls == 0 && disk.reads == 1 && block_device_busy(&device));
    unsigned char data[16384];
    memset(data, 0x22, sizeof(data));
    write = (struct result){0};
    assert(block_device_submit(&device, BLOCK_DEVICE_WRITE, 1, data, 512,
                               &write, completed) == AETHER_OK);
    read_block(&device, 0, &third);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(second.calls == 1 && second.bytes[512] == 0x11);
    assert(third.calls == 1 && third.bytes[512] == 0x22);
    assert(write.calls == 1 && disk.reads == 2);
    /* One-entry budget evicts the old block without a fixed entry array. */
    read_block(&device, 1, &first);
    assert(block_device_poll(&device) == AETHER_OK);
    size_t before = large_allocations;
    read_block(&device, 0, &first);
    assert(disk.reads == 4);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(large_allocations == before);
    /* An in-flight old read cannot repopulate a block invalidated by write. */
    read_block(&device, 2, &first);
    assert(block_device_submit(&device, BLOCK_DEVICE_WRITE, 16, data, 4096,
                               &write, completed) == AETHER_OK);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(first.bytes[0] == 0x11);
    read_block(&device, 2, &first);
    assert(disk.reads == 5);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(first.bytes[0] == 0x22);
    /* OOM bypasses the cache and preserves asynchronous completion. */
    fail_allocation = true;
    read_block(&device, 2, &first);
    assert(first.calls == 0 && disk.reads == 6);
    assert(block_device_poll(&device) == AETHER_OK);
    fail_allocation = false;
    disk.reject = true;
    first = (struct result){0};
    assert(block_device_submit(&device, BLOCK_DEVICE_READ, 24, NULL, 4096,
                               &first, completed) == AETHER_OK);
    assert(first.calls == 0 && block_device_busy(&device));
    assert(block_device_poll(&device) == AETHER_OK && first.calls == 0);
    disk.reject = false;
    assert(block_device_poll(&device) == AETHER_OK && first.calls == 0);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(first.calls == 1 && first.status == AETHER_OK);
    disk.reject = true;
    /* Stop completes both native and cached pending reads exactly once. */
    read_block(&device, 2, &first);
    read_block(&device, 3, &second);
    block_device_stop(&device);
    assert(first.calls == 1 && first.status == AETHER_CLOSED);
    assert(second.calls == 1 && second.status == AETHER_CLOSED);
    assert(allocations == 0);
    disk.reject = false;
    device =
        (struct block_device){.ops = &operations,
                              .state = &disk,
                              .info = {.sectors = 32, .max_transfer = 4096},
                              .cache_limit = 4200};
    memset(disk.bytes, 0x33, 4096);
    memset(disk.bytes + 4096, 0x44, 4096);
    read_block(&device, 0, &first);
    assert(block_device_poll(&device) == AETHER_OK);
    read_block(&device, 0, &second);
    read_block(&device, 1, &third);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(second.calls == 1 && second.bytes[0] == 0x33);
    assert(third.calls == 1 && third.bytes[0] == 0x44);
    block_device_stop(&device);
    assert(allocations == 0);
    device =
        (struct block_device){.ops = &operations,
                              .state = &disk,
                              .info = {.sectors = 32, .max_transfer = 16384},
                              .cache_limit = 20000};
    unsigned int reads = disk.reads;
    first = (struct result){0};
    assert(block_device_submit(&device, BLOCK_DEVICE_READ, 0, NULL, 16384,
                               &first, completed) == AETHER_OK);
    assert(first.calls == 0);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(first.length == 16384 && disk.reads == reads + 1);
    read_block(&device, 2, &second);
    third = (struct result){0};
    assert(block_device_submit(&device, BLOCK_DEVICE_READ, 0, NULL, 16384,
                               &third, completed) == AETHER_OK);
    assert(third.calls == 0 && disk.reads == reads + 1);
    memset(data, 0x55, sizeof(data));
    assert(block_device_submit(&device, BLOCK_DEVICE_WRITE, 17, data, 512,
                               &write, completed) == AETHER_OK);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(third.length == 16384 && third.bytes[17 * 512] == 0x22);
    read_block(&device, 2, &second);
    assert(disk.reads == reads + 2);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(second.bytes[512] == 0x55);
    /* A mixed hit/miss run reaches the device and refills the missing block. */
    read_block(&device, 0, &second);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(disk.reads == reads + 2);
    /* Failed writes must not populate the cache with uncommitted data. */
    disk.fail_write = true;
    write = (struct result){0};
    assert(block_device_submit(&device, BLOCK_DEVICE_WRITE, 0, data, 4096,
                               &write, completed) == AETHER_OK);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(write.calls == 1 && write.status == AETHER_FAULT);
    disk.fail_write = false;
    read_block(&device, 0, &second);
    assert(disk.reads == reads + 3);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(second.bytes[0] == disk.bytes[0] && second.bytes[0] != data[0]);
    /* A read that overtakes an in-flight write sees old data and is not kept,
     * or a later read-modify-write would undo the write. */
    memset(data, 0x66, sizeof(data));
    disk.reverse = true;
    write = (struct result){0};
    assert(block_device_submit(&device, BLOCK_DEVICE_WRITE, 0, data, 4096,
                               &write, completed) == AETHER_OK);
    read_block(&device, 0, &second);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(write.calls == 1 && second.calls == 1 && second.bytes[0] != 0x66);
    disk.reverse = false;
    read_block(&device, 0, &second);
    assert(block_device_poll(&device) == AETHER_OK);
    assert(second.calls == 1 && second.bytes[0] == 0x66);
    block_device_stop(&device);
    assert(allocations == 0);
    puts("block cache: hits, partial writes, LRU, stale reads, OOM and stop "
         "passed");
    return 0;
}
