#ifndef BLOCKFS_H
#define BLOCKFS_H

#include <aether/fs.h>
#include <stdbool.h>

/* Largest block size a request can stage in its private buffers. */
#define BLOCKFS_BLOCK_MAX 4096U
/* Group descriptors retained in memory; larger filesystems are rejected. */
#define BLOCKFS_GROUP_MAX 1024U
/* Indirect chain depth (single, double and triple indirection). */
#define BLOCKFS_LEVEL_MAX 3U
/* Depth of the block-tree walker used by truncate and unlink. */
#define BLOCKFS_TREE_MAX 4U

struct blockfs_request;

typedef void (*blockfs_io_done)(void *context, int result, void *data,
                                uint32_t length);
typedef int (*blockfs_read)(void *disk, uint64_t sector, uint32_t length,
                            void *context, blockfs_io_done complete);
typedef int (*blockfs_write)(void *disk, uint64_t sector, uint32_t length,
                             const void *data, void *context,
                             blockfs_io_done complete);
typedef int (*blockfs_flush)(void *disk, void *context,
                             blockfs_io_done complete);
typedef void (*blockfs_done)(void *context, int result, uint32_t length);
typedef void (*blockfs_resume)(struct blockfs_request *, int);

/* One group descriptor; every field is a block number or a count from the
   on-disk table, kept in host order. */
struct blockfs_group {
    uint32_t block_bitmap;
    uint32_t inode_bitmap;
    uint32_t inode_table;
    uint32_t free_blocks;
    uint32_t free_inodes;
    uint32_t used_dirs;
};

struct blockfs {
    blockfs_read read;
    blockfs_write write;
    blockfs_flush flush;
    void *disk;
    uint64_t sectors;
    uint32_t blocks;
    uint32_t inodes;
    uint32_t block_size;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t inode_size;
    uint32_t first_block;
    uint32_t groups;
    uint32_t gdt_blocks;
    uint32_t free_blocks;
    uint32_t free_inodes;
    uint32_t first_ino;
    uint32_t reserved_blocks;
    uint32_t time;
    bool filetype;
    bool linux_ids;
    bool ready;
    struct blockfs_group group[BLOCKFS_GROUP_MAX];
    uint8_t superblock[1024];
};

/* One frame of the block-tree walk that releases an indirect chain. */
struct blockfs_frame {
    uint32_t block;
    uint32_t level;
    uint32_t index;
};

/* A single filesystem operation. */
struct blockfs_request {
    struct blockfs *fs;
    blockfs_done done;
    void *context;
    void *output;
    uint32_t capacity;
    uint32_t transferred;
    uint32_t operation;
    uint32_t state;
    uint32_t inode;
    uint32_t inode_offset;
    uint32_t indirect[3];
    unsigned int depth;
    uint64_t position;
    uint32_t pointers[15];
    uint8_t inline_data[60];
    struct aether_fs_stat stat;
    struct aether_fs_times times;
    char name[AETHER_FS_NAME_MAX + 1];
    uint32_t name_length;
    bool lookup_any;
    bool lookup_found;
    bool busy;
    bool counts_dirty;
    int completion_result;

    blockfs_resume step;
    blockfs_resume inode_resume;
    blockfs_resume bitmap_resume;
    blockfs_resume meta_resume;
    blockfs_resume map_resume;
    blockfs_resume alloc_resume;
    blockfs_resume free_resume;
    blockfs_resume dir_resume;
    /* Where a walk goes when it has finished, which is not `dir_resume`: the
     * walk a rename does is entered through a helper that has to read the
     * directory's own inode first, and that read needs somewhere to keep what
     * it is to do when it is done. */
    blockfs_resume dir_lookup_resume;
    blockfs_resume tree_resume;
    blockfs_resume release_resume;
    uint8_t *io;
    bool mutating;
    bool deleted;

    uint32_t write_inode;
    uint32_t write_offset;
    uint32_t write_block;
    const struct aether_fs_stat *write_stat;
    const uint32_t *write_pointers;
    uint32_t bitmap_block;
    uint32_t bitmap_index;
    bool bitmap_value;

