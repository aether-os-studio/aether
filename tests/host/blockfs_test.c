#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/block/libblockfs/ext2.c"

void *ucalloc(size_t n, size_t size) { return calloc(n, size); }

static unsigned int reads, completed;
static uint64_t expected_sector;
static uint8_t payload[8192];

static int read_run(void *disk, uint64_t sector, uint32_t length, void *context,
                    blockfs_io_done done) {
    (void)disk;
    assert(sector == expected_sector);
    assert(length == sizeof(payload));
    ++reads;
    done(context, AETHER_OK, payload, length);
    return AETHER_OK;
}

static void complete(void *context, int result, uint32_t length) {
    (void)context;
    assert(result == AETHER_OK && length == sizeof(payload));
    ++completed;
}

static void boundary(uint32_t block_size, unsigned int depth, uint32_t entry) {
    struct blockfs fs = {.block_size = block_size,
                         .read = read_run,
                         .transfer_size = sizeof(payload)};
    struct blockfs_request request = {.fs = &fs,
                                      .done = complete,
                                      .busy = true,
                                      .operation = AETHER_FS_FETCH};
    uint64_t logical = 12, span = block_size / 4;
    for (unsigned int level = 1; level < depth; ++level) {
        logical += span;
        span *= block_size / 4;
    }
    logical += entry;
    request.position = logical * block_size;
    request.stat.size = request.position + sizeof(payload);
    uint8_t output[sizeof(payload)] = {0};
    request.output = output;
    request.capacity = sizeof(output);
    request.pointers[11 + depth] = 10;
    for (unsigned int level = 0; level < depth; ++level) {
        request.indirect_cache_block[level] = 10 + level;
        if (level + 1 < depth) {
            put32(request.indirect_cache[level], 11 + level);
            put32(request.indirect_cache[level] + 4, 13);
        } else {
            for (unsigned int index = 0; index < sizeof(payload) / block_size;
                 ++index)
                put32(request.indirect_cache[level] + (entry + index) * 4,
                      100 + index);
        }
    }
    request.indirect_cache_block[3] = 13;
    put32(request.indirect_cache[3] + 4, 13);
    expected_sector = 100 * (block_size / 512);
    unsigned int before = completed;
    next_content(&request);
    assert(completed == before + 1 && !request.busy);
    assert(memcmp(output, payload, sizeof(output)) == 0);
}

static uint8_t metadata[257 * 4096];
static struct {
    bool active, writing;
    uint64_t sector;
    uint32_t length;
    uint8_t bytes[4096];
    void *context;
    blockfs_io_done done;
} pending_io;
static unsigned int meta_reads, meta_writes, meta_flushes, meta_done;
static unsigned int meta_submissions, reject_submission;
static int meta_result;

static int metadata_submit(uint64_t sector, uint32_t length, const void *bytes,
                           void *context, blockfs_io_done done) {
    assert(!pending_io.active && length <= 4096);
    if (++meta_submissions == reject_submission)
        return AETHER_FAULT;
    pending_io.active = true;
    pending_io.writing = bytes != NULL;
    pending_io.sector = sector;
    pending_io.length = length;
    pending_io.context = context;
    pending_io.done = done;
    if (bytes != NULL)
        memcpy(pending_io.bytes, bytes, length);
    return AETHER_OK;
}

static int metadata_read(void *disk, uint64_t sector, uint32_t length,
                         void *context, blockfs_io_done done) {
    (void)disk;
    ++meta_reads;
    return metadata_submit(sector, length, NULL, context, done);
}

static int metadata_write(void *disk, uint64_t sector, uint32_t length,
                          const void *bytes, void *context,
                          blockfs_io_done done) {
    (void)disk;
    ++meta_writes;
    return metadata_submit(sector, length, bytes, context, done);
}

static int metadata_flush(void *disk, void *context, blockfs_io_done done) {
    (void)disk;
    ++meta_flushes;
    return metadata_submit(0, 0, NULL, context, done);
}

static void metadata_complete(void *context, int result, uint32_t length) {
    (void)context;
    assert(meta_done++ == 0 && length == 0);
    meta_result = result;
}

