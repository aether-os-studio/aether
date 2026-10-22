#ifndef AETHER_FS_H
#define AETHER_FS_H

#include <aether/ipc.h>

#define AETHER_FS_VERSION 0x46530007U
#define AETHER_FS_NAME_MAX 255U
#define AETHER_FS_MAX_TRANSFER 65536U
#define AETHER_FS_READONLY 1U
#define AETHER_FS_WRITABLE 2U

enum aether_fs_operation {
    AETHER_FS_CONNECT = 1,
    AETHER_FS_STAT,
    AETHER_FS_LOOKUP,
    AETHER_FS_READ,
    AETHER_FS_READDIR,
    AETHER_FS_CLOSE,
    AETHER_FS_STATS,
    AETHER_FS_CREATE,
    AETHER_FS_WRITE,
    AETHER_FS_MKDIR,
    AETHER_FS_UNLINK,
    AETHER_FS_TRUNCATE,
    AETHER_FS_CHMOD,
    AETHER_FS_CHOWN,
    AETHER_FS_RENAME,
    AETHER_FS_UTIMENS,
    AETHER_FS_FLUSH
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

struct aether_fs_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t flags;
    uint64_t inode;
    uint64_t offset;
    uint64_t length;
    uint64_t mode;
    uint64_t uid;
    uint64_t gid;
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

/* READDIR fills whole records up to length; resume at the last record's next.
 */

/* TRUNCATE and CHMOD both take their argument in `offset`: the length a file is
 * to have, and the permissions an inode is to carry. */
int aether_fs_connect(aether_handle_t endpoint, aether_handle_t reply,
                      uint64_t cookie);
/* `memory_offset` selects the byte range in the transferred memory object;
 * `offset` remains the position inside the file. */
int aether_fs_request(aether_handle_t session, uint32_t operation,
                      uint64_t inode, uint64_t offset, aether_handle_t memory,
                      uint64_t memory_offset, uint32_t length, uint64_t cookie);
/* The request shape for the operations that say something about an inode's own
 * record rather than about its bytes: the two that make one, which say what it
 * is and who it belongs to, and the one that gives an existing inode away,
 * which says the second of those and nothing about the first -- `mode` is zero
 * for that call and for no other. */
int aether_fs_identity(aether_handle_t session, uint32_t operation,
                       uint64_t inode, aether_handle_t memory, uint32_t length,
                       uint64_t mode, uint64_t uid, uint64_t gid,
                       uint64_t cookie);
/* Hand a file to somebody else, or take it back. */
int aether_fs_chown(aether_handle_t session, uint64_t inode, uint64_t uid,
                    uint64_t gid, uint64_t cookie);
int aether_fs_decode(const struct aether_completion *completion,
                     struct aether_fs_control *control);

#endif
