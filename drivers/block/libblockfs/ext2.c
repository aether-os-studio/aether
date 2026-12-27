#include <blockfs.h>
#include <aether/string.h>
#include <aether/umalloc.h>
#include <stddef.h>

/* SUPERBLOCK reads the primary superblock, SUPERBLOCK_WRITE puts a 1024 byte
   copy of it back; both carry a payload shorter than a block. CONTENT_RUN is
   one transfer carrying several consecutive data blocks. */
enum state {
    SUPERBLOCK,
    SUPERBLOCK_WRITE,
    INODE,
    INDIRECT,
    CONTENT,
    CONTENT_RUN,
    STEP,
    FLUSH
};

/* File types stored in a directory entry once the filetype feature is on. */
#define DIR_TYPE_FILE 1U
#define DIR_TYPE_DIRECTORY 2U
#define DIR_TYPE_SOCKET 6U
#define DIR_TYPE_SYMLINK 7U

/* Largest byte offset a request may name.  Files stay inside a 32 bit i_size
   so i_size_high never has to be filled in. */
#define FILE_SIZE_MAX UINT32_MAX

/* Field offsets inside a group descriptor as it appears on disk. */
#define GROUP_BLOCK_BITMAP 0U
#define GROUP_INODE_BITMAP 4U
#define GROUP_INODE_TABLE 8U
#define GROUP_FREE_BLOCKS 12U
#define GROUP_FREE_INODES 14U
#define GROUP_USED_DIRS 16U
#define GROUP_SIZE 32U

/* Superblock field offsets used by the write path. */
#define SUPERBLOCK_FREE_BLOCKS 12U
#define SUPERBLOCK_FREE_INODES 16U
#define SUPERBLOCK_WTIME 48U
#define SUPERBLOCK_GROUP_NR 90U

static uint16_t le16(const uint8_t *bytes) {
    return (uint16_t)((uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8));
}

static uint32_t le32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void put16(uint8_t *bytes, uint16_t value) {
    bytes[0] = (uint8_t)(value & 0xffU);
    bytes[1] = (uint8_t)((value >> 8) & 0xffU);
}

static void put32(uint8_t *bytes, uint32_t value) {
    bytes[0] = (uint8_t)(value & 0xffU);
    bytes[1] = (uint8_t)((value >> 8) & 0xffU);
    bytes[2] = (uint8_t)((value >> 16) & 0xffU);
    bytes[3] = (uint8_t)((value >> 24) & 0xffU);
}

/* ------------------------------------------------------------ declarations */

static void received(void *context, int result, void *data, uint32_t length);

static void finish(struct blockfs_request *request, int result);
static void mutated(struct blockfs_request *request, int result);
static void complete_mutation(struct blockfs_request *request, int result);
static void write_counts_now(struct blockfs_request *request,
                             blockfs_resume resume);

static void read_block(struct blockfs_request *request, uint32_t block,
                       enum state state);
static void read_into(struct blockfs_request *request, uint32_t block,
                      uint8_t *target, blockfs_resume resume);
static void write_block(struct blockfs_request *request, uint32_t block,
                        const uint8_t *source, blockfs_resume resume);

static void get_inode(struct blockfs_request *request);
static void next_content(struct blockfs_request *request);
static void follow(struct blockfs_request *request, uint32_t block);
static void content(struct blockfs_request *request, const uint8_t *bytes);
static int parse_superblock(struct blockfs *fs, const uint8_t *bytes);
static void mount_gdt_start(struct blockfs_request *request);
static void parse_inode(struct blockfs_request *request, const uint8_t *bytes);
static void parse_inode_mutation(struct blockfs_request *request,
                                 uint32_t type);

static void write_inode(struct blockfs_request *request, uint32_t inode,
                        const struct aether_fs_stat *stat,
                        const uint32_t *pointers, bool deleted,
                        blockfs_resume resume);
static void load_inode(struct blockfs_request *request, uint32_t inode,
                       blockfs_resume resume);
static void write_counts(struct blockfs_request *request,
                         blockfs_resume resume);
static void bitmap_update(struct blockfs_request *request, uint32_t block,
                          uint32_t index, bool value, blockfs_resume resume);
static void alloc_block(struct blockfs_request *request, blockfs_resume resume);
static void alloc_inode(struct blockfs_request *request, blockfs_resume resume);
static void alloc_searched(struct blockfs_request *request, int result);
static void inode_searched(struct blockfs_request *request, int result);
static void free_block(struct blockfs_request *request, uint32_t block,
                       blockfs_resume resume);
static void free_inode(struct blockfs_request *request, uint32_t inode,
                       blockfs_resume resume);

static void map_start(struct blockfs_request *request, uint64_t logical,
                      bool create);
static void map_step(struct blockfs_request *request);
static void tree_free(struct blockfs_request *request, uint32_t block,
                      uint32_t level);
static void tree_run(struct blockfs_request *request, int result);
static void dir_lookup_step(struct blockfs_request *request);
static void release_start(struct blockfs_request *request, uint32_t keep,
                          blockfs_resume resume);
static void dir_lookup(struct blockfs_request *request, blockfs_resume resume);
static void dir_lookup_mapped(struct blockfs_request *request, int result);
static void dir_insert(struct blockfs_request *request, uint32_t inode,
                       uint32_t type, blockfs_resume resume);
static void rename_begin(struct blockfs_request *request);
static void rename_source_looked(struct blockfs_request *request, int result);
static void rename_child_loaded(struct blockfs_request *request, int result);
static void rename_target_looked(struct blockfs_request *request, int result);
static void rename_replaced_loaded(struct blockfs_request *request, int result);
static void rename_decide(struct blockfs_request *request, uint32_t replaced);
static void rename_decide_empty(struct blockfs_request *request, int result);
static void rename_insert(struct blockfs_request *request);
static void rename_clear_replaced(struct blockfs_request *request, int result);
static void rename_replaced_stripped(struct blockfs_request *request,
                                     int result);
static void rename_replaced_released(struct blockfs_request *request,
                                     int result);
static void rename_replaced_written(struct blockfs_request *request,
                                    int result);
static void rename_replaced_freed(struct blockfs_request *request, int result);
static void rename_insert_here(struct blockfs_request *request);
static void rename_inserted(struct blockfs_request *request, int result);
static void rename_source_found_again(struct blockfs_request *request,
                                      int result);
static void rename_clear_source(struct blockfs_request *request, int result);
static void rename_source_cleared(struct blockfs_request *request, int result);
static void rename_dotted_found(struct blockfs_request *request, int result);
static void rename_clear_dotted(struct blockfs_request *request, int result);
static void rename_dotted_stripped(struct blockfs_request *request, int result);
static void rename_dotted_written(struct blockfs_request *request, int result);
static void rename_write_parents(struct blockfs_request *request, int result);
static void rename_source_written(struct blockfs_request *request, int result);
static void rename_finished(struct blockfs_request *request, int result);

static bool dirent_read(struct blockfs *fs, const uint8_t *bytes,
                        uint32_t offset, uint32_t available, uint32_t *rec_len,
                        uint32_t *inode, uint32_t *name_length, uint8_t *type);
static uint32_t dirent_size(uint32_t name_length);
static void dirent_write(struct blockfs *fs, uint8_t *bytes, uint32_t offset,
                         uint32_t inode, uint32_t type, const char *name,
                         uint32_t name_length, uint32_t rec_len);

/* ---------------------------------------------------------------- helpers */

static void finish(struct blockfs_request *request, int result) {
    if (request->counts_dirty) {
        complete_mutation(request, result);
        return;
    }
    blockfs_done done = request->done;
    void *context = request->context;
    request->busy = false;
    request->step = NULL;
    done(context, result, result == AETHER_OK ? request->transferred : 0);
}

/* How much the device has to hand back for the transfer in flight. */
static uint32_t expected_length(struct blockfs_request *request) {
    if (request->state == SUPERBLOCK || request->state == SUPERBLOCK_WRITE)
        return 1024;
    if (request->state == FLUSH)
        return 0;
    if (request->state == CONTENT_RUN)
        return request->content_length;
    return request->fs->block_size;
}

/* The bytes of an indirect block this request has already read, or null. */
static const uint8_t *indirect_cache_get(struct blockfs_request *request,
                                         uint32_t block) {
    for (unsigned int slot = 0; slot < 4; ++slot)
        if (request->indirect_cache_block[slot] == block)
            return request->indirect_cache[slot];
    return NULL;
}

/* Keep an indirect block this request has just read. A block already kept is
   left where it is: two tables of one walk alternate, and moving either would
   make every other block of a run read it again. */
static void indirect_cache_put(struct blockfs_request *request, uint32_t block,
                               const uint8_t *bytes) {
    struct blockfs *fs = request->fs;
    if (block == 0 || fs->block_size > BLOCKFS_BLOCK_MAX)
        return;
    unsigned int slot = 0;
    for (; slot < 4; ++slot)
        if (request->indirect_cache_block[slot] == block)
            return;
    for (slot = 0; slot < 4; ++slot)
        if (request->indirect_cache_block[slot] == 0)
            break;
    if (slot == 4)
        slot = block & 3U;
    request->indirect_cache_block[slot] = block;
    memcpy(request->indirect_cache[slot], bytes, fs->block_size);
}

/* Every asynchronous completion lands here; request->state selects how the
   payload is read and request->step is the continuation that runs next. */
static void received(void *context, int result, void *data, uint32_t length) {
    struct blockfs_request *request = context;
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK || length != expected_length(request)) {
        finish(request, result != AETHER_OK ? result : AETHER_FAULT);
        return;
    }
    const uint8_t *bytes = data;
    switch ((enum state)request->state) {
    case SUPERBLOCK:
        result = parse_superblock(fs, bytes);
        if (result != AETHER_OK) {
            finish(request, result);
            return;
        }
        mount_gdt_start(request);
        return;
    case INODE:
        parse_inode(request, bytes + request->inode_offset);
        break;
    case INDIRECT: {
        indirect_cache_put(request, request->reading_block, bytes);
        uint32_t index = request->indirect[--request->depth];
        follow(request, le32(bytes + index * 4));
        break;
    }
    case CONTENT:
        content(request, bytes);
        break;
    case CONTENT_RUN:
        memcpy((uint8_t *)request->output + request->transferred, bytes,
               request->content_length);
        request->transferred += request->content_length;
        request->position += request->content_length;
        next_content(request);
        break;
    case STEP:
    case FLUSH:
        if (request->io != NULL) {
            memcpy(request->io, bytes, fs->block_size);
            request->io = NULL;
        }
        request->step(request, result);
        break;
    case SUPERBLOCK_WRITE:
        request->step(request, result);
        break;
    }
}

static void read_block(struct blockfs_request *request, uint32_t block,
                       enum state state) {
    struct blockfs *fs = request->fs;
    if (block >= fs->blocks) {
        finish(request, AETHER_INVALID);
        return;
    }
    request->state = (uint32_t)state;
    request->reading_block = block;
    int result = fs->read(fs->disk, (uint64_t)block * (fs->block_size / 512),
                          fs->block_size, request, received);
    if (result != AETHER_OK)
        finish(request, result);
}

/* Read one whole block into `target`. */
static void read_into(struct blockfs_request *request, uint32_t block,
                      uint8_t *target, blockfs_resume resume) {
    struct blockfs *fs = request->fs;
    if (block >= fs->blocks) {
        resume(request, AETHER_INVALID);
        return;
    }
    request->step = resume;
    request->io = target;
    request->state = (uint32_t)STEP;
    int result = fs->read(fs->disk, (uint64_t)block * (fs->block_size / 512),
                          fs->block_size, request, received);
    if (result != AETHER_OK) {
        request->io = NULL;
        resume(request, result);
    }
}

/* Write one contiguous range at an absolute sector.  The callback may run
   before this returns, so `source` has to stay valid until then. */
static void write_range(struct blockfs_request *request, uint64_t sector,
                        uint32_t length, const void *source,
                        blockfs_resume resume) {
    struct blockfs *fs = request->fs;
    if (fs->write == NULL) {
        resume(request, AETHER_DENIED);
        return;
    }
    request->step = resume;
    request->io = NULL;
    request->state = (uint32_t)STEP;
    int result = fs->write(fs->disk, sector, length, source, request, received);
    if (result != AETHER_OK)
        resume(request, result);
}

static void write_block(struct blockfs_request *request, uint32_t block,
                        const uint8_t *source, blockfs_resume resume) {
    struct blockfs *fs = request->fs;
    if (block >= fs->blocks) {
        resume(request, AETHER_INVALID);
        return;
    }
    write_range(request, (uint64_t)block * (fs->block_size / 512),
                fs->block_size, source, resume);
}

/* Write the 1024 byte superblock at an absolute sector.  It is shorter than a
   block whatever the block size is, so it needs a state of its own. */
static void write_superblock(struct blockfs_request *request, uint64_t sector,
                             blockfs_resume resume) {
    struct blockfs *fs = request->fs;
    if (fs->write == NULL) {
        resume(request, AETHER_DENIED);
        return;
    }
    request->step = resume;
    request->io = NULL;
    request->state = (uint32_t)SUPERBLOCK_WRITE;
    int result =
        fs->write(fs->disk, sector, 1024, fs->superblock, request, received);
    if (result != AETHER_OK)
        resume(request, result);
}

static void flushed(struct blockfs_request *request, int result) {
    request->mutating = false;
    mutated(request, result);
}

static void counts_committed(struct blockfs_request *request, int result) {
    complete_mutation(request, result == AETHER_OK ? request->completion_result
                                                   : result);
}

/* A mutating operation is not reported complete until everything it staged
   has reached the device. */
