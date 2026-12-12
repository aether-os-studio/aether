#include "hotplug.h"
#include "state.h"
#include "uevent.h"
#include "work.h"
#include <aether/format.h>
#include <aether/syscall.h>

/* The upper half of the sysfs inode range. Never recycle an unplugged inode. */
#define BUS_INODE_BASE (UINT64_C(3) << 41)
#define BUS_INODE_END (UINT64_C(1) << 43)

struct bus_file {
    char *path, *value;
    uint32_t mode;
    size_t length;
};

enum { DEVICE, BUS_LINK, SUBSYSTEM, UEVENT, ATTRIBUTES };
struct hotplug_device {
    struct hotplug_device *next;
    const char *subsystem;
    uint64_t first;
    size_t count;
    struct bus_file files[];
};
static struct ulock lock;
static struct hotplug_device *devices;
static uint64_t next_inode = BUS_INODE_BASE;

/* The VFS consumes a symlink target after lookup releases the registry lock. */
static char link_text[POSIX_WORK_DISPATCHER_SLOT + 1][POSIX_MOUNT_PATH_MAX];

static char *join(const char *a, const char *b, const char *c) {
    size_t x = strlen(a), y = strlen(b), z = strlen(c);
    char *s = umalloc(x + y + z + 1);
    if (s) {
        memcpy(s, a, x);
        memcpy(s + x, b, y);
        memcpy(s + x + y, c, z + 1);
    }
    return s;
}

static void release(struct hotplug_device *d) {
    for (size_t i = 0; i < d->count; ++i) {
        ufree(d->files[i].path);
        ufree(d->files[i].value);
    }
    ufree(d);
}

static int announce(const struct hotplug_device *d, const char *action,
                    struct posix_socket *socket) {
    return posix_uevent_bus(d->subsystem, d->files[DEVICE].path,
                            d->files[UEVENT].value, action, socket);
}

static struct hotplug_device *add(bool device_class, const char *bus,
                                  const char *name, const char *properties,
                                  const struct hotplug_attribute *attrs,
                                  size_t count) {
    struct hotplug_device *d =
        ucalloc(1, sizeof(*d) + (ATTRIBUTES + count) * sizeof(struct bus_file));
    if (!d)
        return NULL;
    d->count = ATTRIBUTES + count;
    char *path = join("devices/platform/aether/", name, "");
    d->files[DEVICE] = (struct bus_file){.path = path, .mode = 0040755U};
    if (!path)
        goto failed;
    char *bus_devices = device_class ? join("class/", bus, "/")
                                     : join("bus/", bus, "/devices/");
    if (!bus_devices)
        goto failed;
    d->files[BUS_LINK] = (struct bus_file){.path = join(bus_devices, name, ""),
                                           .value = join("/sys/", path, ""),
                                           .mode = 0120777U};
    ufree(bus_devices);
    d->files[SUBSYSTEM] = (struct bus_file){
        .path = join(path, "/subsystem", ""),
        .value = join(device_class ? "/sys/class/" : "/sys/bus/", bus, ""),
        .mode = 0120777U};
    d->files[UEVENT] = (struct bus_file){.path = join(path, "/uevent", ""),
                                         .value = join(properties, "", ""),
                                         .mode = 0100644U};
    for (size_t i = 0; i < count; ++i) {
        struct bus_file *file = &d->files[ATTRIBUTES + i];
        file->path = join(path, "/", attrs[i].name);
        file->mode = 0100444U;
        file->length = attrs[i].length;
        if (file->length == 0) {
            file->value = join(attrs[i].value, "\n", "");
        } else {
            file->value = umalloc(file->length);
            if (file->value)
                memcpy(file->value, attrs[i].value, file->length);
        }
    }
    for (size_t i = 1; i < d->count; ++i) {
        struct bus_file *file = &d->files[i];
        if (!file->path || !file->value ||
            strlen(file->path) >= POSIX_MOUNT_PATH_MAX)
            goto failed;
        if (file->length == 0)
            file->length = strlen(file->value);
        if (file->mode == 0120777U && file->length >= POSIX_MOUNT_PATH_MAX)
            goto failed;
    }
    d->subsystem =
        d->files[SUBSYSTEM].value +
        (device_class ? sizeof("/sys/class/") : sizeof("/sys/bus/")) - 1;
    ulock_lock(&lock);
    if (BUS_INODE_END - next_inode < d->count) {
        ulock_unlock(&lock);
        goto failed;
    }
    d->first = next_inode;
    next_inode += d->count;
    d->next = devices;
    devices = d;
    (void)announce(d, "add", NULL);
    ulock_unlock(&lock);
    return d;
failed:
    release(d);
    return NULL;
}

struct hotplug_device *posix_hotplug_add(const char *bus, const char *name,
                                         const char *properties,
                                         const struct hotplug_attribute *attrs,
                                         size_t count) {
    return add(false, bus, name, properties, attrs, count);
}
struct hotplug_device *
posix_hotplug_class(const char *class_name, const char *name,
                    const struct hotplug_attribute *attrs, size_t count) {
    return add(true, class_name, name, "", attrs, count);
}

