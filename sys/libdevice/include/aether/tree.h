#ifndef AETHER_TREE_H
#define AETHER_TREE_H
#include <aether/libdevice.h>
#include <aether/process.h>
#include <aether/fs.h>

#define TREE_PROTOCOL UINT32_C(0x54520001)
#define TREE_MUTATE UINT64_C(1)
#define TREE_WRITEBACK UINT64_C(2)
#define TREE_ADVISORY_LOCKS UINT64_C(4)
#define TREE_NAMES 1U
#define TREE_ENTRIES 2U
#define TREE_DIRECTORY 0040000U
#define TREE_REGULAR 0100000U
#define TREE_LINK 0120000U
#define TREE_KIND 0170000U

enum tree_method {
    TREE_LOOKUP = DEVICE_FIRST_METHOD,
    TREE_DESCRIBE,
    TREE_CHILD,
    TREE_MAP,
    TREE_CREATE,
    TREE_RESIZE,
    TREE_REMOVE,
    TREE_MOVE,
    TREE_SET_MODE,
    TREE_SNAPSHOT,
    TREE_COMMIT,
    TREE_FLUSH,
    TREE_LOCK,
    TREE_UNLOCK,
    TREE_MOUNT,
    TREE_UNMOUNT,
    TREE_MOUNT_NEXT,
    TREE_SYMLINK,
    TREE_SPACE
};

struct tree_info {
    uint64_t id, size, modified;
    uint32_t mode;
};

/* Names and paths use the two shared lanes. File contents are memory
 * objects. Mapping a file does not create a shared file-position cursor. */
int tree_mount(struct device_session *tree, const char *path,
               const char *source);
int tree_unmount(struct device_session *tree, const char *path);
int tree_mount_next(struct device_session *tree, uint64_t *cursor, char **path,
                    char **source);
int tree_symlink(struct device_session *tree, const char *target,
                 const char *path);
int tree_query_space(struct device_session *tree, uint64_t inode,
                     struct aether_fs_space *space);
int tree_connect(struct device_session *tree, aether_handle_t bus,
                 const char *name, uint64_t required);
int tree_lookup(struct device_session *tree, const char *path, bool follow,
                struct tree_info *info);
int tree_describe(struct device_session *tree, uint64_t id,
                  struct tree_info *info);
int tree_child(struct device_session *tree, uint64_t parent, uint64_t *cursor,
               char **name, struct tree_info *info);
int tree_create(struct device_session *tree, const char *path, uint32_t mode,
                struct tree_info *info);
int tree_resize(struct device_session *tree, uint64_t id, uint64_t length);
int tree_set_mode(struct device_session *tree, uint64_t id,
                  uint32_t permissions);
int tree_remove(struct device_session *tree, const char *path, bool directory);
int tree_move(struct device_session *tree, uint64_t id, const char *path);
/* Stable read-only contents and metadata from a single RPC. The caller
 * owns the returned handle. Immutable archive entries share their pages. */
int64_t tree_snapshot(struct device_session *tree, uint64_t id,
                      struct tree_info *info);
int64_t tree_map(struct device_session *tree, uint64_t id, bool writable);
struct tree_images {
    struct device_session *tree;
    struct executable *head;
};
struct aether_image_source tree_images_open(struct tree_images *images,
                                            struct device_session *tree);
int tree_commit(struct device_session *tree, uint64_t id, uint64_t offset,
                size_t length);
int tree_flush(struct device_session *tree);
int tree_lock(struct device_session *tree, uint64_t id, uint64_t offset,
              uint64_t length, bool shared);
int tree_unlock(struct device_session *tree, uint64_t id, uint64_t offset,
                uint64_t length);
#endif