static void complete_mutation(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (request->counts_dirty) {
        request->counts_dirty = false;
        request->completion_result = result;
        write_counts_now(request, counts_committed);
        return;
    }
    if (result != AETHER_OK || !request->mutating) {
        finish(request, result);
        return;
    }
    request->mutating = false;
    if (fs->flush == NULL) {
        finish(request, AETHER_OK);
        return;
    }
    request->step = flushed;
    request->io = NULL;
    request->state = (uint32_t)FLUSH;
    int status = fs->flush(fs->disk, request, received);
    if (status != AETHER_OK)
        finish(request, status == AETHER_NOT_SUPPORTED ? AETHER_OK : status);
}

static void mutated(struct blockfs_request *request, int result) {
    complete_mutation(request, result);
}

/* -------------------------------------------------------------- layout */

static uint32_t group_start(struct blockfs *fs, uint32_t group) {
    return fs->first_block + group * fs->blocks_per_group;
}

static uint32_t group_blocks(struct blockfs *fs, uint32_t group) {
    uint32_t start = group_start(fs, group);
    uint32_t remaining = fs->blocks - start;
    return remaining < fs->blocks_per_group ? remaining : fs->blocks_per_group;
}

static uint32_t group_of_inode(struct blockfs *fs, uint32_t inode) {
    return (inode - 1) / fs->inodes_per_group;
}

static uint32_t inodes_in_group(struct blockfs *fs, uint32_t group) {
    uint32_t remaining = fs->inodes - group * fs->inodes_per_group;
    return remaining < fs->inodes_per_group ? remaining : fs->inodes_per_group;
}

/* Byte offset of `inode` inside its inode table block, plus that block. */
static int inode_location(struct blockfs *fs, uint32_t inode, uint32_t *offset,
                          uint32_t *block) {
    if (inode == 0 || inode > fs->inodes)
        return AETHER_NOT_FOUND;
    uint32_t group = group_of_inode(fs, inode);
    if (group >= fs->groups)
        return AETHER_INVALID;
    uint64_t table_size =
        ((uint64_t)fs->inodes_per_group * fs->inode_size + fs->block_size - 1) /
        fs->block_size;
    uint64_t table = fs->group[group].inode_table;
    if (table < fs->first_block || table >= fs->blocks ||
        table_size > fs->blocks - table)
        return AETHER_INVALID;
    uint64_t position =
        (uint64_t)((inode - 1) % fs->inodes_per_group) * fs->inode_size;
    uint64_t target = table + position / fs->block_size;
    if (target >= fs->blocks)
        return AETHER_INVALID;
    *offset = (uint32_t)(position % fs->block_size);
    *block = (uint32_t)target;
    return AETHER_OK;
}

static void bitmap_test_bit(const uint8_t *bitmap, uint32_t index,
                            bool *value) {
    *value = (bitmap[index / 8] & (uint8_t)(1U << (index % 8))) != 0;
}

static void bitmap_put(uint8_t *bitmap, uint32_t index, bool value) {
    uint8_t mask = (uint8_t)(1U << (index % 8));
    if (value)
        bitmap[index / 8] |= mask;
    else
        bitmap[index / 8] = (uint8_t)(bitmap[index / 8] & ~mask);
}

/* --------------------------------------------------------- directories */

static uint32_t dirent_size(uint32_t name_length) {
    return 8 + ((name_length + 3) & ~3U);
}

static bool name_equal(const uint8_t *bytes, const char *name,
                       uint32_t name_length) {
    for (uint32_t index = 0; index < name_length; ++index) {
        if (bytes[index] != (uint8_t)name[index])
            return false;
    }
    return true;
}

/* Parse one directory entry, rejecting anything malformed. */
static bool dirent_read(struct blockfs *fs, const uint8_t *bytes,
                        uint32_t offset, uint32_t available, uint32_t *rec_len,
                        uint32_t *inode, uint32_t *name_length, uint8_t *type) {
    if (available < 8)
        return false;
    uint32_t length = le16(bytes + offset + 4);
    uint32_t value = le32(bytes + offset);
    uint32_t name = fs->filetype ? bytes[offset + 6] : le16(bytes + offset + 6);
    if (length < 8 || length % 4 != 0 || length > available ||
        name > AETHER_FS_NAME_MAX || name > length - 8 || value > fs->inodes ||
        (value != 0 && name == 0))
        return false;
    for (uint32_t index = 0; index < name; ++index) {
        uint8_t character = bytes[offset + 8 + index];
        if (character == 0 || character == '/')
            return false;
    }
    uint8_t kind = fs->filetype ? bytes[offset + 7] : 0;
    if (kind > DIR_TYPE_SYMLINK)
        return false;
    *rec_len = length;
    *inode = value;
    *name_length = name;
    *type = kind;
    return true;
}

static void dirent_write(struct blockfs *fs, uint8_t *bytes, uint32_t offset,
                         uint32_t inode, uint32_t type, const char *name,
                         uint32_t name_length, uint32_t rec_len) {
    put32(bytes + offset, inode);
    put16(bytes + offset + 4, (uint16_t)rec_len);
    if (fs->filetype) {
        bytes[offset + 6] = (uint8_t)name_length;
        bytes[offset + 7] = (uint8_t)type;
    } else {
        put16(bytes + offset + 6, (uint16_t)name_length);
    }
    memset(bytes + offset + 8, 0, rec_len - 8);
    memcpy(bytes + offset + 8, name, name_length);
}

/* ------------------------------------------------------------- superblock */

static int parse_superblock(struct blockfs *fs, const uint8_t *bytes) {
    if (le16(bytes + 56) != 0xef53)
        return AETHER_NOT_FOUND;
    uint32_t revision = le32(bytes + 76);
    uint32_t log_size = le32(bytes + 24);
    if (revision > 1 || log_size > 2 || le32(bytes + 28) != log_size ||
        le16(bytes + 58) != 1 || (le32(bytes + 92) & 4U) != 0 ||
        (le32(bytes + 96) & ~2U) != 0 || (le32(bytes + 100) & ~3U) != 0)
        return AETHER_NOT_SUPPORTED;
    fs->block_size = 1024U << log_size;
    fs->inodes = le32(bytes);
    fs->blocks = le32(bytes + 4);
    fs->first_block = le32(bytes + 20);
    fs->blocks_per_group = le32(bytes + 32);
    fs->inodes_per_group = le32(bytes + 40);
    fs->inode_size = revision == 0 ? 128 : le16(bytes + 88);
    fs->filetype = (le32(bytes + 96) & 2U) != 0;
    fs->linux_ids = le32(bytes + 72) == 0;
    if (fs->inodes < 2 || fs->blocks <= fs->first_block ||
        fs->first_block != (fs->block_size == 1024 ? 1U : 0U) ||
        (uint64_t)fs->blocks * (fs->block_size / 512) > fs->sectors ||
        fs->blocks_per_group == 0 ||
        fs->blocks_per_group > fs->block_size * 8 ||
        fs->inodes_per_group == 0 ||
        fs->inodes_per_group > fs->block_size * 8 || fs->inode_size < 128 ||
        fs->inode_size > fs->block_size ||
        (fs->inode_size & (fs->inode_size - 1)) != 0)
        return AETHER_INVALID;
    fs->groups = (fs->blocks - fs->first_block - 1) / fs->blocks_per_group + 1;
    uint32_t inode_groups = (fs->inodes - 1) / fs->inodes_per_group + 1;
    fs->gdt_blocks =
        (uint32_t)(((uint64_t)fs->groups * GROUP_SIZE + fs->block_size - 1) /
                   fs->block_size);
    if (inode_groups != fs->groups ||
        fs->first_block + 1 + fs->gdt_blocks > fs->blocks)
        return AETHER_INVALID;
    fs->free_blocks = le32(bytes + SUPERBLOCK_FREE_BLOCKS);
    fs->free_inodes = le32(bytes + SUPERBLOCK_FREE_INODES);
    fs->first_ino = le32(bytes + 84);
    fs->reserved_blocks = le32(bytes + 8);
    fs->time = le32(bytes + SUPERBLOCK_WTIME);
    if (fs->first_ino < 11 || fs->first_ino > fs->inodes ||
        fs->free_blocks > fs->blocks || fs->free_inodes > fs->inodes ||
        fs->free_inodes < 1)
        return AETHER_INVALID;
    memcpy(fs->superblock, bytes, sizeof(fs->superblock));
    return AETHER_OK;
}

static void mount_gdt(struct blockfs_request *request, int result);

static void mount_gdt_start(struct blockfs_request *request) {
    struct blockfs *fs = request->fs;
    if (fs->groups == 0 || fs->gdt_blocks == 0 ||
        fs->gdt_blocks >= fs->blocks - fs->first_block ||
        fs->block_size > fs->transfer_size) {
        finish(request, AETHER_INVALID);
        return;
    }
    fs->group = ucalloc(fs->groups, sizeof(*fs->group));
    if (!fs->group) {
        finish(request, AETHER_NO_MEMORY);
        return;
    }
    request->index = 0;
    read_into(request, fs->first_block + 1, request->buffer_data, mount_gdt);
}

/* The group descriptor table is read once and kept in host order; every
   later reference goes through the cached copy. */
static void mount_gdt(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, AETHER_INVALID);
        return;
    }
    uint32_t per_block = fs->block_size / GROUP_SIZE;
    for (uint32_t slot = 0; slot < per_block; ++slot) {
        uint32_t group = request->index * per_block + slot;
        if (group >= fs->groups)
            break;
        const uint8_t *bytes = request->buffer_data + slot * GROUP_SIZE;
        fs->group[group] = (struct blockfs_group){
            .block_bitmap = le32(bytes + GROUP_BLOCK_BITMAP),
            .inode_bitmap = le32(bytes + GROUP_INODE_BITMAP),
            .inode_table = le32(bytes + GROUP_INODE_TABLE),
            .free_blocks = le16(bytes + GROUP_FREE_BLOCKS),
            .free_inodes = le16(bytes + GROUP_FREE_INODES),
            .used_dirs = le16(bytes + GROUP_USED_DIRS)};
    }
    request->index++;
    if (request->index < fs->gdt_blocks) {
        read_into(request, fs->first_block + 1 + request->index,
                  request->buffer_data, mount_gdt);
        return;
    }
    uint64_t table_size =
        ((uint64_t)fs->inodes_per_group * fs->inode_size + fs->block_size - 1) /
        fs->block_size;
    for (uint32_t group = 0; group < fs->groups; ++group) {
        const struct blockfs_group *descriptor = &fs->group[group];
        if (descriptor->block_bitmap < group_start(fs, group) ||
            descriptor->block_bitmap >= fs->blocks ||
            descriptor->inode_bitmap < group_start(fs, group) ||
            descriptor->inode_bitmap >= fs->blocks ||
            descriptor->inode_table < group_start(fs, group) ||
            descriptor->inode_table >= fs->blocks ||
            table_size > fs->blocks - descriptor->inode_table ||
            descriptor->free_blocks > group_blocks(fs, group) ||
            descriptor->free_inodes > inodes_in_group(fs, group) ||
            descriptor->used_dirs > inodes_in_group(fs, group)) {
            finish(request, AETHER_INVALID);
            return;
        }
    }
    fs->ready = true;
    finish(request, AETHER_OK);
}

/* -------------------------------------------------------------- inodes */

static void get_inode(struct blockfs_request *request) {
    uint32_t offset = 0;
    uint32_t block = 0;
    int result = inode_location(request->fs, request->inode, &offset, &block);
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->inode_offset = offset;
    read_block(request, block, INODE);
}

static bool inline_symlink(const struct blockfs_request *request) {
    return (request->stat.mode & 0170000U) == 0120000U &&
           (request->stat.size < sizeof(request->inline_data) ||
            (request->stat.size == sizeof(request->inline_data) &&
             request->stat.blocks == 0));
}

static void parse_inode(struct blockfs_request *request, const uint8_t *bytes) {
    struct blockfs *fs = request->fs;
    uint32_t mode = le16(bytes);
    uint32_t type = mode & 0170000U;
    request->stat = (struct aether_fs_stat){.inode = request->inode,
                                            .size = le32(bytes + 4),
                                            .blocks = le32(bytes + 28),
                                            .atime = le32(bytes + 8),
                                            .ctime = le32(bytes + 12),
                                            .mtime = le32(bytes + 16),
                                            .mode = mode,
                                            .uid = le16(bytes + 2),
                                            .gid = le16(bytes + 24),
                                            .links = le16(bytes + 26)};
    if (request->stat.links == 0 || le32(bytes + 20) != 0 ||
        (le32(bytes + 32) & (UINT32_C(0x80000) | UINT32_C(0x4))) != 0) {
        finish(request, AETHER_NOT_SUPPORTED);
        return;
    }
    if (fs->linux_ids) {
        request->stat.uid |= (uint32_t)le16(bytes + 120) << 16;
        request->stat.gid |= (uint32_t)le16(bytes + 122) << 16;
    }
    if (type == 0100000U)
        request->stat.size |= (uint64_t)le32(bytes + 108) << 32;
    for (unsigned int index = 0; index < 15; ++index)
        request->pointers[index] = le32(bytes + 40 + index * 4);
    memcpy(request->inline_data, bytes + 40, sizeof(request->inline_data));
    if (request->operation == AETHER_FS_STAT || request->lookup_found) {
        memcpy(request->output, &request->stat, sizeof(request->stat));
        request->transferred = sizeof(request->stat);
        finish(request, AETHER_OK);
        return;
    }
    /* READ and the two file mutations want a file; every other operation
       walks entries out of a directory. */
    if (request->operation == AETHER_FS_FETCH) {
        if (type != 0100000U && type != 0120000U) {
            finish(request, AETHER_WRONG_TYPE);
            return;
        }
    } else if (request->operation != AETHER_FS_COMMIT &&
               request->operation != AETHER_FS_TRUNCATE &&
               request->operation != AETHER_FS_CHMOD &&
               request->operation != AETHER_FS_CHOWN &&
               request->operation != AETHER_FS_UTIMENS && type != 0040000U) {
        finish(request, AETHER_WRONG_TYPE);
        return;
    }
    if (request->operation != AETHER_FS_FETCH &&
        request->operation != AETHER_FS_ENUMERATE &&
        request->operation != AETHER_FS_LOOKUP) {
        parse_inode_mutation(request, type);
        return;
    }
    if (inline_symlink(request)) {
        uint32_t amount = 0;
        if (request->position < request->stat.size) {
            amount = (uint32_t)(request->stat.size - request->position);
            if (amount > request->capacity)
                amount = request->capacity;
            memcpy(request->output, request->inline_data + request->position,
                   amount);
        }
        request->transferred = amount;
        finish(request, AETHER_OK);
        return;
    }
    next_content(request);
}