    uint32_t mapped;
    uint32_t map_block;
    uint32_t map_level;
    uint32_t map_parent_block;
    uint32_t map_parent_index;
    uint32_t map_pending;
    bool map_first;
    bool map_create;
    uint32_t slot[3];

    uint32_t alloc_group;
    uint32_t alloc_index;
    uint32_t allocated;
    uint32_t new_block;
    uint32_t new_inode;
    uint32_t free_block;
    uint32_t index;

    uint32_t entry_inode;
    uint32_t entry_type;
    uint32_t entry_block;
    uint32_t entry_offset;
    uint32_t entry_rec_len;
    uint32_t entry_prev_offset;
    uint32_t entry_prev_rec_len;

    char source_name[AETHER_FS_NAME_MAX + 1];
    uint32_t source_name_length;
    char target_name[AETHER_FS_NAME_MAX + 1];
    uint32_t target_name_length;
    uint32_t source_parent;
    struct aether_fs_stat source_parent_stat;
    uint32_t source_parent_pointers[15];
    uint32_t target_parent;
    struct aether_fs_stat target_parent_stat;
    uint32_t target_parent_pointers[15];
    uint32_t source_child;
    uint32_t source_entry_type;
    uint32_t source_entry_block;
    uint32_t source_entry_offset;
    uint32_t source_entry_rec_len;
    uint32_t source_entry_prev_offset;
    uint32_t source_entry_prev_rec_len;
    struct aether_fs_stat moved_stat;
    uint32_t moved_pointers[15];

    uint32_t replaced;
    struct aether_fs_stat replaced_stat;
    uint32_t replaced_pointers[15];
    uint32_t replaced_entry_block;
    uint32_t replaced_entry_offset;
    uint32_t replaced_entry_rec_len;
    uint32_t replaced_entry_prev_offset;
    uint32_t replaced_entry_prev_rec_len;
    blockfs_resume rename_resume;
    bool rename_two_parents;
    bool rename_directory;

    uint32_t release_keep;
    uint32_t release_level;
    uint32_t release_index;
    uint32_t release_root;
    uint32_t release_block;
    uint32_t release_pending;
    bool release_partial;

    uint32_t create_mode;
    uint32_t create_uid;
    uint32_t create_gid;
    uint32_t link_length;

    uint32_t parent_inode;
    struct aether_fs_stat parent_stat;
    uint32_t parent_pointers[15];

    uint32_t done_bytes;
    uint32_t chunk;
    uint64_t chunk_position;
    /* A content read that covers several blocks at once: how many, how many
       bytes, and the block whose bytes the walk last read, which is the one
       worth keeping for the walks that follow it. */
    uint32_t content_run;
    uint32_t content_length;
    uint32_t reading_block;
    uint32_t frames;
    uint32_t meta_copy;
    uint32_t meta_block;
    struct blockfs_frame frame[BLOCKFS_TREE_MAX];
    struct aether_fs_stat image_stat;
    uint32_t image_pointers[15];
    uint8_t buffer_data[BLOCKFS_BLOCK_MAX];
    uint8_t spare[BLOCKFS_BLOCK_MAX];
    /* Indirect blocks a walk has already read. A sequential read asks for the
       same tables again and again; keeping them here turns every later walk
       into a lookup, and lets one transfer cover a run of data blocks. The
       numbers are cleared when a request starts and the bytes are not: a slot
       whose number is set is one this request has filled. */
    uint32_t indirect_cache_block[4];
    uint8_t indirect_cache[4][BLOCKFS_BLOCK_MAX];
};

int blockfs_mount(struct blockfs *fs, struct blockfs_request *request,
                  blockfs_read read, blockfs_write write, blockfs_flush flush,
                  void *disk, uint64_t sectors, blockfs_done done,
                  void *context);

/* Begin a request. */
int blockfs_start(struct blockfs *fs, struct blockfs_request *request,
                  uint32_t operation, uint64_t inode, uint64_t offset,
                  uint32_t mode, uint32_t uid, uint32_t gid, void *buffer,
                  uint32_t length, blockfs_done done, void *context);

#endif
