#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/fs.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

#define SAMPLE_BYTES 65536U
static struct fs_session fs;

static int request(uint32_t operation, uint64_t inode, uint64_t offset,
                   uint32_t memory_offset, uint32_t *length) {
    return fs_control(&fs,
                      &(struct fs_command){.operation = operation,
                                           .inode = inode,
                                           .position = offset,
                                           .start = memory_offset,
                                           .length = SAMPLE_BYTES},
                      length);
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    int result =
        fs_connect(&fs, bootstrap->endpoint, "fs/0", 0, SAMPLE_BYTES + 13);
    if (result)
        return result;
    uint32_t length;
    uint8_t *buffer = device_window(fs.window, 0, SAMPLE_BYTES + 13);
    if (!buffer)
        return AETHER_INVALID;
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
        uint32_t memory_offset = position == 1 ? 13 : 0;
        result = request(AETHER_FS_FETCH, stat.inode, offset, memory_offset,
                         &length);
        uint64_t expected = stat.size - offset;
        if (expected > SAMPLE_BYTES)
            expected = SAMPLE_BYTES;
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
    for (;;) {
        result = request(AETHER_FS_ENUMERATE, 2, offset, 0, &length);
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
    result = request(AETHER_FS_FETCH, stat.inode, 0, 0, &length);
    if (result != AETHER_OK || length != 7 || buffer[0] != 'p' ||
        buffer[6] != 'd')
        return AETHER_FAULT;
    device_disconnect(&fs.device);
    const char success[] = "fs: ext2 lookup/read/readdir/symlink passed";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return AETHER_OK;
}