/* ------------------------------------------------------------- read path */

/* The table whose entries name the data blocks of `logical`, the entry inside
   it, and how many entries follow. The inode's own pointers are the table for
   the first twelve blocks. A table that is not kept yet is not walked here:
   the one-block path reads it, and the next block of the run finds it. */
static const uint8_t *content_table(struct blockfs_request *request,
                                    uint64_t logical, uint32_t *index,
                                    uint32_t *span) {
    struct blockfs *fs = request->fs;
    uint32_t per_block = fs->block_size / 4;
    if (logical < 12) {
        *index = (uint32_t)logical;
        *span = 12U - *index;
        return (const uint8_t *)request->pointers;
    }
    uint64_t left = logical - 12;
    uint32_t at[3] = {0, 0, 0};
    uint64_t range = per_block;
    unsigned int depth = 1;
    while (depth <= 3 && left >= range) {
        left -= range;
        range *= per_block;
        ++depth;
    }
    if (depth > 3 || request->pointers[11 + depth] == 0)
        return NULL;
    for (unsigned int level = 0; level < depth; ++level) {
        at[level] = (uint32_t)(left % per_block);
        left /= per_block;
    }
    uint32_t block = request->pointers[11 + depth];
    for (unsigned int level = depth; level > 1; --level) {
        const uint8_t *bytes = indirect_cache_get(request, block);
        if (bytes == NULL)
            return NULL;
        block = le32(bytes + at[level - 1] * 4);
        if (block == 0)
            return NULL;
    }
    const uint8_t *table = indirect_cache_get(request, block);
    if (table == NULL)
        return NULL;
    *index = at[0];
    *span = per_block - at[0];
    return table;
}

/* Read a run of adjacent data blocks in one transfer when the request is
   aligned and the blocks are adjacent on disk. Returns true when it has taken
   the request over, whether that left a transfer in flight or finished it. */
static bool try_content_run(struct blockfs_request *request) {
    struct blockfs *fs = request->fs;
    if (request->operation != AETHER_FS_FETCH ||
        request->position % fs->block_size != 0)
        return false;
    uint32_t run_limit = fs->transfer_size / fs->block_size;
    if (run_limit < 2)
        return false;
    uint32_t blocks =
        (request->capacity - request->transferred) / fs->block_size;
    if (blocks > run_limit)
        blocks = run_limit;
    uint64_t remaining =
        (request->stat.size - request->position) / fs->block_size;
    if (remaining < blocks)
        blocks = (uint32_t)remaining;
    if (blocks < 2)
        return false;
    uint32_t index = 0;
    uint32_t span = 0;
    const uint8_t *table = content_table(
        request, request->position / fs->block_size, &index, &span);
    if (table == NULL)
        return false;
    if (blocks > span)
        blocks = span;
    uint32_t first = le32(table + index * 4);
    if (first == 0)
        return false;
    uint32_t run = 1;
    for (; run < blocks; ++run)
        if (le32(table + (index + run) * 4) != first + run)
            break;
    if (run < 2)
        return false;
    request->content_run = run;
    request->content_length = run * fs->block_size;
    request->state = CONTENT_RUN;
    int result = fs->read(fs->disk, (uint64_t)first * (fs->block_size / 512),
                          request->content_length, request, received);
    if (result != AETHER_OK) {
        finish(request, result);
        return true;
    }
    return true;
}

static void next_content(struct blockfs_request *request) {
    struct blockfs *fs = request->fs;
    if (request->position >= request->stat.size ||
        (request->operation == AETHER_FS_FETCH &&
         request->transferred == request->capacity) ||
        (request->operation == AETHER_FS_ENUMERATE &&
         request->capacity - request->transferred <
             sizeof(struct aether_fs_dirent))) {
        finish(request, request->operation == AETHER_FS_LOOKUP
                            ? AETHER_NOT_FOUND
                            : AETHER_OK);
        return;
    }
    if (try_content_run(request))
        return;
    uint64_t logical = request->position / fs->block_size;
    uint32_t per_block = fs->block_size / 4;
    request->depth = 0;
    if (logical < 12) {
        follow(request, request->pointers[logical]);
        return;
    }
    logical -= 12;
    uint64_t span = per_block;
    for (unsigned int depth = 1; depth <= 3; ++depth) {
        if (logical < span) {
            request->depth = depth;
            for (unsigned int index = 0; index < depth; ++index) {
                request->indirect[index] = (uint32_t)(logical % per_block);
                logical /= per_block;
            }
            follow(request, request->pointers[11 + depth]);
            return;
        }
        logical -= span;
        span *= per_block;
    }
    finish(request, AETHER_LIMIT);
}

static void follow(struct blockfs_request *request, uint32_t block) {
    if (block == 0) {
        content(request, NULL);
        return;
    }
    if (request->depth != 0) {
        const uint8_t *bytes = indirect_cache_get(request, block);
        if (bytes != NULL) {
            uint32_t index = request->indirect[--request->depth];
            follow(request, le32(bytes + index * 4));
            return;
        }
    }
    read_block(request, block, request->depth != 0 ? INDIRECT : CONTENT);
}

static void content(struct blockfs_request *request, const uint8_t *bytes) {
    struct blockfs *fs = request->fs;
    uint32_t offset = (uint32_t)(request->position % fs->block_size);
    uint32_t available = fs->block_size - offset;
    uint64_t remaining = request->stat.size - request->position;
    if (remaining < available)
        available = (uint32_t)remaining;
    if (request->operation == AETHER_FS_FETCH) {
        uint32_t amount = request->capacity - request->transferred;
        if (amount > available)
            amount = available;
        void *destination = (uint8_t *)request->output + request->transferred;
        if (bytes != NULL)
            memcpy(destination, bytes + offset, amount);
        else
            memset(destination, 0, amount);
        request->transferred += amount;
        request->position += amount;
        next_content(request);
        return;
    }
    if (bytes == NULL) {
        finish(request, AETHER_INVALID);
        return;
    }
    while (available != 0) {
        uint32_t size = 0;
        uint32_t inode = 0;
        uint32_t name_length = 0;
        uint8_t type = 0;
        if (!dirent_read(fs, bytes, offset, available, &size, &inode,
                         &name_length, &type)) {
            finish(request, AETHER_INVALID);
            return;
        }
        request->position += size;
        if (inode != 0 && request->operation == AETHER_FS_ENUMERATE) {
            struct aether_fs_dirent entry = {.inode = inode,
                                             .next = request->position,
                                             .name_length =
                                                 (uint16_t)name_length,
                                             .type = (uint16_t)type};
            memcpy(entry.name, bytes + offset + 8, name_length);
            memcpy((uint8_t *)request->output + request->transferred, &entry,
                   sizeof(entry));
            request->transferred += sizeof(entry);
            if (request->capacity - request->transferred < sizeof(entry)) {
                finish(request, AETHER_OK);
                return;
            }
        }
        bool matches = request->operation == AETHER_FS_LOOKUP && inode != 0 &&
                       name_length == request->name_length;
        for (uint32_t index = 0; matches && index < name_length; ++index)
            matches =
                bytes[offset + 8 + index] == (uint8_t)request->name[index];
        if (matches) {
            request->inode = inode;
            request->lookup_found = true;
            get_inode(request);
            return;
        }
        offset += size;
        available -= size;
    }
    next_content(request);
}

static void bitmap_updated(struct blockfs_request *request, int result) {
    blockfs_resume resume = request->bitmap_resume;
    request->bitmap_resume = NULL;
    resume(request, result);
}

static void bitmap_loaded(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    bool set = false;
    if (result != AETHER_OK) {
        bitmap_updated(request, result);
        return;
    }
    if (request->bitmap_index >= fs->block_size * 8) {
        bitmap_updated(request, AETHER_INVALID);
        return;
    }
    bitmap_test_bit(request->spare, request->bitmap_index, &set);
    if (set == request->bitmap_value) {
        bitmap_updated(request, AETHER_INVALID);
        return;
    }
    bitmap_put(request->spare, request->bitmap_index, request->bitmap_value);
    write_block(request, request->bitmap_block, request->spare, bitmap_updated);
}

/* Set or clear one bit, refusing when the bitmap does not agree with what the
   caller expects to find there. */
static void bitmap_update(struct blockfs_request *request, uint32_t block,
                          uint32_t index, bool value, blockfs_resume resume) {
    if (block < request->fs->first_block || block >= request->fs->blocks) {
        resume(request, AETHER_INVALID);
        return;
    }
    request->bitmap_resume = resume;
    request->bitmap_block = block;
    request->bitmap_index = index;
    request->bitmap_value = value;
    read_into(request, block, request->spare, bitmap_loaded);
}

static void put_group(uint8_t *bytes, const struct blockfs_group *group) {
    put32(bytes + GROUP_BLOCK_BITMAP, group->block_bitmap);
    put32(bytes + GROUP_INODE_BITMAP, group->inode_bitmap);
    put32(bytes + GROUP_INODE_TABLE, group->inode_table);
    put16(bytes + GROUP_FREE_BLOCKS,
          (uint16_t)(group->free_blocks > 0xffffU ? 0xffffU
                                                  : group->free_blocks));
    put16(bytes + GROUP_FREE_INODES,
          (uint16_t)(group->free_inodes > 0xffffU ? 0xffffU
                                                  : group->free_inodes));
    put16(bytes + GROUP_USED_DIRS,
          (uint16_t)(group->used_dirs > 0xffffU ? 0xffffU : group->used_dirs));
}

static void put_counter(uint8_t *bytes, uint32_t offset, uint32_t value) {
    if (value > UINT32_C(0xfffffffe))
        value = UINT32_C(0xfffffffe);
    put32(bytes + offset, value);
}

/* Groups carrying a backing copy of the superblock and group descriptors: group
 * 0 (the primary) plus group 1 and every power of three, five and seven - the
 * sparse superblock layout. */
static bool backup_group(struct blockfs *fs, uint32_t group) {
    if (group >= fs->groups)
        return false;
    if (group == 0 || group == 1)
        return true;
    for (uint64_t base = 3; base <= 7; base += 2) {
        uint64_t power = base;
        while (power < group)
            power *= base;
        if (power == group)
            return true;
    }
    return false;
}

static uint32_t next_copy(struct blockfs *fs, uint32_t copy) {
    while (copy < fs->groups && !backup_group(fs, copy))
        ++copy;
    return copy;
}

/* Refresh every copy of the metadata: for each backing group the group
 * descriptor table (read-modify-write, so fields we do not model survive), then
 * the 1024 byte superblock. */
static void counts_run(struct blockfs_request *request, int result);

static void counts_loaded(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->meta_resume(request, result);
        return;
    }
    uint32_t per_block = fs->block_size / GROUP_SIZE;
    for (uint32_t slot = 0; slot < per_block; ++slot) {
        uint32_t group = request->meta_block * per_block + slot;
        if (group >= fs->groups)
            break;
        put_group(request->spare + slot * GROUP_SIZE, &fs->group[group]);
    }
    uint32_t copy = request->meta_copy;
    uint32_t block = copy == 0
                         ? fs->first_block + 1 + request->meta_block
                         : group_start(fs, copy) + 1 + request->meta_block;
    ++request->meta_block;
    write_block(request, block, request->spare, counts_run);
}

static void counts_run(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->meta_resume(request, result);
        return;
    }
    if (request->meta_block < fs->gdt_blocks) {
        uint32_t copy = request->meta_copy;
        uint32_t block = copy == 0
                             ? fs->first_block + 1 + request->meta_block
                             : group_start(fs, copy) + 1 + request->meta_block;
        read_into(request, block, request->spare, counts_loaded);
        return;
    }
    if (request->meta_block == fs->gdt_blocks) {
        uint32_t copy = request->meta_copy;
        uint64_t sector =
            (uint64_t)(copy == 0 ? fs->first_block : group_start(fs, copy)) *
                (fs->block_size / 512) +
            (copy == 0 && fs->block_size != 1024 ? 2 : 0);
        ++request->meta_block;
        /* A backup records which group it belongs to. */
        put16(fs->superblock + SUPERBLOCK_GROUP_NR, (uint16_t)copy);
        write_superblock(request, sector, counts_run);
        return;
    }
    request->meta_copy = next_copy(fs, request->meta_copy + 1);
    if (request->meta_copy >= fs->groups) {
        request->meta_resume(request, AETHER_OK);
        return;
    }
    request->meta_block = 0;
    counts_run(request, AETHER_OK);
}