static void metadata_poll(int result) {
    assert(pending_io.active);
    blockfs_io_done done = pending_io.done;
    void *context = pending_io.context;
    uint32_t length = pending_io.length;
    size_t offset = pending_io.sector * 512;
    assert(offset + length <= sizeof(metadata));
    if (result == AETHER_OK && pending_io.writing)
        memcpy(metadata + offset, pending_io.bytes, length);
    pending_io.active = false;
    done(context, result, metadata + offset, length);
}

static struct blockfs metadata_fs(uint32_t block_size) {
    static struct blockfs_group groups[8];
    memset(groups, 0, sizeof(groups));
    assert(!pending_io.active);
    memset(metadata, 0xa5, sizeof(metadata));
    meta_reads = meta_writes = meta_flushes = meta_done = meta_submissions = 0;
    reject_submission = 0;
    struct blockfs fs = {.read = metadata_read,
                         .write = metadata_write,
                         .flush = metadata_flush,
                         .block_size = block_size,
                         .group = groups,
                         .groups = sizeof(groups) / sizeof(*groups),
                         .blocks_per_group = 32,
                         .gdt_blocks = 1,
                         .first_block = block_size == 1024 ? 1 : 0};
    fs.blocks = fs.first_block + 8 * 32;
    for (uint32_t group = 0; group < fs.groups; ++group) {
        fs.group[group].free_blocks = 10 + group;
        fs.group[group].free_inodes = 2 + group;
        fs.free_blocks += fs.group[group].free_blocks;
        fs.free_inodes += fs.group[group].free_inodes;
    }
    return fs;
}

static void counters_changed(struct blockfs_request *request, int result) {
    (void)request;
    assert(result == AETHER_OK && !pending_io.active && meta_done == 0);
}

static void prepare_counters(struct blockfs_request *request) {
    --request->fs->free_blocks;
    --request->fs->group[0].free_blocks;
    write_counts(request, counters_changed);
    --request->fs->free_inodes;
    --request->fs->group[2].free_inodes;
    write_counts(request, counters_changed);
    assert(request->counts_dirty && meta_reads == 0 && meta_writes == 0);
}

static void test_counters(uint32_t block_size, int operation_result) {
    struct blockfs fs = metadata_fs(block_size);
    struct blockfs_request request = {
        .fs = &fs, .done = metadata_complete, .busy = true, .mutating = true};
    prepare_counters(&request);
    finish(&request, operation_result);
    while (pending_io.active) {
        assert(meta_done == 0 && request.busy);
        metadata_poll(AETHER_OK);
    }
    assert(meta_done == 1 && !request.busy && meta_result == operation_result);
    assert(meta_reads == 5 && meta_writes == 10);
    assert(meta_flushes == (operation_result == AETHER_OK ? 1U : 0U));
    for (uint32_t copy = 0; copy < fs.groups; ++copy) {
        if (!backup_group(&fs, copy))
            continue;
        uint32_t start = group_start(&fs, copy);
        size_t sb = copy == 0 ? 1024 : (size_t)start * block_size;
        assert(le32(metadata + sb + SUPERBLOCK_FREE_BLOCKS) == fs.free_blocks);
        assert(le32(metadata + sb + SUPERBLOCK_FREE_INODES) == fs.free_inodes);
        assert(le16(metadata + sb + SUPERBLOCK_GROUP_NR) == copy);
        size_t gdt = (size_t)(start + 1) * block_size;
        for (uint32_t group = 0; group < fs.groups; ++group) {
            const uint8_t *entry = metadata + gdt + group * GROUP_SIZE;
            assert(le16(entry + GROUP_FREE_BLOCKS) ==
                   fs.group[group].free_blocks);
            assert(le16(entry + GROUP_FREE_INODES) ==
                   fs.group[group].free_inodes);
            assert(entry[20] == 0xa5);
        }
    }
}

