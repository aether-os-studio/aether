#ifndef POSIX_VFS_H
#define POSIX_VFS_H

#include <aether/archive.h>
#include <aether/posix.h>
#include <stdbool.h>
#include <stddef.h>
#include "sessions.h"

struct posix_process;
struct posix_file_watch;

/* Filesystem attributes that become pollable when their contents change. */
struct posix_file_events {
    struct ulock lock;
    struct posix_file_watch *readers;
    bool consume_on_poll;
};

void posix_file_events_notify(struct posix_file_events *events);
extern struct posix_file_events posix_mount_events;

/* A region of addressable bytes that regular files are served out of. */
/* How many regions of bytes can be registered at once, and how many mounts
 * there can be, is what the machine and its programs are doing rather than a
 * number in this file: both live in pools that grow as they run dry, so a
 * filesystem mounted where there was no room for it is not a mount the binary
 * refused to make. */
/* How long a mount point can be. */
#define POSIX_MOUNT_PATH_MAX 256U
/* How many names one filesystem can answer under. */
#define POSIX_MOUNT_NAME_LIMIT 4
/* How long the name of a filesystem type can be. */
#define POSIX_MOUNT_TYPE_MAX 32U

struct posix_volume {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    aether_handle_t memory;
    const uint8_t *data;
    size_t size;
};

/* The paths one filesystem answers under, in the order they were given. */
struct posix_mount_names {
    char paths[POSIX_MOUNT_NAME_LIMIT][POSIX_MOUNT_PATH_MAX];
    size_t lengths[POSIX_MOUNT_NAME_LIMIT];
    size_t count;
};

/* What a mount is made from, kept so that the table can report it back. */
struct posix_mount_origin {
    const char *source;
    const char *type;
    uint32_t device;
    uint32_t flags;
};

int posix_vfs_name_add(struct posix_mount_names *names, const char *path);
int posix_vfs_name_remove(struct posix_mount_names *names, const char *path);
/* What is left of `path` below the name it is under, or NULL when it is under
 * none of them. */
const char *posix_vfs_name_relative(const struct posix_mount_names *names,
                                    const char *path);

/* What a filesystem says about its own room. */
struct posix_filesystem_space {
    uint64_t block_size;
    uint64_t blocks;
    uint64_t free_blocks;
    uint64_t reserved_blocks;
    uint64_t inodes;
    uint64_t free_inodes;
};

/* Who a file belongs to. */
struct posix_owner {
    uint32_t uid;
    uint32_t gid;
};