static void write_counts_now(struct blockfs_request *request,
                             blockfs_resume resume) {
    struct blockfs *fs = request->fs;
    put_counter(fs->superblock, SUPERBLOCK_FREE_BLOCKS, fs->free_blocks);
    put_counter(fs->superblock, SUPERBLOCK_FREE_INODES, fs->free_inodes);
    put32(fs->superblock + SUPERBLOCK_WTIME, fs->time);
    request->meta_resume = resume;
    request->meta_copy = next_copy(fs, 0);
    request->meta_block = 0;
    counts_run(request, AETHER_OK);
}

/* Persist the final counters once, before completing the enclosing request. */
static void write_counts(struct blockfs_request *request,
                         blockfs_resume resume) {
    request->counts_dirty = true;
    resume(request, AETHER_OK);
}

static void allocated(struct blockfs_request *request, int result) {
    blockfs_resume resume = request->alloc_resume;
    request->alloc_resume = NULL;
    resume(request, result);
}

static void alloc_counted(struct blockfs_request *request, int result) {
    allocated(request, result);
}

static void alloc_bitmap_done(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        allocated(request, result);
        return;
    }
    fs->group[request->alloc_group].free_blocks--;
    fs->free_blocks--;
    write_counts(request, alloc_counted);
}

static void alloc_scanned(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        allocated(request, result);
        return;
    }
    uint32_t group = request->alloc_group;
    uint32_t start = group_start(fs, group);
    uint32_t count = group_blocks(fs, group);
    uint32_t from = request->alloc_index;
    /* Never hand out the boot block, the superblock or the group descriptor
       table of the first group, whatever the bitmap claims. */
    if (group == 0) {
        uint32_t bound = fs->first_block + 1 + fs->gdt_blocks;
        if (bound > start && from < bound - start)
            from = bound - start;
    }
    for (uint32_t index = from; index < count; ++index) {
        bool set = true;
        bitmap_test_bit(request->spare, index, &set);
        if (set)
            continue;
        request->allocated = start + index;
        request->alloc_index = index;
        bitmap_update(request, fs->group[group].block_bitmap, index, true,
                      alloc_bitmap_done);
        return;
    }
    request->alloc_group++;
    request->alloc_index = 0;
    alloc_searched(request, AETHER_OK);
}

static void alloc_searched(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        allocated(request, result);
        return;
    }
    while (request->alloc_group < fs->groups &&
           fs->group[request->alloc_group].free_blocks == 0)
        ++request->alloc_group;
    if (request->alloc_group >= fs->groups) {
        allocated(request, AETHER_NO_SPACE);
        return;
    }
    read_into(request, fs->group[request->alloc_group].block_bitmap,
              request->spare, alloc_scanned);
}

/* Allocate a block; counters reach disk before the enclosing request ends. */
static void alloc_block(struct blockfs_request *request,
                        blockfs_resume resume) {
    request->alloc_resume = resume;
    request->alloc_group = 0;
    request->alloc_index = 0;
    alloc_searched(request, AETHER_OK);
}

static void inode_counted(struct blockfs_request *request, int result) {
    allocated(request, result);
}

static void inode_bitmap_done(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        allocated(request, result);
        return;
    }
    fs->group[request->alloc_group].free_inodes--;
    fs->free_inodes--;
    write_counts(request, inode_counted);
}

static void inode_scanned(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        allocated(request, result);
        return;
    }
    uint32_t group = request->alloc_group;
    uint32_t count = inodes_in_group(fs, group);
    uint32_t from = group == 0 && fs->first_ino > 0 ? fs->first_ino - 1 : 0;
    for (uint32_t index = from; index < count; ++index) {
        bool set = true;
        bitmap_test_bit(request->spare, index, &set);
        if (set)
            continue;
        request->allocated = group * fs->inodes_per_group + index + 1;
        request->alloc_index = index;
        bitmap_update(request, fs->group[group].inode_bitmap, index, true,
                      inode_bitmap_done);
        return;
    }
    request->alloc_group++;
    inode_searched(request, AETHER_OK);
}

static void inode_searched(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        allocated(request, result);
        return;
    }
    while (request->alloc_group < fs->groups &&
           fs->group[request->alloc_group].free_inodes == 0)
        ++request->alloc_group;
    if (request->alloc_group >= fs->groups) {
        allocated(request, AETHER_NO_SPACE);
        return;
    }
    read_into(request, fs->group[request->alloc_group].inode_bitmap,
              request->spare, inode_scanned);
}

static void alloc_inode(struct blockfs_request *request,
                        blockfs_resume resume) {
    request->alloc_resume = resume;
    request->alloc_group = 0;
    request->alloc_index = 0;
    inode_searched(request, AETHER_OK);
}

static void freed(struct blockfs_request *request, int result) {
    blockfs_resume resume = request->free_resume;
    request->free_resume = NULL;
    resume(request, result);
}

static void free_counted(struct blockfs_request *request, int result) {
    freed(request, result);
}

static void free_bitmap_done(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        freed(request, result);
        return;
    }
    uint32_t group =
        (request->free_block - fs->first_block) / fs->blocks_per_group;
    fs->group[group].free_blocks++;
    fs->free_blocks++;
    write_counts(request, free_counted);
}

/* Release one data or indirect block and give it back to its group. */
static void free_block(struct blockfs_request *request, uint32_t block,
                       blockfs_resume resume) {
    struct blockfs *fs = request->fs;
    if (block < fs->first_block + 1 || block >= fs->blocks) {
        resume(request, AETHER_INVALID);
        return;
    }
    uint32_t group = (block - fs->first_block) / fs->blocks_per_group;
    uint32_t index = block - group_start(fs, group);
    if (group >= fs->groups || index >= group_blocks(fs, group)) {
        resume(request, AETHER_INVALID);
        return;
    }
    request->free_resume = resume;
    request->free_block = block;
    if (request->stat.blocks >= fs->block_size / 512)
        request->stat.blocks -= fs->block_size / 512;
    else
        request->stat.blocks = 0;
    bitmap_update(request, fs->group[group].block_bitmap, index, false,
                  free_bitmap_done);
}

static void inode_released(struct blockfs_request *request, int result) {
    freed(request, result);
}

static void inode_bitmap_cleared(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        freed(request, result);
        return;
    }
    fs->group[request->alloc_group].free_inodes++;
    fs->free_inodes++;
    write_counts(request, inode_released);
}

static void free_inode(struct blockfs_request *request, uint32_t inode,
                       blockfs_resume resume) {
    struct blockfs *fs = request->fs;
    if (inode == 0 || inode > fs->inodes) {
        resume(request, AETHER_INVALID);
        return;
    }
    uint32_t group = group_of_inode(fs, inode);
    if (group >= fs->groups) {
        resume(request, AETHER_INVALID);
        return;
    }
    request->free_resume = resume;
    request->alloc_group = group;
    bitmap_update(request, fs->group[group].inode_bitmap,
                  (inode - 1) % fs->inodes_per_group, false,
                  inode_bitmap_cleared);
}

static void put_inode(uint8_t *bytes, const struct aether_fs_stat *stat,
                      const uint32_t *pointers) {
    put16(bytes, (uint16_t)stat->mode);
    put16(bytes + 2, (uint16_t)(stat->uid & 0xffffU));
    put32(bytes + 4, (uint32_t)stat->size);
    put32(bytes + 8, (uint32_t)stat->atime);
    put32(bytes + 12, (uint32_t)stat->ctime);
    put32(bytes + 16, (uint32_t)stat->mtime);
    put32(bytes + 20, 0);
    put16(bytes + 24, (uint16_t)(stat->gid & 0xffffU));
    put16(bytes + 26, (uint16_t)stat->links);
    put32(bytes + 28, (uint32_t)stat->blocks);
    put32(bytes + 32, 0);
    for (unsigned int index = 0; index < 15; ++index)
        put32(bytes + 40 + index * 4, pointers[index]);
    put32(bytes + 108, (uint32_t)(stat->size >> 32));
    put16(bytes + 120, (uint16_t)(stat->uid >> 16));
    put16(bytes + 122, (uint16_t)(stat->gid >> 16));
}

static void inode_written(struct blockfs_request *request, int result) {
    blockfs_resume resume = request->inode_resume;
    request->inode_resume = NULL;
    resume(request, result);
}

static void inode_write_ready(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        inode_written(request, result);
        return;
    }
    uint8_t *bytes = request->buffer_data + request->write_offset;
    if (request->deleted) {
        memset(bytes, 0, 128);
        put32(bytes + 20, request->fs->time);
    } else {
        put_inode(bytes, request->write_stat, request->write_pointers);
    }
    write_block(request, request->write_block, request->buffer_data,
                inode_written);
}

/* Read-modify-write one inode table block so neighbouring inodes survive. */
static void write_inode(struct blockfs_request *request, uint32_t inode,
                        const struct aether_fs_stat *stat,
                        const uint32_t *pointers, bool deleted,
                        blockfs_resume resume) {
    uint32_t offset = 0;
    uint32_t block = 0;
    int result = inode_location(request->fs, inode, &offset, &block);
    if (result != AETHER_OK) {
        resume(request, result);
        return;
    }
    request->inode_resume = resume;
    request->write_inode = inode;
    request->write_offset = offset;
    request->write_block = block;
    request->write_stat = stat;
    request->write_pointers = pointers;
    request->deleted = deleted;
    read_into(request, block, request->buffer_data, inode_write_ready);
}

static void image_loaded(struct blockfs_request *request, int result) {
    blockfs_resume resume = request->inode_resume;
    request->inode_resume = NULL;
    if (result != AETHER_OK) {
        resume(request, result);
        return;
    }
    const uint8_t *bytes = request->buffer_data + request->write_offset;
    request->image_stat = (struct aether_fs_stat){.inode = request->write_inode,
                                                  .size = le32(bytes + 4),
                                                  .blocks = le32(bytes + 28),
                                                  .atime = le32(bytes + 8),
                                                  .ctime = le32(bytes + 12),
                                                  .mtime = le32(bytes + 16),
                                                  .mode = le16(bytes),
                                                  .uid = le16(bytes + 2),
                                                  .gid = le16(bytes + 24),
                                                  .links = le16(bytes + 26)};
    if (request->fs->linux_ids) {
        request->image_stat.uid |= (uint32_t)le16(bytes + 120) << 16;
        request->image_stat.gid |= (uint32_t)le16(bytes + 122) << 16;
    }
    for (unsigned int index = 0; index < 15; ++index)
        request->image_pointers[index] = le32(bytes + 40 + index * 4);
    resume(request, AETHER_OK);
}

/* Load an inode other than request->inode (the child of an unlink, say) into
   the secondary image slot. */
static void load_inode(struct blockfs_request *request, uint32_t inode,
                       blockfs_resume resume) {
    uint32_t offset = 0;
    uint32_t block = 0;
    int result = inode_location(request->fs, inode, &offset, &block);
    if (result != AETHER_OK) {
        resume(request, result);
        return;
    }
    request->inode_resume = resume;
    request->write_inode = inode;
    request->write_offset = offset;
    request->write_block = block;
    read_into(request, block, request->buffer_data, image_loaded);
}

/* Resolve one logical block, creating the indirect chain when map_create is
 * set. */
static void map_loaded(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        request->map_resume(request, result);
        return;
    }
    uint32_t slot = request->slot[request->map_level - 1];
    uint32_t value = le32(request->buffer_data + slot * 4);
    if (value != 0) {
        request->map_level--;
        if (request->map_level == 0) {
            /* The entry names the data block itself. */
            request->mapped = value;
            request->map_resume(request, AETHER_OK);
            return;
        }
        request->map_block = value;
        read_into(request, value, request->buffer_data, map_loaded);
        return;
    }
    if (!request->map_create) {
        request->mapped = 0;
        request->map_resume(request, AETHER_OK);
        return;
    }
    /* The block below this one is missing: build the rest of the chain. */
    request->map_parent_block = request->map_block;
    request->map_parent_index = slot;
    request->map_pending = request->map_level;
    request->map_level--;
    request->map_first = false;
    map_step(request);
}

static void map_patched(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->map_resume(request, result);
        return;
    }
    request->map_pending--;
    if (request->map_pending == 0) {
        request->mapped = request->map_block;
        request->map_resume(request, AETHER_OK);
        return;
    }
    memset(request->buffer_data, 0, fs->block_size);
    request->map_parent_block = request->map_block;
    request->map_level--;
    request->map_parent_index = request->slot[request->map_level];
    map_step(request);
}

static void map_zeroed(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        request->map_resume(request, result);
        return;
    }
    if (request->map_first) {
        request->map_first = false;
        request->pointers[request->map_parent_index] = request->map_block;
        map_patched(request, AETHER_OK);
        return;
    }
    put32(request->buffer_data + request->map_parent_index * 4,
          request->map_block);
    write_block(request, request->map_parent_block, request->buffer_data,
                map_patched);
}

static void map_allocated(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->map_resume(request, result);
        return;
    }
    if (request->allocated == 0 || request->allocated >= fs->blocks) {
        request->map_resume(request, AETHER_FAULT);
        return;
    }
    request->map_block = request->allocated;
    request->stat.blocks += fs->block_size / 512;
    memset(request->spare, 0, fs->block_size);
    write_block(request, request->map_block, request->spare, map_zeroed);
}

static void map_step(struct blockfs_request *request) {
    if (request->map_pending == 0) {
        request->mapped = request->map_block;
        request->map_resume(request, AETHER_OK);
        return;
    }
    alloc_block(request, map_allocated);
}

