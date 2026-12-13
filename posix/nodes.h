#ifndef POSIX_NODES_H
#define POSIX_NODES_H

#include "vfs.h"
#include <aether/archive.h>

struct posix_file_identity;

/* The in-memory filesystems: tmpfs, which holds whatever a program writes into
 * it, and devtmpfs, which holds the device nodes. */
/* Every mount of this filesystem is its own directory tree, so a program that
 * mounts a tmpfs of its own gets somewhere nothing else has a file in. */
/* Initial file capacity and filesystem accounting unit; files grow as needed.
 */
#define POSIX_NODE_BLOCK 524288
/* Node inodes are numbered from a base no other filesystem can reach. */
#define POSIX_NODE_IDENTIFIER_BASE (UINT64_C(1) << 40)

/* How long the class of a device is. */
#define POSIX_DEVICE_SUBSYSTEM_MAX 16U

/* A device node the server publishes: the name a program opens it by, what it
 * is, the number stat answers with, and how many bytes are behind it. */
struct posix_device {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    char name[AETHER_POSIX_NAME_MAX];
    uint32_t mode;
    uint32_t uid, gid;
    uint64_t device;
    uint64_t size;
    char subsystem[POSIX_DEVICE_SUBSYSTEM_MAX];
};

/* Forget every node and every block of file data this filesystem was holding,
 * which is what the boot does to hand the start of the system over. */
void posix_nodes_init(void);
/* Mount a tmpfs at `path`: an empty directory that holds whatever is written
 * into it. */
int posix_nodes_mount(const char *path, const struct posix_mount_origin *origin,
                      uint32_t mode, struct posix_owner owner);
/* Mount a devtmpfs at `path`: the devices the server has published, as they
 * stand. */
int posix_nodes_devtmpfs(const char *path,
                         const struct posix_mount_origin *origin);
/* Publish a device node in every devtmpfs. */
int posix_nodes_devtmpfs_publish(const struct posix_device *device);

/* What a device is, to something that shows it a second way: the number stat
 * answers with and the name it is reached by under /dev. */
struct posix_device_identity {
    char name[AETHER_POSIX_NAME_MAX];
    uint64_t device;
};

/* Every published device whose major number is `major`, in the order they were
 * published, written to `output` up to `capacity` of them. */
size_t posix_nodes_devices(uint64_t major, struct posix_device_identity *output,
                           size_t capacity);

/* Every published device, in the order they were published, handed to `report`
 * one at a time with `context` alongside. */
/* One device has gone: its name leaves every devtmpfs and it stops being a
 * device this machine has. */
void posix_nodes_devtmpfs_unpublish(const char *name);

void posix_nodes_devices_each(void (*report)(const struct posix_device *device,
                                             void *context),
                              void *context);

/* Whether this inode belongs to one of the node filesystems, and if so what its
 * current state is. */
bool posix_nodes_owns(uint64_t identifier);
/* Borrow the backing object of a tmpfs file held by an open description. */
int posix_nodes_memory(uint64_t identifier, aether_handle_t *memory,
                       uint64_t *size, uint64_t *capacity);
int posix_nodes_refresh(uint64_t identifier,
                        struct aether_archive_entry *entry);
bool posix_nodes_access(const struct posix_file_identity *identity,
                        uint64_t identifier, uint32_t access, bool *allowed);
int posix_nodes_xattr(const struct posix_process *process, uint64_t identifier,
                      uint32_t operation, const char *name, uint32_t flags,
                      aether_handle_t memory, size_t offset, size_t size,
                      uint64_t *actual);
/* The canonical path of a node, rebuilt by walking up to its mount root. */
int posix_nodes_path(uint64_t identifier, char *path, size_t capacity);

/* Hold a node in existence for a descriptor, and let it go again. */
bool posix_nodes_hold(uint64_t identifier);
void posix_nodes_release(uint64_t identifier);

/* The devices the server answers itself, selected by device number rather than
 * by the node they were opened through. */
bool posix_nodes_self_served(uint64_t device);
/* Read a device the server answers itself, and write to one. */
int posix_nodes_device_read(uint64_t device, uint64_t *position, uint8_t *bytes,
                            size_t length, size_t *actual);
int posix_nodes_device_write(uint64_t device, const uint8_t *bytes,
                             size_t length, size_t *actual);

#endif
