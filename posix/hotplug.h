#ifndef POSIX_HOTPLUG_H
#define POSIX_HOTPLUG_H

#include "vfs.h"

struct posix_socket;
struct hotplug_device;
struct hotplug_attribute {
    const char *name, *value;
    /* A nonzero length describes a binary attribute. */
    size_t length;
};

struct hotplug_device *posix_hotplug_add(const char *bus, const char *name,
                                         const char *properties,
                                         const struct hotplug_attribute *attrs,
                                         size_t count);
struct hotplug_device *
posix_hotplug_class(const char *class_name, const char *name,
                    const struct hotplug_attribute *attrs, size_t count);
void posix_hotplug_remove(struct hotplug_device *device);
void posix_hotplug_replay(struct posix_socket *socket);
int posix_hotplug_trigger(uint64_t inode, const char *action);
bool posix_hotplug_owns(uint64_t inode);
int posix_hotplug_lookup(const char *relative,
                         struct aether_archive_entry *entry);
int posix_hotplug_next(const char *directory, uint64_t skip,
                       struct aether_archive_entry *entry, char *name);
int posix_hotplug_stat(uint64_t inode, struct aether_archive_entry *entry);
int posix_hotplug_path(uint64_t inode, char *path, size_t capacity);
int posix_hotplug_read(uint64_t inode, uint64_t offset, aether_handle_t memory,
                       uint64_t memory_offset, size_t length, size_t *actual);

#endif