static void map_start(struct blockfs_request *request, uint64_t logical,
                      bool create) {
    struct blockfs *fs = request->fs;
    uint32_t per_block = fs->block_size / 4;
    request->map_create = create;
    request->mapped = 0;
    request->map_first = true;
    request->map_pending = 0;
    if (logical < 12) {
        request->map_level = 0;
        request->map_parent_block = 0;
        request->map_parent_index = (uint32_t)logical;
        uint32_t value = request->pointers[logical];
        if (value != 0) {
            request->mapped = value;
            request->map_resume(request, AETHER_OK);
            return;
        }
        if (!create) {
            request->map_resume(request, AETHER_OK);
            return;
        }
        request->map_block = 0;
        request->map_pending = 1;
        map_step(request);
        return;
    }
    logical -= 12;
    uint64_t span = per_block;
    for (uint32_t level = 1; level <= BLOCKFS_LEVEL_MAX; ++level) {
        if (logical < span) {
            request->map_level = level;
            for (uint32_t index = 0; index < level; ++index) {
                request->slot[index] = (uint32_t)(logical % per_block);
                logical /= per_block;
            }
            request->map_parent_block = 0;
            request->map_parent_index = 11 + level;
            uint32_t value = request->pointers[11 + level];
            if (value != 0) {
                request->map_block = value;
                read_into(request, value, request->buffer_data, map_loaded);
                return;
            }
            if (!create) {
                request->map_resume(request, AETHER_OK);
                return;
            }
            request->map_block = 0;
            request->map_pending = level + 1;
            map_step(request);
            return;
        }
        logical -= span;
        span *= per_block;
    }
    request->map_resume(request, AETHER_LIMIT);
}

static void tree_run(struct blockfs_request *request, int result);

static void tree_loaded(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->tree_resume(request, result);
        return;
    }
    struct blockfs_frame *frame = &request->frame[request->frames - 1];
    uint32_t per_block = fs->block_size / 4;
    for (uint32_t index = frame->index; index < per_block; ++index) {
        uint32_t value = le32(request->buffer_data + index * 4);
        if (value == 0)
            continue;
        frame->index = index + 1;
        if (frame->level <= 1) {
            free_block(request, value, tree_run);
            return;
        }
        if (request->frames == BLOCKFS_TREE_MAX) {
            request->tree_resume(request, AETHER_LIMIT);
            return;
        }
        request->frame[request->frames++] =
            (struct blockfs_frame){value, frame->level - 1, 0};
        tree_run(request, AETHER_OK);
        return;
    }
    uint32_t block = frame->block;
    request->frames--;
    free_block(request, block, tree_run);
}

static void tree_run(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        request->tree_resume(request, result);
        return;
    }
    if (request->frames == 0) {
        request->tree_resume(request, AETHER_OK);
        return;
    }
    read_into(request, request->frame[request->frames - 1].block,
              request->buffer_data, tree_loaded);
}

/* Release `block` and everything reachable through it, then run the
   continuation in request->tree_resume. */
static void tree_free(struct blockfs_request *request, uint32_t block,
                      uint32_t level) {
    if (level == 0 || level > BLOCKFS_LEVEL_MAX ||
        request->frames == BLOCKFS_TREE_MAX) {
        request->tree_resume(request, AETHER_INVALID);
        return;
    }
    if (block == 0) {
        request->tree_resume(request, AETHER_OK);
        return;
    }
    request->frames = 0;
    request->frame[request->frames++] = (struct blockfs_frame){block, level, 0};
    tree_run(request, AETHER_OK);
}

static void release_run(struct blockfs_request *request, int result);

/* A partly trimmed indirect chain is edited in place: entries past the new
   end are zeroed in the chain's root block, then released one by one. */
static void release_root_cleared(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        request->release_resume(request, result);
        return;
    }
    request->tree_resume = release_run;
    tree_free(request, request->release_pending, request->release_level - 1);
}

static void release_root_loaded(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->release_resume(request, result);
        return;
    }
    uint32_t per_block = fs->block_size / 4;
    for (uint32_t index = request->release_index; index < per_block; ++index) {
        uint32_t value = le32(request->buffer_data + index * 4);
        if (value == 0)
            continue;
        put32(request->buffer_data + index * 4, 0);
        request->release_index = index + 1;
        request->release_pending = value;
        write_block(request, request->release_block, request->buffer_data,
                    release_root_cleared);
        return;
    }
    request->release_partial = false;
    request->release_level++;
    release_run(request, AETHER_OK);
}

static void release_run(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->release_resume(request, result);
        return;
    }
    while (request->release_root < 12) {
        uint32_t index = request->release_root++;
        if (index < request->release_keep || request->pointers[index] == 0)
            continue;
        uint32_t block = request->pointers[index];
        request->pointers[index] = 0;
        free_block(request, block, release_run);
        return;
    }
    uint32_t per_block = fs->block_size / 4;
    while (request->release_level <= BLOCKFS_LEVEL_MAX) {
        uint64_t base = 12;
        uint64_t span = per_block;
        for (uint32_t level = 1; level < request->release_level; ++level) {
            base += span;
            span *= per_block;
        }
        uint32_t root = request->pointers[11 + request->release_level];
        if (root == 0 || request->release_keep >= base + span) {
            request->release_level++;
            continue;
        }
        if (request->release_keep <= base) {
            request->pointers[11 + request->release_level] = 0;
            request->release_level++;
            request->tree_resume = release_run;
            tree_free(request, root, request->release_level - 1);
            return;
        }
        if (!request->release_partial) {
            request->release_partial = true;
            request->release_index = (uint32_t)(request->release_keep - base);
            request->release_block = root;
        }
        read_into(request, request->release_block, request->buffer_data,
                  release_root_loaded);
        return;
    }
    request->release_resume(request, AETHER_OK);
}

/* Free every block of the active inode at or beyond logical block `keep`. */
static void release_start(struct blockfs_request *request, uint32_t keep,
                          blockfs_resume resume) {
    if (inline_symlink(request)) {
        resume(request, AETHER_OK);
        return;
    }
    request->release_resume = resume;
    request->release_keep = keep;
    request->release_level = 1;
    request->release_root = 0;
    request->release_index = 0;
    request->release_partial = false;
    release_run(request, AETHER_OK);
}

/* Scan the active directory for request->name; the result is reported through
   request->entry_inode, which is zero when the name is absent. */
static void dir_lookup_scan(struct blockfs_request *request, int result);

static void dir_lookup_step(struct blockfs_request *request) {
    struct blockfs *fs = request->fs;
    if ((uint64_t)request->index * fs->block_size >= request->stat.size) {
        request->entry_inode = 0;
        request->dir_resume(request, AETHER_OK);
        return;
    }
    request->map_resume = dir_lookup_mapped;
    map_start(request, request->index, false);
}

static void dir_lookup_mapped(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        request->dir_resume(request, result);
        return;
    }
    if (request->mapped == 0) {
        request->dir_resume(request, AETHER_INVALID);
        return;
    }
    read_into(request, request->mapped, request->buffer_data, dir_lookup_scan);
}

static void dir_lookup_scan(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->dir_resume(request, result);
        return;
    }
    uint32_t offset = 0;
    uint32_t previous_offset = 0;
    uint32_t previous_rec_len = 0;
    while (offset < fs->block_size) {
        uint32_t rec_len = 0;
        uint32_t inode = 0;
        uint32_t name_length = 0;
        uint8_t type = 0;
        if (!dirent_read(fs, request->buffer_data, offset,
                         fs->block_size - offset, &rec_len, &inode,
                         &name_length, &type)) {
            request->dir_resume(request, AETHER_INVALID);
            return;
        }
        bool match;
        if (request->lookup_any) {
            /* "Is this directory empty" is this walk asked a different
             * question: any entry at all is the yes that ends it, and the two
             * entries every directory has of itself do not count. */
            bool dot =
                name_length == 1 && request->buffer_data[offset + 8] == '.';
            bool dotdot = name_length == 2 &&
                          request->buffer_data[offset + 8] == '.' &&
                          request->buffer_data[offset + 9] == '.';
            match = inode != 0 && !dot && !dotdot;
        } else {
            match = inode != 0 && name_length == request->name_length &&
                    name_equal(request->buffer_data + offset + 8, request->name,
                               name_length);
        }
        if (match) {
            request->entry_inode = inode;
            request->entry_type = type;
            request->entry_block = request->mapped;
            request->entry_offset = offset;
            request->entry_rec_len = rec_len;
            request->entry_prev_offset = previous_offset;
            request->entry_prev_rec_len = previous_rec_len;
            request->dir_resume(request, AETHER_OK);
            return;
        }
        previous_offset = offset;
        previous_rec_len = rec_len;
        offset += rec_len;
    }
    request->index++;
    dir_lookup_step(request);
}

/* Walk `directory` looking for `name`, reporting through request->entry_* where
 * the entry is and what it names. */
static void dir_lookup_loaded(struct blockfs_request *request, int result);
static void dir_lookup_in(struct blockfs_request *request, uint32_t directory,
                          const char *name, uint32_t name_length,
                          blockfs_resume resume) {
    memcpy(request->name, name, name_length);
    request->name[name_length] = 0;
    request->name_length = name_length;
    request->dir_resume = resume;
    request->dir_lookup_resume = resume;
    load_inode(request, directory, dir_lookup_loaded);
}

static void dir_lookup_loaded(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        request->dir_lookup_resume(request, result);
        return;
    }
    request->stat = request->image_stat;
    memcpy(request->pointers, request->image_pointers,
           sizeof(request->image_pointers));
    request->inode = (uint32_t)request->image_stat.inode;
    request->dir_resume = request->dir_lookup_resume;
    request->index = 0;
    request->entry_inode = 0;
    dir_lookup_step(request);
}

static void dir_lookup(struct blockfs_request *request, blockfs_resume resume) {
    request->dir_resume = resume;
    request->entry_inode = 0;
    request->index = 0;
    dir_lookup_step(request);
}

static void dir_insert_scan(struct blockfs_request *request, int result);
static void dir_insert_step(struct blockfs_request *request);

static void dir_insert_done(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        request->dir_resume(request, result);
        return;
    }
    request->stat.mtime = request->fs->time;
    request->stat.ctime = request->fs->time;
    request->dir_resume(request, AETHER_OK);
}

static void dir_insert_appended(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->dir_resume(request, result);
        return;
    }
    if (request->mapped == 0) {
        request->dir_resume(request, AETHER_FAULT);
        return;
    }
    memset(request->buffer_data, 0, fs->block_size);
    dirent_write(fs, request->buffer_data, 0, request->entry_inode,
                 request->entry_type, request->name, request->name_length,
                 fs->block_size);
    request->stat.size += fs->block_size;
    write_block(request, request->mapped, request->buffer_data,
                dir_insert_done);
}

/* No slot was found: the entry needs a block of its own. */
static void dir_insert_append(struct blockfs_request *request) {
    request->map_resume = dir_insert_appended;
    map_start(request, request->stat.size / request->fs->block_size, true);
}

/* Put `inode` into the active directory under request->name, splitting the
 * slack of an existing record, appending to the last block, or growing the
 * directory by one block. */
static void dir_insert_scan(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        request->dir_resume(request, result);
        return;
    }
    uint32_t needed = dirent_size(request->name_length);
    uint32_t offset = 0;
    while (offset < fs->block_size) {
        uint32_t rec_len = 0;
        uint32_t inode = 0;
        uint32_t name_length = 0;
        uint8_t type = 0;
        if (!dirent_read(fs, request->buffer_data, offset,
                         fs->block_size - offset, &rec_len, &inode,
                         &name_length, &type)) {
            request->dir_resume(request, AETHER_INVALID);
            return;
        }
        if (inode == 0) {
            if (rec_len < needed) {
                offset += rec_len;
                continue;
            }
            dirent_write(fs, request->buffer_data, offset, request->entry_inode,
                         request->entry_type, request->name,
                         request->name_length, rec_len);
        } else {
            uint32_t minimal = dirent_size(name_length);
            if (rec_len < minimal + needed) {
                offset += rec_len;
                continue;
            }
            put16(request->buffer_data + offset + 4, (uint16_t)minimal);
            dirent_write(fs, request->buffer_data, offset + minimal,
                         request->entry_inode, request->entry_type,
                         request->name, request->name_length,
                         rec_len - minimal);
        }
        write_block(request, request->mapped, request->buffer_data,
                    dir_insert_done);
        return;
    }
    request->index++;
    dir_insert_step(request);
}

static void dir_insert_mapped(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        request->dir_resume(request, result);
        return;
    }
    if (request->mapped == 0) {
        request->dir_resume(request, AETHER_INVALID);
        return;
    }
    read_into(request, request->mapped, request->buffer_data, dir_insert_scan);
}

static void dir_insert_step(struct blockfs_request *request) {
    struct blockfs *fs = request->fs;
    if ((uint64_t)request->index * fs->block_size >= request->stat.size) {
        dir_insert_append(request);
        return;
    }
    request->map_resume = dir_insert_mapped;
    map_start(request, request->index, false);
}

static void dir_insert(struct blockfs_request *request, uint32_t inode,
                       uint32_t type, blockfs_resume resume) {
    request->dir_resume = resume;
    request->entry_inode = inode;
    request->entry_type = type;
    request->index = 0;
    dir_insert_step(request);
}

static void create_parent_written(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->stat = request->image_stat;
    memcpy(request->output, &request->image_stat, sizeof(request->image_stat));
    request->transferred = sizeof(request->image_stat);
    mutated(request, AETHER_OK);
}

static void create_no_space(struct blockfs_request *request, int result) {
    finish(request, result == AETHER_OK ? AETHER_NO_SPACE : result);
}

static void create_release_inode(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    free_inode(request, (uint32_t)request->image_stat.inode, create_no_space);
}