static void test_counter_failure(unsigned int failing, bool submission) {
    struct blockfs fs = metadata_fs(4096);
    struct blockfs_request request = {
        .fs = &fs, .done = metadata_complete, .busy = true, .mutating = true};
    prepare_counters(&request);
    if (submission)
        reject_submission = failing;
    complete_mutation(&request, AETHER_OK);
    unsigned int completed_io = 0;
    while (pending_io.active)
        metadata_poll(!submission && ++completed_io == failing ? AETHER_FAULT
                                                               : AETHER_OK);
    assert(meta_done == 1 && meta_result == AETHER_FAULT && !request.busy);
}

static void search_finished(struct blockfs_request *request, int result) {
    finish(request, result);
}

static void test_full_groups(bool inode) {
    struct blockfs fs = metadata_fs(4096);
    for (uint32_t group = 0; group < fs.groups; ++group) {
        fs.group[group].free_blocks = fs.group[group].free_inodes = 0;
        fs.group[group].block_bitmap = 10 + group;
        fs.group[group].inode_bitmap = 20 + group;
    }
    for (unsigned int available = 0; available < 2; ++available) {
        struct blockfs_request request = {.fs = &fs,
                                          .done = metadata_complete,
                                          .busy = true,
                                          .alloc_resume = search_finished};
        meta_done = meta_reads = meta_submissions = 0;
        fs.group[7].free_blocks = fs.group[7].free_inodes = available;
        if (inode)
            inode_searched(&request, AETHER_OK);
        else
            alloc_searched(&request, AETHER_OK);
        if (available) {
            assert(meta_done == 0 && meta_reads == 1 &&
                   request.alloc_group == 7);
            assert(pending_io.sector == (uint64_t)(inode ? 27 : 17) * 8);
            metadata_poll(AETHER_FAULT);
            assert(meta_result == AETHER_FAULT);
        } else {
            assert(meta_reads == 0 && meta_result == AETHER_NO_SPACE);
        }
        assert(meta_done == 1);
    }
}

static void test_unlink_nonempty_directory(void) {
    struct blockfs fs = metadata_fs(1024);
    fs.inodes = fs.inodes_per_group = 16;
    fs.inode_size = 128;
    fs.group[0].inode_table = 5;
    uint32_t child = 3, parent_block = 10, child_block = 11;
    uint8_t *inode = metadata + 5 * fs.block_size + (child - 1) * fs.inode_size;
    memset(inode, 0, fs.inode_size);
    put16(inode, 0040755);
    put32(inode + 4, fs.block_size);
    put32(inode + 40, child_block);
    dirent_write(&fs, metadata + parent_block * fs.block_size, 0, child,
                 DIR_TYPE_DIRECTORY, "tmp", 3, fs.block_size);
    dirent_write(&fs, metadata + child_block * fs.block_size, 0, 4,
                 DIR_TYPE_FILE, "file", 4, fs.block_size);
    struct blockfs_request request = {.fs = &fs,
                                      .done = metadata_complete,
                                      .busy = true,
                                      .mutating = true,
                                      .entry_inode = child,
                                      .entry_block = parent_block,
                                      .entry_rec_len = fs.block_size,
                                      .name_length = 3};
    memcpy(request.name, "tmp", 3);
    unlink_looked(&request, AETHER_OK);
    while (pending_io.active)
        metadata_poll(AETHER_OK);
    assert(meta_done == 1 && meta_result == AETHER_FS_NOT_EMPTY);
    assert(meta_writes == 0 &&
           le32(metadata + parent_block * fs.block_size) == child);
}

int main(void) {
    memset(payload, 0x5a, sizeof(payload));
    for (unsigned int depth = 1; depth <= 3; ++depth) {
        boundary(1024, depth, 0);
        boundary(1024, depth, 17);
        boundary(4096, depth, 0);
        boundary(4096, depth, 17);
    }
    assert(reads == 12 && completed == 12);
    test_counters(1024, AETHER_OK);
    test_counters(4096, AETHER_OK);
    test_counters(4096, AETHER_DENIED);
    for (unsigned int failure = 1; failure <= 16; ++failure) {
        test_counter_failure(failure, false);
        test_counter_failure(failure, true);
    }
    test_full_groups(false);
    test_full_groups(true);
    test_unlink_nonempty_directory();
    puts("blockfs: contiguous reads preserve indirect range boundaries");
    puts("blockfs: batched counters preserve backups, flushes and failures");
    return 0;
}