void posix_hotplug_remove(struct hotplug_device *device) {
    ulock_lock(&lock);
    struct hotplug_device **slot = &devices;
    while (*slot && *slot != device)
        slot = &(*slot)->next;
    if (*slot) {
        *slot = device->next;
        (void)announce(device, "remove", NULL);
        release(device);
    }
    ulock_unlock(&lock);
}

void posix_hotplug_replay(struct posix_socket *socket) {
    ulock_lock(&lock);
    for (struct hotplug_device *d = devices; d; d = d->next)
        (void)announce(d, "add", socket);
    ulock_unlock(&lock);
}

bool posix_hotplug_owns(uint64_t inode) {
    return inode >= BUS_INODE_BASE && inode < BUS_INODE_END;
}

static struct hotplug_device *owner(uint64_t inode) {
    for (struct hotplug_device *d = devices; d; d = d->next)
        if (inode >= d->first && inode - d->first < d->count)
            return d;
    return NULL;
}

static void describe(const struct bus_file *f, uint64_t inode,
                     struct aether_archive_entry *entry) {
    *entry =
        (struct aether_archive_entry){.mode = f->mode,
                                      .identifier = inode,
                                      .links = f->mode == 0040755U ? 2U : 1U,
                                      .size = f->length};
    if (f->mode == 0120777U) {
        char *s = link_text[posix_work_current_slot()];
        memcpy(s, f->value, entry->size + 1);
        entry->data = (const uint8_t *)s;
    }
}

static int find(const char *path, bool child, uint64_t skip,
                struct aether_archive_entry *entry, char *name) {
    size_t length = strlen(path);
    ulock_lock(&lock);
    for (struct hotplug_device *d = devices; d; d = d->next) {
        for (size_t i = 0; i < d->count; ++i) {
            const char *s = d->files[i].path;
            size_t n = strlen(s);
            if (n < length || memcmp(s, path, length) != 0)
                continue;
            if (child) {
                if (s[length] != '/')
                    continue;
                const char *leaf = s + length + 1;
                size_t k = 0;
                while (leaf[k] && leaf[k] != '/')
                    ++k;
                if (leaf[k] || skip-- != 0)
                    continue;
                memcpy(name, leaf, k + 1);
            } else if (n != length)
                continue;
            describe(&d->files[i], d->first + i, entry);
            ulock_unlock(&lock);
            return AETHER_OK;
        }
    }
    ulock_unlock(&lock);
    return AETHER_NOT_FOUND;
}

int posix_hotplug_lookup(const char *path, struct aether_archive_entry *entry) {
    return find(path, false, 0, entry, NULL);
}

int posix_hotplug_next(const char *path, uint64_t skip,
                       struct aether_archive_entry *entry, char *name) {
    return find(path, true, skip, entry, name);
}

int posix_hotplug_stat(uint64_t inode, struct aether_archive_entry *entry) {
    ulock_lock(&lock);
    struct hotplug_device *d = owner(inode);
    int result = d ? AETHER_OK : AETHER_NOT_FOUND;
    if (d)
        describe(&d->files[inode - d->first], inode, entry);
    ulock_unlock(&lock);
    return result;
}

int posix_hotplug_path(uint64_t inode, char *path, size_t capacity) {
    ulock_lock(&lock);
    struct hotplug_device *d = owner(inode);
    int result = AETHER_NOT_FOUND;
    if (d) {
        const char *p = d->files[inode - d->first].path;
        size_t length = strlen(p) + 1;
        if (length <= capacity) {
            memcpy(path, p, length);
            result = AETHER_OK;
        } else {
            result = AETHER_POSIX_NAME_TOO_LONG;
        }
    }
    ulock_unlock(&lock);
    return result;
}

int posix_hotplug_trigger(uint64_t inode, const char *action) {
    ulock_lock(&lock);
    struct hotplug_device *d = owner(inode);
    int result = !d                           ? AETHER_NOT_FOUND
                 : inode != d->first + UEVENT ? AETHER_POSIX_READ_ONLY
                                              : announce(d, action, NULL);
    ulock_unlock(&lock);
    return result;
}

int posix_hotplug_read(uint64_t inode, uint64_t offset, aether_handle_t memory,
                       uint64_t memory_offset, size_t length, size_t *actual) {
    ulock_lock(&lock);
    struct hotplug_device *d = owner(inode);
    int result = AETHER_NOT_FOUND;
    if (d) {
        const struct bus_file *f = &d->files[inode - d->first];
        result = AETHER_POSIX_IS_DIRECTORY;
        if (f->value) {
            size_t n = f->length;
            size_t take = offset < n ? n - (size_t)offset : 0;
            if (take > length)
                take = length;
            result = take ? aether_memory_write(memory, memory_offset,
                                                f->value + offset, take)
                          : AETHER_OK;
            if (result == AETHER_OK)
                *actual = take;
        }
    }
    ulock_unlock(&lock);
    return result;
}