static void create_discarded(struct blockfs_request *request, int result) {
    if (result == AETHER_OK && request->image_stat.blocks != 0) {
        free_block(request, request->image_pointers[0], create_release_inode);
        return;
    }
    create_release_inode(request, result);
}

static void create_linked(struct blockfs_request *request, int result) {
    if (result == AETHER_NO_SPACE) {
        write_inode(request, (uint32_t)request->image_stat.inode,
                    &request->image_stat, request->image_pointers, true,
                    create_discarded);
        return;
    }
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    write_inode(request, request->inode, &request->stat, request->pointers,
                false, create_parent_written);
}

static void create_inode_written(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    uint32_t type = DIR_TYPE_FILE;
    if ((request->image_stat.mode & 0170000U) == 0140000U)
        type = DIR_TYPE_SOCKET;
    else if ((request->image_stat.mode & 0170000U) == 0120000U)
        type = DIR_TYPE_SYMLINK;
    dir_insert(request, (uint32_t)request->image_stat.inode, type,
               create_linked);
}

static void create_write_inode(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    write_inode(request, (uint32_t)request->image_stat.inode,
                &request->image_stat, request->image_pointers, false,
                create_inode_written);
}

static const uint8_t *link_target(const struct blockfs_request *request) {
    return (const uint8_t *)request->output + request->name_length + 1;
}

static void create_link_block(struct blockfs_request *request, int result) {
    if (result == AETHER_NO_SPACE) {
        create_release_inode(request, AETHER_OK);
        return;
    }
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    uint32_t block_size = request->fs->block_size;
    request->image_stat.blocks = block_size / 512;
    request->image_pointers[0] = request->allocated;
    memset(request->buffer_data, 0, block_size);
    memcpy(request->buffer_data, link_target(request), request->link_length);
    write_block(request, request->allocated, request->buffer_data,
                create_write_inode);
}

static void create_allocated(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->allocated == 0 || request->allocated > fs->inodes) {
        finish(request, AETHER_FAULT);
        return;
    }
    /* What the file is, and who it belongs to, come from the request rather
     * than from the directory it is being made in. */
    uint32_t mode = request->create_mode;
    if ((mode & 0170000U) == 0)
        mode |= 0100000U;
    request->image_stat = (struct aether_fs_stat){.inode = request->allocated,
                                                  .size = request->link_length,
                                                  .mode = mode,
                                                  .uid = request->create_uid,
                                                  .gid = request->create_gid,
                                                  .atime = fs->time,
                                                  .mtime = fs->time,
                                                  .ctime = fs->time,
                                                  .links = 1};
    memset(request->image_pointers, 0, sizeof(request->image_pointers));
    if (request->link_length >= sizeof(request->inline_data)) {
        alloc_block(request, create_link_block);
        return;
    }
    if (request->link_length != 0) {
        memset(request->inline_data, 0, sizeof(request->inline_data));
        memcpy(request->inline_data, link_target(request),
               request->link_length);
        for (unsigned int index = 0; index < 15; ++index)
            request->image_pointers[index] =
                le32(request->inline_data + index * 4);
    }
    create_write_inode(request, AETHER_OK);
}

static void create_checked(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->entry_inode != 0) {
        finish(request, AETHER_EXISTS);
        return;
    }
    alloc_inode(request, create_allocated);
}

static void create_begin(struct blockfs_request *request) {
    dir_lookup(request, create_checked);
}

static void mkdir_counted(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->stat = request->image_stat;
    memcpy(request->output, &request->image_stat, sizeof(request->image_stat));
    request->transferred = sizeof(request->image_stat);
    mutated(request, AETHER_OK);
}

static void mkdir_parent_written(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    fs->group[group_of_inode(fs, request->new_inode)].used_dirs++;
    write_counts(request, mkdir_counted);
}

static void mkdir_linked(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->stat.links == 0xffffU) {
        finish(request, AETHER_LIMIT);
        return;
    }
    request->stat.links++;
    write_inode(request, request->inode, &request->stat, request->pointers,
                false, mkdir_parent_written);
}

static void mkdir_inode_written(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    dir_insert(request, (uint32_t)request->image_stat.inode, DIR_TYPE_DIRECTORY,
               mkdir_linked);
}

static void mkdir_data_written(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->image_stat =
        (struct aether_fs_stat){.inode = request->new_inode,
                                .size = fs->block_size,
                                .blocks = fs->block_size / 512,
                                .mode = 0040000U | request->create_mode,
                                .uid = request->create_uid,
                                .gid = request->create_gid,
                                .atime = fs->time,
                                .mtime = fs->time,
                                .ctime = fs->time,
                                .links = 2};
    memset(request->image_pointers, 0, sizeof(request->image_pointers));
    request->image_pointers[0] = request->new_block;
    write_inode(request, request->new_inode, &request->image_stat,
                request->image_pointers, false, mkdir_inode_written);
}

static void mkdir_block_allocated(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->allocated == 0 || request->allocated >= fs->blocks) {
        finish(request, AETHER_FAULT);
        return;
    }
    request->new_block = request->allocated;
    memset(request->spare, 0, fs->block_size);
    /* "." and ".." tile the first block of a fresh directory exactly. */
    put32(request->spare, request->new_inode);
    put16(request->spare + 4, 12);
    request->spare[6] = 1;
    request->spare[7] = (uint8_t)DIR_TYPE_DIRECTORY;
    request->spare[8] = '.';
    put32(request->spare + 12, request->inode);
    put16(request->spare + 16, (uint16_t)(fs->block_size - 12));
    request->spare[18] = 2;
    request->spare[19] = (uint8_t)DIR_TYPE_DIRECTORY;
    request->spare[20] = '.';
    request->spare[21] = '.';
    write_block(request, request->new_block, request->spare,
                mkdir_data_written);
}

static void mkdir_inode_allocated(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->allocated == 0 || request->allocated > fs->inodes) {
        finish(request, AETHER_FAULT);
        return;
    }
    request->new_inode = request->allocated;
    alloc_block(request, mkdir_block_allocated);
}

static void mkdir_checked(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->entry_inode != 0) {
        finish(request, AETHER_EXISTS);
        return;
    }
    alloc_inode(request, mkdir_inode_allocated);
}

static void mkdir_begin(struct blockfs_request *request) {
    dir_lookup(request, mkdir_checked);
}

static void unlink_check_run(struct blockfs_request *request, int result);
static void unlink_check_scan(struct blockfs_request *request, int result);
static void unlink_check_mapped(struct blockfs_request *request, int result);
static void unlink_loaded(struct blockfs_request *request, int result);

static void unlink_parent_written(struct blockfs_request *request, int result) {
    mutated(request, result);
}

/* Back on the parent once the child is gone. */
static void unlinked(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->stat = request->parent_stat;
    memcpy(request->pointers, request->parent_pointers,
           sizeof(request->parent_pointers));
    request->inode = request->parent_inode;
    if ((request->image_stat.mode & 0170000U) != 0040000U) {
        mutated(request, AETHER_OK);
        return;
    }
    /* A subdirectory also costs its parent a link and a used-dir slot. */
    if (request->stat.links == 0) {
        finish(request, AETHER_INVALID);
        return;
    }
    request->stat.links--;
    request->stat.mtime = fs->time;
    request->stat.ctime = fs->time;
    write_inode(request, request->inode, &request->stat, request->pointers,
                false, unlink_parent_written);
}

static void unlink_inode_written(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    /* Persist the directory count with the inode bitmap update. */
    if ((request->image_stat.mode & 0170000U) == 0040000U) {
        uint32_t group =
            group_of_inode(request->fs, (uint32_t)request->image_stat.inode);
        if (request->fs->group[group].used_dirs > 0)
            request->fs->group[group].used_dirs--;
    }
    free_inode(request, (uint32_t)request->image_stat.inode, unlinked);
}

static void unlink_released(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->image_stat.size = 0;
    request->image_stat.blocks = 0;
    request->image_stat.links = 0;
    request->image_stat.mtime = request->fs->time;
    write_inode(request, (uint32_t)request->image_stat.inode,
                &request->image_stat, request->image_pointers, true,
                unlink_inode_written);
}

static void unlink_entry_written(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    release_start(request, 0, unlink_released);
}

static void unlink_clear_entry(struct blockfs_request *request) {
    read_into(request, request->entry_block, request->buffer_data,
              unlink_loaded);
}

static void unlink_check_mapped(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->mapped == 0) {
        finish(request, AETHER_INVALID);
        return;
    }
    read_into(request, request->mapped, request->buffer_data,
              unlink_check_scan);
}

static void unlink_check_run(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if ((uint64_t)request->index * fs->block_size >= request->stat.size) {
        unlink_clear_entry(request);
        return;
    }
    request->map_resume = unlink_check_mapped;
    map_start(request, request->index, false);
}

/* A directory may only be removed when it holds nothing but "." and "..". */
static void unlink_check_scan(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    uint32_t offset = 0;
    while (offset < fs->block_size) {
        uint32_t rec_len = 0;
        uint32_t inode = 0;
        uint32_t name_length = 0;
        uint8_t type = 0;
        if (!dirent_read(fs, request->buffer_data, offset,
                         fs->block_size - offset, &rec_len, &inode,
                         &name_length, &type)) {
            finish(request, AETHER_INVALID);
            return;
        }
        bool dot = name_length == 1 && request->buffer_data[offset + 8] == '.';
        bool dotdot = name_length == 2 &&
                      request->buffer_data[offset + 8] == '.' &&
                      request->buffer_data[offset + 9] == '.';
        if (inode != 0 && !dot && !dotdot) {
            finish(request, AETHER_FS_NOT_EMPTY);
            return;
        }
        offset += rec_len;
    }
    request->index++;
    unlink_check_run(request, AETHER_OK);
}

static void unlink_child_loaded(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    /* Make the child the active inode; the parent waits in parent_stat. */
    request->stat = request->image_stat;
    memcpy(request->pointers, request->image_pointers,
           sizeof(request->image_pointers));
    if ((request->stat.mode & 0170000U) == 0040000U) {
        request->index = 0;
        unlink_check_run(request, AETHER_OK);
        return;
    }
    unlink_clear_entry(request);
}

/* Zero the entry at `offset` inside a loaded directory block. */
static uint32_t entry_clear(struct blockfs *fs, uint8_t *bytes, uint32_t offset,
                            uint32_t rec_len, uint32_t previous_offset,
                            uint32_t previous_rec_len) {
    if (previous_rec_len != 0 && le32(bytes + previous_offset) == 0) {
        rec_len += previous_rec_len;
        offset = previous_offset;
    }
    put32(bytes + offset, 0);
    put16(bytes + offset + 4, (uint16_t)rec_len);
    if (fs->filetype) {
        bytes[offset + 6] = 0;
        bytes[offset + 7] = 0;
    } else {
        put16(bytes + offset + 6, 0);
    }
    return offset;
}

static void unlink_loaded(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    entry_clear(request->fs, request->buffer_data, request->entry_offset,
                request->entry_rec_len, request->entry_prev_offset,
                request->entry_prev_rec_len);
    write_block(request, request->entry_block, request->buffer_data,
                unlink_entry_written);
}

static void unlink_looked(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->entry_inode == 0) {
        finish(request, AETHER_NOT_FOUND);
        return;
    }
    if ((request->name_length == 1 && request->name[0] == '.') ||
        (request->name_length == 2 && request->name[0] == '.' &&
         request->name[1] == '.')) {
        finish(request, AETHER_INVALID);
        return;
    }
    load_inode(request, request->entry_inode, unlink_child_loaded);
}

static void unlink_begin(struct blockfs_request *request) {
    request->parent_inode = request->inode;
    request->parent_stat = request->stat;
    memcpy(request->parent_pointers, request->pointers,
           sizeof(request->parent_pointers));
    dir_lookup(request, unlink_looked);
}

static void write_next(struct blockfs_request *request, int result);

static void write_merged_written(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->done_bytes += request->chunk;
    write_next(request, AETHER_OK);
}

static void write_merged(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    uint32_t offset = (uint32_t)(request->chunk_position % fs->block_size);
    memcpy(request->buffer_data + offset,
           (const uint8_t *)request->output + request->done_bytes,
           request->chunk);
    write_block(request, request->mapped, request->buffer_data,
                write_merged_written);
}

static void write_direct_written(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->done_bytes += request->chunk;
    write_next(request, AETHER_OK);
}

static void write_mapped(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->mapped == 0) {
        finish(request, AETHER_FAULT);
        return;
    }
    uint32_t offset = (uint32_t)(request->chunk_position % fs->block_size);
    if (offset == 0 && request->chunk == fs->block_size) {
        write_block(request, request->mapped,
                    (const uint8_t *)request->output + request->done_bytes,
                    write_direct_written);
        return;
    }
    read_into(request, request->mapped, request->buffer_data, write_merged);
}

static void write_inode_written(struct blockfs_request *request, int result) {
    mutated(request, result);
}

static void write_next(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->done_bytes == request->capacity) {
        if (request->position + request->capacity > request->stat.size)
            request->stat.size = request->position + request->capacity;
        request->stat.mtime = fs->time;
        request->stat.ctime = fs->time;
        request->transferred = request->capacity;
        write_inode(request, request->inode, &request->stat, request->pointers,
                    false, write_inode_written);
        return;
    }
    request->chunk_position = request->position + request->done_bytes;
    uint32_t offset = (uint32_t)(request->chunk_position % fs->block_size);
    uint32_t chunk = fs->block_size - offset;
    if (chunk > request->capacity - request->done_bytes)
        chunk = request->capacity - request->done_bytes;
    request->chunk = chunk;
    request->map_resume = write_mapped;
    map_start(request, request->chunk_position / fs->block_size, true);
}

