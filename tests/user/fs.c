#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/fs.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

/* The kernel hands out addresses from half the user limit upwards, so a fixed
 * one has to stay below that: a 32-bit port's limit is a gigabyte. */
#define BUFFER_ADDRESS UINT64_C(0x10000000)

static aether_handle_t queue;
static const struct aether_queue_header *mapping;
static aether_handle_t memory;
static aether_handle_t session;
static uint64_t cookie = 1;

static int receive(aether_handle_t *capability, uint32_t *length) {
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(6000000000);
    for (;;) {
        struct aether_completion completion;
        int result =
            aether_queue_receive(queue, mapping, &completion, capability);
        if (result == AETHER_OK) {
            struct aether_fs_control control;
            if (completion.cookie != cookie ||
                aether_fs_decode(&completion, &control) != AETHER_OK ||
                control.length > AETHER_FS_MAX_TRANSFER)
                return AETHER_INVALID;
            *length = (uint32_t)control.length;
            return control.status;
        }
        if (result != AETHER_BUSY ||
            aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return result;
        (void)aether_queue_wait(queue, mapping, (uint64_t)deadline);
    }
}

static int request(uint32_t operation, uint64_t inode, uint64_t offset,
                   uint64_t memory_offset, uint32_t *length) {
    ++cookie;
    int result = aether_fs_request(
        session, operation, inode, offset,
        operation == AETHER_FS_CLOSE ? 0 : memory,
        operation == AETHER_FS_CLOSE ? 0 : memory_offset,
        operation == AETHER_FS_CLOSE ? 0 : AETHER_FS_MAX_TRANSFER, cookie);
    if (result != AETHER_OK)
        return result;
    aether_handle_t capability;
    result = receive(&capability, length);
    return result != AETHER_OK ? result
           : capability == 0   ? AETHER_OK
                               : AETHER_INVALID;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    int64_t endpoint =
        ambus_resolve(bootstrap->endpoint, "fs/0", UINT64_C(5000000000));
    if (endpoint < 0)
        return (int)endpoint;
    int64_t handle = aether_queue_create(32);
    if (handle < 0)
        return (int)handle;
    queue = (uint64_t)handle;
    int64_t address = aether_queue_map(queue, 0, 0);
    if (address < 0)
        return (int)address;
    mapping = (const struct aether_queue_header *)(uintptr_t)address;
    int result = AETHER_OK;
    handle = aether_channel_create(queue);
    if (handle < 0)
        return (int)handle;
    result = aether_fs_connect((uint64_t)endpoint, (uint64_t)handle, cookie);
    if (result != AETHER_OK)
        return result;
    uint32_t length;
    result = receive(&session, &length);
    if (result != AETHER_OK || session == 0)
        return result != AETHER_OK ? result : AETHER_INVALID;
    handle = aether_memory_create(AETHER_FS_MAX_TRANSFER + 4096,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return (int)handle;
    memory = (uint64_t)handle;
    result = aether_map_fixed(0, BUFFER_ADDRESS, memory, 0,
                              AETHER_FS_MAX_TRANSFER + 4096,
                              AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (result != AETHER_OK)
        return result;
    uint8_t *buffer = (void *)BUFFER_ADDRESS;
    memcpy(buffer, "payload", 8);
    result = request(AETHER_FS_LOOKUP, 2, 0, 0, &length);
    if (result != AETHER_OK || length != sizeof(struct aether_fs_stat))
        return result != AETHER_OK ? result : AETHER_INVALID;
    struct aether_fs_stat stat;
    memcpy(&stat, buffer, sizeof(stat));
    if (stat.size != 400000 || (stat.mode & 0170000) != 0100000)
        return AETHER_INVALID;
    const uint64_t positions[] = {0, 262130, 399999, 400000};
    for (size_t position = 0; position < sizeof(positions) / sizeof(*positions);
         ++position) {
        uint64_t offset = positions[position];
        uint64_t memory_offset = position == 1 ? 13 : 0;
        result =
            request(AETHER_FS_READ, stat.inode, offset, memory_offset, &length);
        uint64_t expected = stat.size - offset;
        if (expected > AETHER_FS_MAX_TRANSFER)
            expected = AETHER_FS_MAX_TRANSFER;
        if (result != AETHER_OK || length != expected)
            return result != AETHER_OK ? result : AETHER_INVALID;
        for (uint32_t index = 0; index < length; ++index) {
            if (buffer[memory_offset + index] !=
                (uint8_t)((offset + index) * 29U + 7U))
                return AETHER_FAULT;
        }
    }
    uint64_t offset = 0;
    bool found = false;
    for (unsigned int entry = 0; entry < 32; ++entry) {
        result = request(AETHER_FS_READDIR, 2, offset, 0, &length);
        if (result != AETHER_OK)
            return result;
        if (length == 0)
            break;
        if (length % sizeof(struct aether_fs_dirent) != 0)
            return AETHER_INVALID;
        for (size_t index = 0; index < length;
             index += sizeof(struct aether_fs_dirent)) {
            struct aether_fs_dirent directory;
            memcpy(&directory, buffer + index, sizeof(directory));
            if (directory.next <= offset || directory.name_length == 0 ||
                directory.name_length > AETHER_FS_NAME_MAX)
                return AETHER_INVALID;
            if (directory.inode == stat.inode)
                found = true;
            offset = directory.next;
        }
    }
    if (!found)
        return AETHER_NOT_FOUND;
    memcpy(buffer, "link", 5);
    result = request(AETHER_FS_LOOKUP, 2, 0, 0, &length);
    if (result != AETHER_OK)
        return result;
    memcpy(&stat, buffer, sizeof(stat));
    result = request(AETHER_FS_READ, stat.inode, 0, 0, &length);
    if (result != AETHER_OK || length != 7 || buffer[0] != 'p' ||
        buffer[6] != 'd')
        return AETHER_FAULT;
    result = request(AETHER_FS_CLOSE, 0, 0, 0, &length);
    if (result != AETHER_OK)
        return result;
    const char success[] = "fs: ext2 lookup/read/readdir/symlink passed";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return AETHER_OK;
}