/* Everything a filesystem has to answer to be mounted. */
struct posix_filesystem {
    const char *name;
    /* A read-only filesystem refuses an open that asks for write access,
     * rather than accepting it and failing later at the first write. */
    bool read_only;
    /* Resolve a path to an entry, or AETHER_NOT_FOUND. */
    int (*lookup)(void *context, const char *path,
                  struct aether_archive_entry *entry);
    /* Walk one directory. */
    int (*next)(void *context, const char *path, uint64_t *position,
                struct aether_archive_entry *entry,
                char name[AETHER_POSIX_NAME_MAX]);
    /* Create an entry at a path that does not resolve. */
    int (*create)(void *context, const char *path, uint32_t mode,
                  struct posix_owner owner, struct aether_archive_entry *entry);
    int (*mknod)(void *context, const char *path, uint32_t mode,
                 uint64_t device, struct posix_owner owner,
                 struct aether_archive_entry *entry);
    /* Remove the entry a path resolves to. `directory` asks for the stronger
     * requirement that it be an empty directory. */
    int (*unlink)(void *context, const char *path, bool directory);
    /* Make a name that points somewhere else rather than holding bytes of its
     * own. */
    int (*symlink)(void *context, const char *path, const char *target,
                   struct posix_owner owner,
                   struct aether_archive_entry *entry);
    /* Give a file a second name. */
    int (*link)(void *context, uint64_t source, const char *path,
                struct aether_archive_entry *entry);
    /* Give an entry a different name. */
    int (*rename)(void *context, const char *from, const char *to);
    /* Whether an inode belongs to this filesystem. */
    bool (*owns)(void *context, uint64_t identifier);
    /* Read an inode's metadata again. */
    int (*stat)(void *context, uint64_t identifier,
                struct aether_archive_entry *entry);
    /* Fetch bytes a volume cannot describe. */
    int (*read)(void *context, uint64_t identifier, uint64_t offset,
                aether_handle_t memory, uint64_t memory_offset, size_t length,
                size_t *actual);
    struct posix_file_events *(*events)(void *context, uint64_t identifier);
    /* Move bytes a volume cannot describe, and set a file's length. `actual`
     * is how much moved, and may be short. */
    int (*write)(void *context, const struct posix_process *process,
                 uint64_t identifier, uint64_t offset, aether_handle_t memory,
                 uint64_t memory_offset, size_t length, size_t *actual);
    int (*truncate)(void *context, uint64_t identifier, uint64_t length);
    /* Set an inode's permissions. */
    int (*chmod)(void *context, uint64_t identifier, uint32_t mode);
    /* Hand an inode to somebody else. */
    int (*chown)(void *context, uint64_t identifier, uint32_t uid,
                 uint32_t gid);
    int (*utimens)(void *context, uint64_t identifier, const int64_t times[4]);
    /* Make what has been written outlive a crash. */
    int (*flush)(void *context, uint64_t identifier);
    /* How much room this filesystem has. */
    int (*stats)(void *context, struct posix_filesystem_space *space);
    /* Name an inode with an absolute path, for the two operations that hold an
     * open directory rather than the path it was opened with: listing it, and
     * changing into it. */
    int (*path)(void *context, uint64_t identifier, char *path,
                size_t capacity);
    /* What a symbolic link points at, for a link that has nothing stored
     * because where it points is not the same for every process. */
    int (*link_target)(void *context, uint64_t identifier, uint32_t pid,
                       char *target, size_t capacity);
    /* Told that this filesystem answers for `path` as well, or that it no
     * longer does. */
    int (*attach)(void *context, const char *path);
    int (*detach)(void *context, const char *path);
};

void posix_vfs_init(const struct aether_archive *archive, aether_handle_t image,
                    const uint8_t *image_data, size_t image_size);
/* Mount `filesystem` at `path`, which must already have been mounted over
 * something -- the mount hides whatever the parent had at that name. */
int posix_vfs_mount(const char *path, const struct posix_filesystem *filesystem,
                    void *context, const struct posix_mount_origin *origin);
/* Remove the mount at exactly `path`. */
int posix_vfs_unmount(const char *path, uint32_t flags);
int posix_vfs_volume(aether_handle_t memory, const uint8_t *data, size_t size);

int posix_vfs_lookup(const char *path, struct aether_archive_entry *entry);
int posix_vfs_next(const char *path, uint64_t *position,
                   struct aether_archive_entry *entry,
                   char name[AETHER_POSIX_NAME_MAX]);
/* The filesystem a path resolved in, for operations that have to consult it
 * rather than the entry alone: creating, removing, truncating. */
const struct posix_filesystem *posix_vfs_driver(const char *path,
                                                void **context);
const struct posix_filesystem *
posix_vfs_driver_hold(const char *path, void **context, void **hold);
/* The filesystem an inode belongs to, for the same reason once the path is
 * gone. NULL when no mounted filesystem claims it. */
const struct posix_filesystem *posix_vfs_owner(uint64_t identifier,
                                               void **context);
/* The same answer, held. */
const struct posix_filesystem *
posix_vfs_owner_hold(uint64_t identifier, void **context, void **hold);
void posix_vfs_release_owner(void *hold);
int posix_vfs_create(const char *path, uint32_t mode, struct posix_owner owner,
                     struct aether_archive_entry *entry);
int posix_vfs_mknod(const char *path, uint32_t mode, uint64_t device,
                    struct posix_owner owner,
                    struct aether_archive_entry *entry);
