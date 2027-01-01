#ifndef AETHER_FS_H
#define AETHER_FS_H

#include <aether/libdevice.h>

#define AETHER_FS_PROTOCOL UINT32_C(0x46530008)
#define AETHER_FS_NAME_MAX 255U
#define AETHER_FS_MUTATE UINT64_C(1)
#define AETHER_FS_LOCKS UINT64_C(2)
#define AETHER_FS_DATA 1U
#define AETHER_FS_ROOT UINT64_C(2)

enum aether_fs_operation {
    AETHER_FS_STAT = DEVICE_FIRST_METHOD,
    AETHER_FS_LOOKUP,
    AETHER_FS_FETCH,
    AETHER_FS_ENUMERATE,
    AETHER_FS_STATS,
    AETHER_FS_CREATE,
    AETHER_FS_COMMIT,
    AETHER_FS_MKDIR,
    AETHER_FS_UNLINK,
    AETHER_FS_TRUNCATE,
    AETHER_FS_CHMOD,
    AETHER_FS_CHOWN,
    AETHER_FS_RENAME,
    AETHER_FS_UTIMENS,
    AETHER_FS_FLUSH,
    /* Control arguments: inode, client token, level. Tokens are scoped to
     * the device peer. SET to UNLOCKED releases the token. A busy upgrade
     * returns the level actually held in arg[2]. QUERY takes the inode and
     * returns the highest held level in arg[0]. */
    AETHER_FS_LOCK_SET,
    AETHER_FS_LOCK_QUERY
};

enum aether_fs_lock_level {
    AETHER_FS_UNLOCKED,
    AETHER_FS_SHARED,
    AETHER_FS_RESERVED,
    AETHER_FS_PENDING,
    AETHER_FS_EXCLUSIVE
};

struct aether_fs_times {
    int64_t atime_seconds;
    int64_t atime_nanoseconds;
    int64_t mtime_seconds;
    int64_t mtime_nanoseconds;
};

#define AETHER_FS_UTIME_NOW 1073741823LL
#define AETHER_FS_UTIME_OMIT 1073741822LL

/* What a filesystem says when its answer is about a pair of entries rather than
 * about one. */
enum aether_fs_answer {
    AETHER_FS_NOT_DIRECTORY = -128,
    AETHER_FS_IS_DIRECTORY,
    AETHER_FS_NOT_EMPTY
};

struct aether_fs_stat {
    uint64_t inode;
    uint64_t size;
    uint64_t blocks;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t links;
};

/* What a filesystem says about its own room. */
struct aether_fs_space {
    uint64_t block_size;
    uint64_t blocks;
    uint64_t free_blocks;
    uint64_t reserved_blocks;
    uint64_t inodes;
    uint64_t free_inodes;
};

struct aether_fs_dirent {
    uint64_t inode;
    uint64_t next;
    uint16_t name_length;
    uint16_t type;
    uint32_t reserved;
    char name[AETHER_FS_NAME_MAX + 1];
};

struct fs_session {
    struct device_session device;
    struct device_lane *window;
};

/* One inode operation. position is a file or directory offset. start
 * selects a subrange of the mapping, including unaligned payloads. */
struct fs_command {
    uint32_t operation;
    uint64_t inode, position;
    uint32_t start, length;
    uint32_t mode, uid, gid;
};

int fs_connect(struct fs_session *session, aether_handle_t bus,
               const char *name, uint64_t required, size_t capacity);
int fs_control(struct fs_session *session, const struct fs_command *command,
               uint32_t *completed);

#endif