static void write_begin(struct blockfs_request *request) {
    if (request->position + request->capacity > FILE_SIZE_MAX) {
        finish(request, AETHER_INVALID);
        return;
    }
    request->done_bytes = 0;
    write_next(request, AETHER_OK);
}

static void truncated(struct blockfs_request *request, int result);

static void truncate_tail_written(struct blockfs_request *request, int result) {
    truncated(request, result);
}

static void truncate_tail_loaded(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    uint32_t offset = (uint32_t)(request->stat.size % fs->block_size);
    memset(request->buffer_data + offset, 0, fs->block_size - offset);
    write_block(request, request->mapped, request->buffer_data,
                truncate_tail_written);
}

static void truncate_tail_mapped(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->mapped == 0) {
        truncated(request, AETHER_OK);
        return;
    }
    read_into(request, request->mapped, request->buffer_data,
              truncate_tail_loaded);
}

static void truncated(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->stat.mtime = request->fs->time;
    request->stat.ctime = request->fs->time;
    write_inode(request, request->inode, &request->stat, request->pointers,
                false, mutated);
}

static void truncate_released(struct blockfs_request *request, int result) {
    struct blockfs *fs = request->fs;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->stat.size = request->position;
    if (request->position == 0 || request->position % fs->block_size == 0) {
        truncated(request, AETHER_OK);
        return;
    }
    /* The block holding the new end keeps its head and loses its tail. */
    request->map_resume = truncate_tail_mapped;
    map_start(request, request->position / fs->block_size, false);
}

static void truncate_begin(struct blockfs_request *request) {
    struct blockfs *fs = request->fs;
    uint64_t size = request->position;
    if (size > FILE_SIZE_MAX) {
        finish(request, AETHER_INVALID);
        return;
    }
    if (size >= request->stat.size) {
        /* Growing only moves the size; the gap reads back as zeroes. */
        request->stat.size = size;
        truncated(request, AETHER_OK);
        return;
    }
    uint32_t keep = (uint32_t)((size + fs->block_size - 1) / fs->block_size);
    release_start(request, keep, truncate_released);
}

/* Writing the mode is writing the inode, and nothing else: the block tree, the
 * length and the link count are all as they were found. */
static void chmod_written(struct blockfs_request *request, int result) {
    finish(request, result);
}

static void chown_written(struct blockfs_request *request, int result) {
    finish(request, result);
}

/* Hand an inode to somebody else. */
static void chown_begin(struct blockfs_request *request) {
    request->stat.uid = request->create_uid;
    request->stat.gid = request->create_gid;
    request->stat.ctime = request->fs->time;
    write_inode(request, request->inode, &request->stat, request->pointers,
                false, chown_written);
}

static void chmod_begin(struct blockfs_request *request, uint32_t type) {
    uint32_t mode = (uint32_t)request->position;
    request->stat.mode = type | (mode & 07777U);
    request->stat.ctime = request->fs->time;
    write_inode(request, request->inode, &request->stat, request->pointers,
                false, chmod_written);
}

/* Setting the two times an inode keeps that are not the change time. */
static void utimens_written(struct blockfs_request *request, int result) {
    finish(request, result);
}

static void utimens_begin(struct blockfs_request *request) {
    struct blockfs *fs = request->fs;
    const struct aether_fs_times *times = &request->times;
    bool changed = false;
    if (times->atime_nanoseconds != AETHER_FS_UTIME_OMIT) {
        request->stat.atime = times->atime_nanoseconds == AETHER_FS_UTIME_NOW
                                  ? fs->time
                                  : (uint64_t)times->atime_seconds;
        changed = true;
    }
    if (times->mtime_nanoseconds != AETHER_FS_UTIME_OMIT) {
        request->stat.mtime = times->mtime_nanoseconds == AETHER_FS_UTIME_NOW
                                  ? fs->time
                                  : (uint64_t)times->mtime_seconds;
        changed = true;
    }
    /* Both omitted is a call that asks for nothing, and writing the inode back
     * unchanged would cost a block read, a block write and a flush to say so.
     */
    if (!changed) {
        mutated(request, AETHER_OK);
        return;
    }
    /* Setting a time is a change like any other, and the change time is what
       says so. */
    request->stat.ctime = fs->time;
    write_inode(request, request->inode, &request->stat, request->pointers,
                false, utimens_written);
}

static void parse_inode_mutation(struct blockfs_request *request,
                                 uint32_t type) {
    switch (request->operation) {
    case AETHER_FS_CREATE:
    case AETHER_FS_MKDIR:
    case AETHER_FS_UNLINK:
        if (type != 0040000U) {
            finish(request, AETHER_WRONG_TYPE);
            return;
        }
        if (request->operation == AETHER_FS_CREATE)
            create_begin(request);
        else if (request->operation == AETHER_FS_MKDIR)
            mkdir_begin(request);
        else
            unlink_begin(request);
        return;
    case AETHER_FS_COMMIT:
    case AETHER_FS_TRUNCATE:
        if (type != 0100000U) {
            finish(request, AETHER_WRONG_TYPE);
            return;
        }
        if (request->operation == AETHER_FS_COMMIT)
            write_begin(request);
        else
            truncate_begin(request);
        return;
    case AETHER_FS_CHMOD:
        /* The type was checked before this was reached, and is kept: what an
           inode is does not change because its permissions did. */
        chmod_begin(request, type);
        return;
    case AETHER_FS_CHOWN:
        /* The type was read and is not written back -- see `chown_begin`. */
        chown_begin(request);
        return;
    case AETHER_FS_UTIMENS:
        utimens_begin(request);
        return;
    case AETHER_FS_RENAME:
        /* A rename names no inode of its own: the directory it was handed is
         * only the one the destination is in, and everything else it needs
         * travels in the region. */
        rename_begin(request);
        return;
    default:
        finish(request, AETHER_NOT_SUPPORTED);
        return;
    }
}

/* ---------------------------------------------------------------- rename */

/* Giving a name a different name, which is the one operation that touches two
 * directories: the entry leaves one and joins the other, and both record the
 * change in their own times. */

/* The first walk: the name being moved, in the directory it is leaving. */
static void rename_begin(struct blockfs_request *request) {
    request->source_parent = request->inode;
    request->source_parent_stat = request->stat;
    memcpy(request->source_parent_pointers, request->pointers,
           sizeof(request->source_parent_pointers));
    dir_lookup(request, rename_source_looked);
}

static void rename_source_looked(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->entry_inode == 0) {
        finish(request, AETHER_NOT_FOUND);
        return;
    }
    if ((request->name_length == 1 && request->name[0] == '.') ||
        (request->name_length == 2 && request->name[0] == '.' &&
         request->name[1] == '.')) {
        finish(request, AETHER_INVALID);
        return;
    }
    /* The position is kept before the inode is read, because reading it goes
       through the same buffers the walk used. */
    request->source_child = request->entry_inode;
    request->source_entry_type = request->entry_type;
    request->source_entry_block = request->entry_block;
    request->source_entry_offset = request->entry_offset;
    request->source_entry_rec_len = request->entry_rec_len;
    request->source_entry_prev_offset = request->entry_prev_offset;
    request->source_entry_prev_rec_len = request->entry_prev_rec_len;
    load_inode(request, request->source_child, rename_child_loaded);
}

static void rename_child_loaded(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->moved_stat = request->image_stat;
    memcpy(request->moved_pointers, request->image_pointers,
           sizeof(request->moved_pointers));
    request->rename_directory =
        (request->moved_stat.mode & 0170000U) == 0040000U;
    /* The name it is to have is put where the second walk will look for it. */
    memcpy(request->name, request->target_name,
           (size_t)request->target_name_length + 1);
    request->name_length = request->target_name_length;
    dir_lookup_in(request, request->target_parent, request->target_name,
                  request->target_name_length, rename_target_looked);
}

/* The second walk has read the destination directory's own inode, so what it
 * found is still in the entry slots and the directory it found it in is in
 * stat. */
static void rename_target_looked(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->replaced = request->entry_inode;
    request->replaced_entry_block = request->entry_block;
    request->replaced_entry_offset = request->entry_offset;
    request->replaced_entry_rec_len = request->entry_rec_len;
    request->replaced_entry_prev_offset = request->entry_prev_offset;
    request->replaced_entry_prev_rec_len = request->entry_prev_rec_len;
    /* The walk has read the destination directory's own inode and left it as
     * the active one, so this is where it is put somewhere the walks still to
     * come will not write over: every one of them makes some directory the
     * active inode. */
    request->target_parent_stat = request->stat;
    memcpy(request->target_parent_pointers, request->pointers,
           sizeof(request->target_parent_pointers));
    if (request->replaced == 0) {
        rename_decide(request, 0);
        return;
    }
    load_inode(request, request->replaced, rename_replaced_loaded);
}

/* What the destination holds has been read; the decision can now be made on
   facts about the entry rather than about its inode number. */
static void rename_replaced_loaded(struct blockfs_request *request,
                                   int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->replaced_stat = request->image_stat;
    memcpy(request->replaced_pointers, request->image_pointers,
           sizeof(request->replaced_pointers));
    rename_decide(request, (uint32_t)request->image_stat.inode);
}

/* What the destination already holds decides whether the rename may happen at
 * all, and the answer is a fact about the two entries rather than about either
 * one: what is moving and what is being landed on have to be the same kind of
 * thing, and a directory may only land on one that holds nothing. */
static void rename_decide(struct blockfs_request *request, uint32_t replaced) {
    if (replaced == 0) {
        rename_insert(request);
        return;
    }
    if (replaced == request->source_child) {
        /* The name it is already under: there is nothing to change, and
           nothing to write for having been asked. */
        finish(request, AETHER_OK);
        return;
    }
    bool displaced_directory =
        (request->replaced_stat.mode & 0170000U) == 0040000U;
    if (displaced_directory && !request->rename_directory) {
        finish(request, AETHER_FS_IS_DIRECTORY);
        return;
    }
    if (!displaced_directory && request->rename_directory) {
        finish(request, AETHER_FS_NOT_DIRECTORY);
        return;
    }
    if (!displaced_directory) {
        rename_insert(request);
        return;
    }
    /* A directory may only be landed on when it holds nothing but itself. */
    request->stat = request->replaced_stat;
    memcpy(request->pointers, request->replaced_pointers,
           sizeof(request->replaced_pointers));
    request->index = 0;
    request->entry_inode = 0;
    request->lookup_any = true;
    request->lookup_found = false;
    request->dir_resume = rename_decide_empty;
    dir_lookup_step(request);
}

static void rename_decide_empty(struct blockfs_request *request, int result) {
    request->lookup_any = false;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->entry_inode != 0) {
        finish(request, AETHER_FS_NOT_EMPTY);
        return;
    }
    rename_insert(request);
}

/* The new name goes in first, so that at no point does the thing being moved
 * have no name at all. */
static void rename_insert(struct blockfs_request *request) {
    if (request->replaced == 0) {
        rename_insert_here(request);
        return;
    }
    request->stat = request->replaced_stat;
    memcpy(request->pointers, request->replaced_pointers,
           sizeof(request->replaced_pointers));
    read_into(request, request->replaced_entry_block, request->buffer_data,
              rename_clear_replaced);
}

static void rename_clear_replaced(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    entry_clear(request->fs, request->buffer_data,
                request->replaced_entry_offset, request->replaced_entry_rec_len,
                request->replaced_entry_prev_offset,
                request->replaced_entry_prev_rec_len);
    write_block(request, request->replaced_entry_block, request->buffer_data,
                rename_replaced_stripped);
}

static void rename_replaced_stripped(struct blockfs_request *request,
                                     int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->stat = request->replaced_stat;
    memcpy(request->pointers, request->replaced_pointers,
           sizeof(request->replaced_pointers));
    release_start(request, 0, rename_replaced_released);
}

static void rename_replaced_released(struct blockfs_request *request,
                                     int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->replaced_stat.size = 0;
    request->replaced_stat.blocks = 0;
    request->replaced_stat.links = 0;
    request->replaced_stat.mtime = request->fs->time;
    write_inode(request, request->replaced, &request->replaced_stat,
                request->replaced_pointers, true, rename_replaced_written);
}

static void rename_replaced_written(struct blockfs_request *request,
                                    int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if ((request->replaced_stat.mode & 0170000U) == 0040000U) {
        uint32_t group = group_of_inode(request->fs, request->replaced);
        if (request->fs->group[group].used_dirs > 0)
            request->fs->group[group].used_dirs--;
    }
    free_inode(request, request->replaced, rename_replaced_freed);
}

static void rename_replaced_freed(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    rename_insert_here(request);
}

static void rename_insert_here(struct blockfs_request *request) {
    request->stat = request->target_parent_stat;
    memcpy(request->pointers, request->target_parent_pointers,
           sizeof(request->target_parent_pointers));
    request->inode = request->target_parent;
    memcpy(request->name, request->target_name,
           (size_t)request->target_name_length + 1);
    request->name_length = request->target_name_length;
    dir_insert(request, request->source_child, request->source_entry_type,
               rename_inserted);
}

/* The new name is in place; the old one comes out. */
static void rename_inserted(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->target_parent_stat = request->stat;
    memcpy(request->target_parent_pointers, request->pointers,
           sizeof(request->target_parent_pointers));
    dir_lookup_in(request, request->source_parent, request->source_name,
                  request->source_name_length, rename_source_found_again);
}

static void rename_source_found_again(struct blockfs_request *request,
                                      int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->entry_inode != request->source_child) {
        /* The name that was there a moment ago is not the one being moved: it
         * is already the name it was given, which happens when the two names
         * are one entry and the rename was asked for by both. */
        finish(request, AETHER_FAULT);
        return;
    }
    read_into(request, request->entry_block, request->buffer_data,
              rename_clear_source);
}