int posix_vfs_chown(uint64_t identifier, uint32_t uid, uint32_t gid);
int posix_vfs_utimens(const char *path, uint64_t identifier,
                      const int64_t times[4]);
int posix_vfs_unlink(const char *path, bool directory);
/* Make a name that points at `target`, which is stored as written and never
 * resolved. */
int posix_vfs_symlink(const char *path, const char *target,
                      struct posix_owner owner,
                      struct aether_archive_entry *entry);
/* Give the file at `source` the additional name `path`. */
int posix_vfs_link(const char *source, const char *path,
                   struct aether_archive_entry *entry);
/* Give the entry at `from` the name `to` instead. */
int posix_vfs_rename(const char *from, const char *to);
/* The volume holding `data`, or NULL when the bytes are not in one. */
const struct posix_volume *posix_vfs_volume_of(const uint8_t *data);
void posix_vfs_release_volume(const struct posix_volume *volume);
/* Space and Linux filesystem type for a path or an already held mount. */
int posix_vfs_space(const char *path, struct posix_filesystem_space *space,
                    uint32_t *type);
int posix_vfs_mount_space(const void *hold,
                          struct posix_filesystem_space *space, uint32_t *type);
/* What the mount covering `path` was asked to be, as the AETHER_POSIX_MOUNT_
 * bits, or zero when no mount covers it. */
uint32_t posix_vfs_mount_flags(const char *path);
uint32_t posix_vfs_held_mount_flags(const void *hold);
/* Whether the mount covering `path` was asked to keep everything under it as it
 * is. */
bool posix_vfs_read_only(const char *path);
/* Make the mount at `from` the mount at `to` instead. */
int posix_vfs_move_mount(const char *from, const char *to);
/* Make the mount at `from` the mount at `to` as well. */
int posix_vfs_bind_mount(const char *from, const char *to);
/* Ask the mount at `path` to be something other than what it was, with the
 * flags it is to have from then on rather than a change to the ones it has. */
int posix_vfs_remount(const char *path, uint32_t flags);
/* Whether `data`, which is where the bytes of some file are, is inside the
 * initramfs image: a file of the image is read out of the memory the image is
 * mapped in, and a file of a mounted filesystem is not. */
bool posix_vfs_image_of(const uint8_t *data);
int64_t posix_vfs_image_view(const void *data, size_t file_size, size_t total,
                             size_t prefix, uint32_t protections);
/* Whether the initramfs is still the root. */
bool posix_vfs_image_is_root(void);
/* Forget the volume served out of `memory`, which is what the old root's bytes
 * came from. */
void posix_vfs_forget_volume(aether_handle_t memory);
/* True when `path` is a prefix of `child` at a component boundary. */
bool posix_vfs_covers(const char *path, const char *child);
/* True when `path` is where something is mounted, which makes it a name no
 * filesystem below it owns. */
bool posix_vfs_mounted(const char *path);
/* The name of `full` within directory `path`, or NULL when it is not directly
 * inside it. */
const char *posix_vfs_child(const char *path, const char *full);
/* The mount table written out as text, which is what a program reads it through
 * rather than asking the server for it: this is the file behind
 * /proc/self/mountinfo, and mount(8) and findmnt(1) parse it exactly as they
 * parse a kernel's. */
size_t posix_vfs_mountinfo(char *buffer, size_t capacity, size_t offset);
size_t posix_vfs_mounts(char *buffer, size_t capacity, size_t offset);

/* The number the mount table carries, which moves whenever it is changed and is
 * the same number for two reads that are the same table. */
uint64_t posix_vfs_mount_generation(void);

/* Which mount a path is in, as the first field of its mountinfo line gives it:
 * the number a program compares with the number its parent has to decide
 * whether a path is where a mount begins. */
uint64_t posix_vfs_mount_id(const char *path);
uint32_t posix_vfs_stat_flags(const char *path);

#endif