/* Where the name has been found this time is where it is taken out -- not
   where the first walk found it, which the insertion may have moved. */
static void rename_clear_source(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    entry_clear(request->fs, request->buffer_data, request->entry_offset,
                request->entry_rec_len, request->entry_prev_offset,
                request->entry_prev_rec_len);
    write_block(request, request->entry_block, request->buffer_data,
                rename_source_cleared);
}

static void rename_source_cleared(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->rename_two_parents =
        request->source_parent != request->target_parent;
    /* The directory a name left has one subdirectory fewer and the one it
     * arrived in has one more, which is only true when it really left -- a
     * directory renamed inside its own parent is still that parent's child. */
    if (request->rename_two_parents && request->rename_directory) {
        if (request->source_parent_stat.links == 0 ||
            request->target_parent_stat.links == 0xffffU) {
            finish(request, AETHER_INVALID);
            return;
        }
        request->source_parent_stat.links--;
        request->target_parent_stat.links++;
    }
    if (request->replaced != 0 &&
        (request->replaced_stat.mode & 0170000U) == 0040000U) {
        if (request->target_parent_stat.links == 0) {
            finish(request, AETHER_INVALID);
            return;
        }
        request->target_parent_stat.links--;
    }
    if (!request->rename_two_parents || !request->rename_directory) {
        rename_write_parents(request, AETHER_OK);
        return;
    }
    /* A directory that has changed parents has a ".." that still names the
     * directory it came from. */
    request->stat = request->moved_stat;
    memcpy(request->pointers, request->moved_pointers,
           sizeof(request->moved_pointers));
    request->name[0] = '.';
    request->name[1] = '.';
    request->name[2] = 0;
    request->name_length = 2;
    request->index = 0;
    request->entry_inode = 0;
    request->lookup_any = false;
    request->lookup_found = false;
    request->dir_resume = rename_dotted_found;
    dir_lookup_step(request);
}

static void rename_dotted_found(struct blockfs_request *request, int result) {
    request->lookup_any = false;
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (request->entry_inode == 0) {
        finish(request, AETHER_FAULT);
        return;
    }
    /* The entry slots are not written over by a read of the block they were
       found in, so the position is still good here. */
    read_into(request, request->entry_block, request->buffer_data,
              rename_clear_dotted);
}

static void rename_clear_dotted(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    entry_clear(request->fs, request->buffer_data, request->entry_offset,
                request->entry_rec_len, request->entry_prev_offset,
                request->entry_prev_rec_len);
    write_block(request, request->entry_block, request->buffer_data,
                rename_dotted_stripped);
}

/* The old ".." is out of the way, so the new one goes in -- the same insertion
   every directory uses, which finds the room the removal just left. */
static void rename_dotted_stripped(struct blockfs_request *request,
                                   int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->stat = request->moved_stat;
    memcpy(request->pointers, request->moved_pointers,
           sizeof(request->moved_pointers));
    request->inode = request->source_child;
    request->name[0] = '.';
    request->name[1] = '.';
    request->name[2] = 0;
    request->name_length = 2;
    dir_insert(request, request->target_parent, DIR_TYPE_DIRECTORY,
               rename_dotted_written);
}

static void rename_dotted_written(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    write_inode(request, request->source_child, &request->stat,
                request->pointers, false, rename_write_parents);
}

static void rename_write_parents(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    if (!request->rename_two_parents) {
        request->target_parent_stat.mtime = request->fs->time;
        request->target_parent_stat.ctime = request->fs->time;
        write_inode(request, request->target_parent,
                    &request->target_parent_stat,
                    request->target_parent_pointers, false, rename_finished);
        return;
    }
    request->source_parent_stat.mtime = request->fs->time;
    request->source_parent_stat.ctime = request->fs->time;
    write_inode(request, request->source_parent, &request->source_parent_stat,
                request->source_parent_pointers, false, rename_source_written);
}

static void rename_source_written(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    request->target_parent_stat.mtime = request->fs->time;
    request->target_parent_stat.ctime = request->fs->time;
    write_inode(request, request->target_parent, &request->target_parent_stat,
                request->target_parent_pointers, false, rename_finished);
}

static void rename_finished(struct blockfs_request *request, int result) {
    if (result != AETHER_OK) {
        finish(request, result);
        return;
    }
    /* Nothing is written back. */
    mutated(request, AETHER_OK);
}

static void flush_begin(struct blockfs_request *request) {
    struct blockfs *fs = request->fs;
    if (fs->flush == NULL) {
        finish(request, AETHER_NOT_SUPPORTED);
        return;
    }
    request->step = flushed;
    request->io = NULL;
    request->state = (uint32_t)FLUSH;
    int result = fs->flush(fs->disk, request, received);
    if (result != AETHER_OK)
        finish(request, result);
}

/* What the superblock said about this filesystem's room when it was mounted. */
static void report_space(struct blockfs_request *request) {
    const struct blockfs *fs = request->fs;
    struct aether_fs_space *space = request->output;
    *space = (struct aether_fs_space){.block_size = fs->block_size,
                                      .blocks = fs->blocks,
                                      .free_blocks = fs->free_blocks,
                                      .reserved_blocks = fs->reserved_blocks,
                                      .inodes = fs->inodes,
                                      .free_inodes = fs->free_inodes};
    request->transferred = sizeof(struct aether_fs_space);
    finish(request, AETHER_OK);
}

int blockfs_mount(struct blockfs *fs, struct blockfs_request *request,
                  blockfs_read read, blockfs_write write, blockfs_flush flush,
                  void *disk, uint64_t sectors, uint32_t transfer_size,
                  blockfs_done done, void *context) {
    if (request->busy || sectors < 4 || read == NULL || done == NULL)
        return AETHER_INVALID;
    *fs = (struct blockfs){.read = read,
                           .write = write,
                           .flush = flush,
                           .disk = disk,
                           .transfer_size = transfer_size,
                           .sectors = sectors};
    *request = (struct blockfs_request){.fs = fs,
                                        .done = done,
                                        .context = context,
                                        .busy = true,
                                        .state = SUPERBLOCK};
    int result = read(disk, 2, 1024, request, received);
    if (result != AETHER_OK)
        request->busy = false;
    return result;
}

int blockfs_start(struct blockfs *fs, struct blockfs_request *request,
                  uint32_t operation, uint64_t inode, uint64_t offset,
                  uint32_t mode, uint32_t uid, uint32_t gid, void *buffer,
                  uint32_t length, blockfs_done done, void *context) {
    if (!fs->ready || request->busy || done == NULL || offset > FILE_SIZE_MAX)
        return AETHER_INVALID;
    if (operation < AETHER_FS_STAT || operation > AETHER_FS_FLUSH)
        return AETHER_NOT_SUPPORTED;
    bool creating =
        operation == AETHER_FS_CREATE || operation == AETHER_FS_MKDIR;
    uint32_t type = mode & 0170000U;
    if ((mode & ~0177777U) != 0 || (!creating && mode != 0) ||
        (type != 0 &&
         (operation != AETHER_FS_CREATE ||
          (type != 0100000U && type != 0140000U && type != 0120000U))))
        return AETHER_INVALID;
    if (!creating && operation != AETHER_FS_CHOWN && (uid != 0 || gid != 0))
        return AETHER_INVALID;
    bool mutating = operation >= AETHER_FS_CREATE;
    if (mutating && fs->write == NULL)
        return AETHER_DENIED;
    switch (operation) {
    case AETHER_FS_STAT:
    case AETHER_FS_LOOKUP:
    case AETHER_FS_CREATE:
    case AETHER_FS_MKDIR:
    case AETHER_FS_UNLINK:
        if (buffer == NULL || length < sizeof(struct aether_fs_stat) ||
            offset != 0 || inode == 0)
            return AETHER_INVALID;
        break;
    case AETHER_FS_ENUMERATE:
        if (buffer == NULL || length < sizeof(struct aether_fs_dirent) ||
            inode == 0)
            return AETHER_INVALID;
        break;
    case AETHER_FS_FETCH:
    case AETHER_FS_COMMIT:
        if (buffer == NULL || length == 0 || inode == 0)
            return AETHER_INVALID;
        break;
    case AETHER_FS_STATS:
        if (buffer == NULL || length < sizeof(struct aether_fs_space) ||
            offset != 0 || inode != 0)
            return AETHER_INVALID;
        break;
    case AETHER_FS_TRUNCATE:
        if (buffer != NULL || length != 0 || inode == 0)
            return AETHER_INVALID;
        break;
    case AETHER_FS_CHMOD:
        if (buffer != NULL || length != 0 || inode == 0 ||
            (offset & ~(uint64_t)07777) != 0)
            return AETHER_INVALID;
        break;
    case AETHER_FS_CHOWN:
        /* Two numbers and nothing else: no buffer, no length, no offset. */
        if (buffer != NULL || length != 0 || offset != 0 || inode == 0)
            return AETHER_INVALID;
        break;
    case AETHER_FS_UTIMENS:
        /* The only call that carries its argument inwards: every other one
         * either names a number in `offset` or is a buffer the service is to
         * fill, and this one hands over four numbers that are already the
         * answer. */
        if (buffer == NULL || length != sizeof(struct aether_fs_times) ||
            offset != 0 || inode == 0)
            return AETHER_INVALID;
        break;
    case AETHER_FS_RENAME:
        /* Two NUL-terminated names with nothing between them, ending exactly at
         * the end of the region. */
        if (buffer == NULL || length < 4 || offset == 0 ||
            offset > fs->inodes || inode == 0 || inode > fs->inodes)
            return AETHER_INVALID;
        break;
    case AETHER_FS_FLUSH:
        if (buffer != NULL || length != 0 || inode != 0 || offset != 0)
            return AETHER_INVALID;
        break;
    default:
        return AETHER_NOT_SUPPORTED;
    }
    if (operation != AETHER_FS_FLUSH && operation != AETHER_FS_STATS &&
        (inode == 0 || inode > fs->inodes))
        return AETHER_INVALID;
    /* Everything a request is made of is cleared; the indirect blocks the last
       request kept are not, because their numbers are cleared with the rest
       and a slot is one this request has filled only once its number is set. */
    memset(request, 0, offsetof(struct blockfs_request, indirect_cache));
    request->fs = fs;
    request->done = done;
    request->context = context;
    request->busy = true;
    request->mutating = mutating;
    request->operation = operation;
    request->inode = (uint32_t)inode;
    request->position = offset;
    request->output = buffer;
    request->capacity = length;
    request->create_mode = mode;
    request->create_uid = uid;
    request->create_gid = gid;
    if (operation == AETHER_FS_UTIMENS)
        memcpy(&request->times, buffer, sizeof(request->times));
    if (operation == AETHER_FS_RENAME) {
        /* The two names are kept as they were given, and split here rather than
         * walked: what is moving comes out of `offset`'s directory and what it
         * is to be called goes into `inode`'s. */
        const char *bytes = buffer;
        uint32_t first = 0;
        while (first < length && bytes[first] != 0)
            ++first;
        if (first == 0 || first > AETHER_FS_NAME_MAX || first + 1 >= length) {
            request->busy = false;
            return AETHER_INVALID;
        }
        uint32_t second = 0;
        while (first + 1 + second < length && bytes[first + 1 + second] != 0)
            ++second;
        if (second == 0 || second > AETHER_FS_NAME_MAX ||
            first + 1 + second + 1 != length) {
            request->busy = false;
            return AETHER_INVALID;
        }
        memcpy(request->source_name, bytes, (size_t)first + 1);
        request->source_name_length = first;
        memcpy(request->target_name, bytes + first + 1, (size_t)second + 1);
        request->target_name_length = second;
        request->source_parent = (uint32_t)offset;
        request->target_parent = (uint32_t)inode;
    }
    if (operation == AETHER_FS_LOOKUP || operation == AETHER_FS_CREATE ||
        operation == AETHER_FS_MKDIR || operation == AETHER_FS_UNLINK) {
        const char *name = buffer;
        while (request->name_length < length &&
               request->name_length <= AETHER_FS_NAME_MAX &&
               name[request->name_length] != 0) {
            if (name[request->name_length] == '/')
                break;
            request->name[request->name_length] = name[request->name_length];
            ++request->name_length;
        }
        if (request->name_length == 0 ||
            request->name_length > AETHER_FS_NAME_MAX ||
            request->name_length == length || name[request->name_length] != 0) {
            request->busy = false;
            return AETHER_INVALID;
        }
    }
    if (type == 0120000U) {
        const uint8_t *target = link_target(request);
        size_t available = length - request->name_length - 1;
        size_t size = strnlen((const char *)target, available);
        if (size == 0 || size == available || size >= fs->block_size) {
            request->busy = false;
            return AETHER_INVALID;
        }
        request->link_length = (uint32_t)size;
    }
    if (operation == AETHER_FS_RENAME) {
        /* The first walk is the source parent's, and both of its inodes are
           needed before it: one to read, one to edit. */
        request->inode = request->source_parent;
        memcpy(request->name, request->source_name,
               (size_t)request->source_name_length + 1);
        request->name_length = request->source_name_length;
        get_inode(request);
        return AETHER_OK;
    }
    if (operation == AETHER_FS_FLUSH) {
        flush_begin(request);
        return AETHER_OK;
    }
    if (operation == AETHER_FS_STATS) {
        report_space(request);
        return AETHER_OK;
    }
    if (mutating && fs->time < UINT32_C(0x7ffffff0))
        ++fs->time;
    get_inode(request);
    return AETHER_OK;
}
