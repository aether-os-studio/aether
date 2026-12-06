#include "vfs.h"
#include "files.h"
#include <aether/string.h>
#include <aether/syscall.h>

/* The mount table. */
struct posix_mount {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    /* Owned by the table rather than borrowed: a mount named by a request
     * outlives the memory the request's path arrived in. */
    char path[POSIX_MOUNT_PATH_MAX];
    size_t length;
    const struct posix_filesystem *filesystem;
    void *context;
    /* What the mount was made from and what it is. */
    char source[POSIX_MOUNT_PATH_MAX];
    char type[POSIX_MOUNT_TYPE_MAX];
    uint32_t device;
    /* What the mount was asked for beyond its kind -- see the
     * AETHER_POSIX_MOUNT_ flags. */
    uint32_t flags;
};

/* Copy a name into the fixed room the table keeps it in. */
static bool field_copy(char *destination, size_t capacity, const char *text) {
    size_t length = strlen(text);
    if (length >= capacity)
        return false;
    memcpy(destination, text, length + 1);
    return true;
}

/* Fill in a mount entry. */
static struct posix_mount *
describe_mount(struct posix_mount *mount, const char *path,
               const struct posix_filesystem *filesystem, void *context,
               const struct posix_mount_origin *origin) {
    size_t length = strlen(path);
    if (length == 0 || length >= sizeof(mount->path) || path[0] != '/')
        return NULL;
    *mount = (struct posix_mount){
        .length = length, .filesystem = filesystem, .context = context};
    memcpy(mount->path, path, length + 1);
    /* What the caller named, or the filesystem's own name for whichever of
     * the two it left out. */
    if (!field_copy(mount->source, sizeof(mount->source),
                    origin != NULL && origin->source != NULL
                        ? origin->source
                        : filesystem->name) ||
        !field_copy(mount->type, sizeof(mount->type),
                    origin != NULL && origin->type != NULL ? origin->type
                                                           : filesystem->name))
        return NULL;
    mount->device = origin == NULL ? 0 : origin->device;
    mount->flags = origin == NULL ? 0 : origin->flags;
    return mount;
}

/* The mounts, in a pool rather than a table of fixed length. */
#define MOUNT_CHUNK 4U
static struct session_pool mount_pool = {.live = NULL,
                                         .free = NULL,
                                         .table = NULL,
                                         .table_capacity = 0,
                                         .next_id = 0,
                                         .id_limit = (size_t)UINT32_MAX,
                                         .element_size =
                                             sizeof(struct posix_mount),
                                         .chunk = MOUNT_CHUNK,
                                         .live_count = 0};

/* Publish the complete description without overwriting the pool's links or
 * reference count. The caller holds the table lock. */
static void publish_mount(struct posix_mount *mount,
                          const struct posix_mount *description) {
    memcpy((char *)mount + sizeof(mount->link),
           (const char *)description + sizeof(description->link),
           sizeof(*mount) - sizeof(mount->link));
}

/* How many times the table has been changed. */
static _Atomic uint64_t mount_generation = 1;
struct posix_file_events posix_mount_events = {.consume_on_poll = true};

uint64_t posix_vfs_mount_generation(void) {
    return atomic_load_explicit(&mount_generation, memory_order_acquire);
}

static void mounts_changed(void) {
    atomic_fetch_add_explicit(&mount_generation, 1, memory_order_release);
    posix_file_events_notify(&posix_mount_events);
}

/* Defined with the rest of the initramfs's interface at the end of the file,
 * and asked about here: whether the root is still the image the kernel gave the
 * server. */
static const struct posix_filesystem archive_filesystem;
/* The regions of bytes that regular files are served out of, in a pool rather
 * than a table of fixed length. */
static struct session_pool volume_pool = {.live = NULL,
                                          .free = NULL,
                                          .table = NULL,
                                          .table_capacity = 0,
                                          .next_id = 0,
                                          .id_limit = (size_t)-1,
                                          .element_size =
                                              sizeof(struct posix_volume),
                                          .chunk = SESSION_CHUNK,
                                          .live_count = 0};
static const struct aether_archive *image_archive;
/* How many bytes of memory the archive is. */
static size_t image_bytes;
/* Where that memory starts, which is what makes a file's bytes tellable apart
 * from the ones a mount serves: the files of the image are read out of this
 * memory and out of nowhere else. */
static const uint8_t *image_source;
/* The memory that memory was mapped from, which is what says when it is gone:
 * after that there are no bytes of the image left to be read, whatever the
 * mount table still reports. */
static aether_handle_t image_memory;

/* Guards every `struct posix_mount_names` -- the count and the array behind it.
 */
static struct ulock names_lock;

int posix_vfs_name_add(struct posix_mount_names *names, const char *path) {
    size_t length = strlen(path);
    if (length == 0 || length >= POSIX_MOUNT_PATH_MAX)
        return AETHER_INVALID;
    ulock_lock(&names_lock);
    int answer = AETHER_OK;
    for (size_t index = 0; index < names->count; ++index)
        if (names->lengths[index] == length &&
            memcmp(names->paths[index], path, length) == 0)
            goto done;
    if (names->count == POSIX_MOUNT_NAME_LIMIT) {
        answer = AETHER_LIMIT;
        goto done;
    }
    memcpy(names->paths[names->count], path, length + 1);
    names->lengths[names->count] = length;
    ++names->count;
done:
    ulock_unlock(&names_lock);
    return answer;
}

int posix_vfs_name_remove(struct posix_mount_names *names, const char *path) {
    size_t length = strlen(path);
    ulock_lock(&names_lock);
    int answer = AETHER_NOT_FOUND;
    for (size_t index = 0; index < names->count; ++index) {
        if (names->lengths[index] != length ||
            memcmp(names->paths[index], path, length) != 0)
            continue;
        for (size_t at = index; at + 1 < names->count; ++at) {
            memcpy(names->paths[at], names->paths[at + 1],
                   names->lengths[at + 1] + 1);
            names->lengths[at] = names->lengths[at + 1];
        }
        --names->count;
        answer = AETHER_OK;
        break;
    }
    ulock_unlock(&names_lock);
    return answer;
}

const char *posix_vfs_name_relative(const struct posix_mount_names *names,
                                    const char *path) {
    for (size_t index = 0; index < names->count; ++index) {
        size_t length = names->lengths[index];
        if (length == 0 || memcmp(path, names->paths[index], length) != 0)
            continue;
        const char *rest = path + length;
        /* Mounted at the root, the rest of the path follows the mount point's
         * own separator rather than one of its own. */
        if (length == 1 || *rest == 0)
            return rest;
        if (*rest != '/')
            continue;
        return rest + 1;
    }
    return NULL;
}

bool posix_vfs_covers(const char *path, const char *child) {
    size_t length = strlen(path);
    size_t child_length = strlen(child);
    if (child_length < length)
        return false;
    for (size_t index = 0; index < length; ++index)
        if (path[index] != child[index])
            return false;
    if (length == child_length)
        return true;
    return length == 1 || child[length] == '/';
}

const char *posix_vfs_child(const char *directory, const char *full) {
    while (full[0] == '/' || (full[0] == '.' && full[1] == '/'))
        full += full[0] == '/' ? 1 : 2;
    size_t length = strlen(directory + 1);
    if (length != 0) {
        for (size_t index = 0; index < length; ++index)
            if (full[index] != directory[index + 1])
                return NULL;
        if (full[length] != '/')
            return NULL;
        full += length + 1;
    }
    if (full[0] == 0)
        return NULL;
    for (const char *cursor = full; *cursor != 0; ++cursor)
        if (*cursor == '/')
            return NULL;
    return full;
}

bool posix_vfs_mounted(const char *path) {
    bool mounted = false;
    ulock_lock(&mount_pool.lock);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        const struct posix_mount *mount = (const struct posix_mount *)link;
        if (mount->length == strlen(path) &&
            posix_vfs_covers(mount->path, path)) {
            mounted = true;
            break;
        }
    }
    ulock_unlock(&mount_pool.lock);
    return mounted;
}

/* The longest mount whose root contains `path`: mounting /dev over the
 * initramfs has to hide the initramfs's own /dev, and mounting something at
 * /dev/pts on top of that has to win for paths under it. */
static struct posix_mount *mount_for(const char *path) {
    const struct posix_mount *selected = NULL;
    ulock_lock(&mount_pool.lock);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        const struct posix_mount *mount = (const struct posix_mount *)link;
        if (!posix_vfs_covers(mount->path, path))
            continue;
        if (selected == NULL || mount->length > selected->length)
            selected = mount;
    }
    /* A mount can be taken out of the table while its holder is using it, and
     * release stops the memory from being reused but does not stop the lookup
     * that found it. */
    struct posix_mount *held = session_pool_hold_locked(&mount_pool, selected);
    ulock_unlock(&mount_pool.lock);
    return held;
}

uint32_t posix_vfs_mount_flags(const char *path) {
    const struct posix_mount *mount = mount_for(path);
    uint32_t flags = posix_vfs_held_mount_flags(mount);
    session_pool_put(&mount_pool, mount);
    return flags;
}

uint32_t posix_vfs_held_mount_flags(const void *hold) {
    const struct posix_mount *mount = hold;
    return mount != NULL ? mount->flags : 0;
}

bool posix_vfs_read_only(const char *path) {
    return (posix_vfs_mount_flags(path) & AETHER_POSIX_MOUNT_READ_ONLY) != 0;
}

/* Two strings are the same when they are as long as each other and the bytes
 * agree. */
static bool same_text(const char *left, const char *right) {
    size_t length = strlen(right);
    return strlen(left) == length && memcmp(left, right, length) == 0;
}

/* The kinds of filesystem this system serves, by the number Linux uses for the
 * same kind. */
static const struct {
    const char *name;
    uint32_t type;
} filesystem_types[] = {
    {"initramfs", 0x858458f6U}, /* RAMFS_MAGIC */
    {"ramfs", 0x858458f6U},     /* RAMFS_MAGIC */
    {"tmpfs", 0x01021994U},     /* TMPFS_MAGIC */
    {"devtmpfs", 0x01021997U},  /* DEVTMPFS_MAGIC */
    {"proc", 0x00009fa0U},      /* PROC_SUPER_MAGIC */
    {"sysfs", 0x62656572U},     /* SYSFS_MAGIC */
    {"cgroup2", 0x63677270U},   /* CGROUP2_SUPER_MAGIC */
    {"ext2", 0x0000ef53U},      /* EXT2_SUPER_MAGIC */
};

static uint32_t filesystem_type(const char *name) {
    for (size_t index = 0;
         index < sizeof(filesystem_types) / sizeof(filesystem_types[0]);
         ++index)
        if (same_text(name, filesystem_types[index].name))
            return filesystem_types[index].type;
    return 0;
}

/* Whether a mount appears as an entry of the directory being listed: its root
 * sits directly in that directory, which is a property of the path being listed
 * rather than of the mount serving it. */
static bool mounted_under(const struct posix_mount *mount, const char *path,
                          const struct posix_mount *child) {
    return child != mount && posix_vfs_covers(path, child->path) &&
           posix_vfs_child(path, child->path) != NULL;
}

static size_t child_mounts(const struct posix_mount *mount, const char *path) {
    size_t count = 0;
    ulock_lock(&mount_pool.lock);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next)
        if (mounted_under(mount, path, (const struct posix_mount *)link))
            ++count;
    ulock_unlock(&mount_pool.lock);
    return count;
}

int posix_vfs_volume(aether_handle_t memory, const uint8_t *data, size_t size) {
    if (data == NULL || size == 0)
        return AETHER_LIMIT;
    ulock_lock(&volume_pool.lock);
    for (struct session_link *link = volume_pool.live; link != NULL;
         link = link->next) {
        struct posix_volume *volume = (struct posix_volume *)link;
        if (volume->memory == memory) {
            volume->data = data;
            volume->size = size;
            ulock_unlock(&volume_pool.lock);
            return AETHER_OK;
        }
    }
    ulock_unlock(&volume_pool.lock);
    size_t id = 0;
    struct posix_volume *volume = session_pool_acquire(&volume_pool, &id);
    if (volume == NULL)
        return AETHER_LIMIT;
    volume->memory = memory;
    volume->data = data;
    volume->size = size;
    return AETHER_OK;
}

const struct posix_volume *posix_vfs_volume_of(const uint8_t *data) {
    if (data == NULL)
        return NULL;
    const struct posix_volume *found = NULL;
    ulock_lock(&volume_pool.lock);
    for (struct session_link *link = volume_pool.live; link != NULL;
         link = link->next) {
        const struct posix_volume *volume = (const struct posix_volume *)link;
        if (data >= volume->data && data < volume->data + volume->size) {
            found = volume;
            break;
        }
    }
    /* A volume is forgotten when the program that loaded it exits, so the
     * answer outlives the search only by the caller's hold. */
    session_pool_hold_locked(&volume_pool, found);
    ulock_unlock(&volume_pool.lock);
    return found;
}

void posix_vfs_release_volume(const struct posix_volume *volume) {
    session_pool_put(&volume_pool, volume);
}

/* Which filesystem a path is in is the mount table's to say, and it says it the
 * same way for every operation that has to reach past the entry a path resolved
 * to: the longest mount whose name covers the path is the one that answers. */
int posix_vfs_mount_space(const void *hold,
                          struct posix_filesystem_space *space,
                          uint32_t *type) {
    const struct posix_mount *mount = hold;
    if (mount->filesystem->stats == NULL)
        return AETHER_NOT_SUPPORTED;
    *type = filesystem_type(mount->type);
    return mount->filesystem->stats(mount->context, space);
}

int posix_vfs_space(const char *path, struct posix_filesystem_space *space,
                    uint32_t *type) {
    const struct posix_mount *mount = mount_for(path);
    if (mount == NULL)
        return AETHER_NOT_FOUND;
    int result = posix_vfs_mount_space(mount, space, type);
    session_pool_put(&mount_pool, mount);
    return result;
}

void posix_vfs_forget_volume(aether_handle_t memory) {
    /* Releasing a volume takes it off the list being walked, so the one after
     * it is read before that happens. */
    ulock_lock(&volume_pool.lock);
    for (struct session_link *link = volume_pool.live; link != NULL;) {
        struct session_link *next = link->next;
        struct posix_volume *volume = (struct posix_volume *)link;
        if (volume->memory == memory)
            session_pool_release_locked(&volume_pool, volume);
        link = next;
    }
    ulock_unlock(&volume_pool.lock);
    /* Nothing is left to read the image out of once its own memory has gone,
       so the bytes stop being ones a file can be said to be in. */
    if (memory == image_memory)
        image_source = NULL;
}

/* The mount at exactly `path`, or NULL when nothing is mounted there. */
static struct posix_mount *mount_at_locked(const char *path) {
    size_t length = strlen(path);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        struct posix_mount *mount = (struct posix_mount *)link;
        if (mount->length == length && memcmp(mount->path, path, length) == 0)
            return mount;
    }
    return NULL;
}

/* The same, for a caller not already inside the table -- and the answer is
 * held, because the lock goes back as this returns. */
static struct posix_mount *mount_at(const char *path) {
    ulock_lock(&mount_pool.lock);
    struct posix_mount *found = mount_at_locked(path);
    session_pool_hold_locked(&mount_pool, found);
    ulock_unlock(&mount_pool.lock);
    return found;
}

/* Whether the path is a name something is mounted at, which a mount that
 * wants to be there has to displace. */
static bool displaced(const char *path) {
    struct posix_mount *mount = mount_at(path);
    if (mount == NULL)
        return false;
    session_pool_put(&mount_pool, mount);
    return true;
}

bool posix_vfs_image_of(const uint8_t *data) {
    if (image_source == NULL || data == NULL)
        return false;
    return data >= image_source && data < image_source + image_bytes;
}

int64_t posix_vfs_image_view(const void *data, size_t file_size, size_t total,
                             size_t prefix, uint32_t protections) {
    if (!posix_vfs_image_of(data))
        return AETHER_NOT_SUPPORTED;
    size_t offset = (uintptr_t)data - (uintptr_t)image_source;
    if (file_size > image_bytes - offset)
        return AETHER_INVALID;
    return aether_memory_view(image_memory, offset, file_size, total, prefix,
                              protections);
}

bool posix_vfs_image_is_root(void) {
    const struct posix_mount *mount = mount_at("/");
    if (mount == NULL)
        return false;
    bool is_root = mount->filesystem == &archive_filesystem;
    session_pool_put(&mount_pool, mount);
    return is_root;
}

/* Take a mount out of the table: its room goes back to the pool, which is all
 * leaving amounts to for a filesystem that was told where it goes -- nothing
 * has to be told that it is nowhere. */
static void take_out(struct posix_mount *mount) {
    session_pool_release(&mount_pool, mount);
    mounts_changed();
}

/* The filesystem is told where it is going before the table is touched, so that
 * one which cannot go there leaves the table as it was rather than half moved.
 */
static int attach(const struct posix_mount *source, const char *to) {
    if (source->filesystem->attach == NULL)
        return AETHER_NOT_SUPPORTED;
    return source->filesystem->attach(source->context, to);
}

/* Both paths are the request's, which lives in memory the client keeps and
 * may take back, so what the table ends up holding is its own copy. */
static bool paths_usable(const char *from, const char *to) {
    size_t from_length = from == NULL ? 0 : strlen(from);
    size_t to_length = to == NULL ? 0 : strlen(to);
    return from != NULL && to != NULL && from[0] == '/' && to[0] == '/' &&
           from_length < POSIX_MOUNT_PATH_MAX &&
           to_length < POSIX_MOUNT_PATH_MAX;
}

/* What a mount already is, in the form a description of it takes. */
static struct posix_mount_origin origin_of(const struct posix_mount *mount) {
    return (struct posix_mount_origin){.source = mount->source,
                                       .type = mount->type,
                                       .device = mount->device,
                                       .flags = mount->flags};
}

/* Whether one path is inside another: `child` is somewhere below `prefix`. */
static bool path_below(const char *child, size_t child_length,
                       const char *prefix, size_t prefix_length) {
    if (child_length <= prefix_length)
        return false;
    if (memcmp(child, prefix, prefix_length) != 0)
        return false;
    return prefix_length == 1 || child[prefix_length] == '/';
}

/* Every mount that was below `from` is now below `to`. */
static void repath_descendants(const char *from, const char *to) {
    size_t from_length = strlen(from);
    size_t to_length = strlen(to);
    /* The whole walk is under the table's lock. */
    ulock_lock(&mount_pool.lock);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        struct posix_mount *mount = (struct posix_mount *)link;
        if (!path_below(mount->path, mount->length, from, from_length))
            continue;
        /* Only a filesystem that answers for a name can be given another. */
        if (mount->filesystem->attach == NULL ||
            mount->filesystem->detach == NULL)
            continue;
        /* What the child is called below the name that moved. */
        const char *tail = mount->path + from_length;
        if (*tail == '/')
            ++tail;
        size_t tail_length = (size_t)(mount->path + mount->length - tail);
        bool to_ends_with_separator = to[to_length - 1] == '/';
        char updated[POSIX_MOUNT_PATH_MAX];
        memcpy(updated, to, to_length);
        size_t used = to_length;
        if (!to_ends_with_separator)
            updated[used++] = '/';
        if (used + tail_length >= POSIX_MOUNT_PATH_MAX)
            continue;
        memcpy(updated + used, tail, tail_length);
        used += tail_length;
        updated[used] = 0;
        /* A name something else already answers to is not one to take: the
         * table would hold two mounts at one path, and resolution would answer
         * with whichever of them came first. */
        if (mount_at_locked(updated) != NULL)
            continue;
        if (mount->filesystem->attach(mount->context, updated) != AETHER_OK)
            continue;
        (void)mount->filesystem->detach(mount->context, mount->path);
        memcpy(mount->path, updated, used + 1);
        mount->length = used;
    }
    ulock_unlock(&mount_pool.lock);
}

int posix_vfs_move_mount(const char *from, const char *to) {
    if (!paths_usable(from, to))
        return AETHER_INVALID;
    struct posix_mount *source = mount_at(from);
    if (source == NULL)
        return AETHER_NOT_FOUND;
    /* Moving a mount onto itself is already true rather than an error, which
     * is what makes a configuration that says it twice behave. */
    if (strlen(from) == strlen(to) && memcmp(from, to, strlen(from)) == 0) {
        session_pool_put(&mount_pool, source);
        return AETHER_OK;
    }
    /* Nor can a mount be moved inside itself. */
    if (path_below(to, strlen(to), from, strlen(from))) {
        session_pool_put(&mount_pool, source);
        return AETHER_INVALID;
    }
    int result = attach(source, to);
    if (result != AETHER_OK) {
        session_pool_put(&mount_pool, source);
        return result;
    }
    /* Told it is no longer where it was, which for a filesystem that reads a
     * path relative to its mount point is the half of the move that stops it
     * answering under a name that is not there any more. */
    if (source->filesystem->detach != NULL)
        (void)source->filesystem->detach(source->context, from);
    struct posix_mount moved;
    struct posix_mount_origin origin = origin_of(source);
    if (describe_mount(&moved, to, source->filesystem, source->context,
                       &origin) == NULL) {
        session_pool_put(&mount_pool, source);
        return AETHER_INVALID;
    }
    struct posix_mount *there = mount_at(to);
    if (there != NULL) {
        /* The room at the destination becomes the moved mount, and the room at
         * the source goes back to the pool -- the two are different rooms,
         * because a mount is not moved onto the name it is already at. */
        ulock_lock(&mount_pool.lock);
        publish_mount(there, &moved);
        session_pool_release_locked(&mount_pool, source);
        ulock_unlock(&mount_pool.lock);
    } else {
        ulock_lock(&mount_pool.lock);
        publish_mount(source, &moved);
        ulock_unlock(&mount_pool.lock);
    }
    /* What was under it is under it still, which for a flat table means being
     * written down again. */
    repath_descendants(from, to);
    mounts_changed();
    session_pool_put(&mount_pool, there);
    session_pool_put(&mount_pool, source);
    return AETHER_OK;
}

int posix_vfs_bind_mount(const char *from, const char *to) {
    if (!paths_usable(from, to))
        return AETHER_INVALID;
    const struct posix_mount *source = mount_at(from);
    if (source == NULL)
        return AETHER_NOT_FOUND;
    if (displaced(to)) {
        session_pool_put(&mount_pool, source);
        return AETHER_EXISTS;
    }
    struct posix_mount_origin origin = origin_of(source);
    struct posix_mount description;
    if (describe_mount(&description, to, source->filesystem, source->context,
                       &origin) == NULL) {
        session_pool_put(&mount_pool, source);
        return AETHER_INVALID;
    }
    ulock_lock(&mount_pool.lock);
    size_t id = 0;
    struct posix_mount *mount = session_pool_acquire_locked(&mount_pool, &id);
    if (mount == NULL) {
        ulock_unlock(&mount_pool.lock);
        session_pool_put(&mount_pool, source);
        return AETHER_LIMIT;
    }
    int result = attach(source, to);
    if (result == AETHER_OK) {
        publish_mount(mount, &description);
        mounts_changed();
    } else {
        session_pool_release_locked(&mount_pool, mount);
    }
    ulock_unlock(&mount_pool.lock);
    session_pool_put(&mount_pool, source);
    return result;
}

int posix_vfs_remount(const char *path, uint32_t flags) {
    if (path == NULL || path[0] != '/')
        return AETHER_INVALID;
    struct posix_mount *mount = mount_at(path);
    if (mount == NULL)
        return AETHER_NOT_FOUND;
    ulock_lock(&mount_pool.lock);
    if (mount->flags != flags) {
        mount->flags = flags;
        mounts_changed();
    }
    ulock_unlock(&mount_pool.lock);
    session_pool_put(&mount_pool, mount);
    return AETHER_OK;
}

int posix_vfs_mount(const char *path, const struct posix_filesystem *filesystem,
                    void *context, const struct posix_mount_origin *origin) {
    if (path == NULL || filesystem == NULL)
        return AETHER_LIMIT;
    struct posix_mount description;
    if (describe_mount(&description, path, filesystem, context, origin) == NULL)
        return AETHER_INVALID;
    /* A name that something is already mounted at takes the new mount rather
     * than refusing it. */
    ulock_lock(&mount_pool.lock);
    struct posix_mount *existing = mount_at_locked(path);
    if (existing != NULL) {
        if (existing->filesystem->detach != NULL)
            (void)existing->filesystem->detach(existing->context,
                                               existing->path);
        publish_mount(existing, &description);
        mounts_changed();
        ulock_unlock(&mount_pool.lock);
        return AETHER_OK;
    }
    size_t id = 0;
    struct posix_mount *mount = session_pool_acquire_locked(&mount_pool, &id);
    if (mount == NULL) {
        ulock_unlock(&mount_pool.lock);
        return AETHER_LIMIT;
    }
    publish_mount(mount, &description);
    mounts_changed();
    ulock_unlock(&mount_pool.lock);
    return AETHER_OK;
}

int posix_vfs_unmount(const char *path, uint32_t flags) {
    (void)flags;
    if (path == NULL || path[0] != '/' || path[1] == 0)
        return AETHER_INVALID;
    struct posix_mount *mount = mount_at(path);
    if (mount == NULL)
        return AETHER_NOT_FOUND;

    /* The root mount is the server's last filesystem and has no parent to
     * reveal.  Removing it would leave every path without a filesystem. */
    if (mount->length == 1) {
        session_pool_put(&mount_pool, mount);
        return AETHER_BUSY;
    }

    /* A flat mount table has no hidden stack to restore. */
    bool child = false;
    ulock_lock(&mount_pool.lock);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        const struct posix_mount *candidate = (const struct posix_mount *)link;
        if (candidate != mount && candidate->length > mount->length &&
            posix_vfs_covers(mount->path, candidate->path)) {
            child = true;
            break;
        }
    }
    ulock_unlock(&mount_pool.lock);
    if (child) {
        session_pool_put(&mount_pool, mount);
        return AETHER_BUSY;
    }

    if (mount->filesystem->detach != NULL) {
        int result = mount->filesystem->detach(mount->context, mount->path);
        if (result != AETHER_OK) {
            session_pool_put(&mount_pool, mount);
            return result;
        }
    }
    take_out(mount);
    session_pool_put(&mount_pool, mount);
    return AETHER_OK;
}

/* The table being written out as text. */
struct mount_text {
    char *buffer;
    size_t capacity;
    size_t offset;
    size_t length;
};

static void put(struct mount_text *text, const char *bytes, size_t count) {
    size_t start = text->length;
    size_t end = start + count;
    text->length = end;
    if (text->buffer == NULL)
        return;
    /* What is left of this piece once the part before the window and the part
     * past it are taken off. */
    size_t from = start > text->offset ? start : text->offset;
    size_t limit = text->offset + text->capacity;
    size_t to = end < limit ? end : limit;
    if (to > from)
        memcpy(text->buffer + (from - text->offset), bytes + (from - start),
               to - from);
}

/* A literal is written with its own length rather than a number typed beside
 * it. */
#define put_literal(text, literal) put(text, literal, sizeof(literal) - 1)

static void put_number(struct mount_text *text, uint32_t value) {
    char digits[10];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (int)(value % 10));
        value /= 10;
    } while (value != 0);
    char ordered[10];
    for (size_t at = 0; at < count; ++at)
        ordered[at] = digits[count - 1 - at];
    put(text, ordered, count);
}

/* Paths, sources and types are the fields that can hold anything a program
 * chose to call something, and the format says a space, tab, newline or
 * backslash in one is written as a backslash and three octal digits, which a
 * reader turns back into the byte. */
static void put_escaped(struct mount_text *text, const char *bytes,
                        size_t count) {
    size_t run = 0;
    for (size_t at = 0; at < count; ++at) {
        unsigned char byte = (unsigned char)bytes[at];
        if (byte != ' ' && byte != '\t' && byte != '\n' && byte != '\\')
            continue;
        put(text, bytes + run, at - run);
        char escape[4] = {'\\', (char)('0' + ((byte >> 6) & 7)),
                          (char)('0' + ((byte >> 3) & 7)),
                          (char)('0' + (byte & 7))};
        put(text, escape, sizeof(escape));
        run = at + 1;
    }
    put(text, bytes + run, count - run);
}

static void put_field(struct mount_text *text, const char *name) {
    put_escaped(text, name, strlen(name));
}

/* Which mount a mount sits inside of, as the number the table gives it. */
static uint32_t mount_parent_locked(const struct posix_mount *mount) {
    const struct posix_mount *parent = mount;
    size_t longest = 0;
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        const struct posix_mount *candidate = (const struct posix_mount *)link;
        if (candidate == mount || candidate->length >= mount->length ||
            !posix_vfs_covers(candidate->path, mount->path))
            continue;
        if (parent == mount || candidate->length > longest) {
            parent = candidate;
            longest = candidate->length;
        }
    }
    return (uint32_t)(parent->link.id + 1);
}

/* Which of the two names a mount is written under, which is the only thing
 * about a mount that changes between the two formats. */
static const char *mount_access(const struct posix_mount *mount) {
    return mount->filesystem->read_only ||
                   (mount->flags & AETHER_POSIX_MOUNT_READ_ONLY) != 0
               ? "ro"
               : "rw";
}

/* The rest of how a mount is mounted: the flags its caller asked for, written
 * the way Linux writes them. */
static void put_mount_flags(struct mount_text *text,
                            const struct posix_mount *mount) {
    static const struct {
        uint32_t flag;
        const char *name;
    } names[] = {{AETHER_POSIX_MOUNT_NOSUID, ",nosuid"},
                 {AETHER_POSIX_MOUNT_NODEV, ",nodev"},
                 {AETHER_POSIX_MOUNT_NOEXEC, ",noexec"},
                 /* Read-only appears here as well as in the access field,
                    because it is both: a program looking for the restriction in
                    the field Linux puts the others in finds it there, and one
                    reading the access field is told the same thing. */
                 {AETHER_POSIX_MOUNT_READ_ONLY, ",ro"},
                 {AETHER_POSIX_MOUNT_STRICTATIME, ",strictatime"}};
    for (size_t index = 0; index < sizeof(names) / sizeof(names[0]); ++index)
        if ((mount->flags & names[index].flag) != 0)
            put(text, names[index].name, strlen(names[index].name));
}

uint64_t posix_vfs_mount_id(const char *path) {
    const struct posix_mount *mount = mount_for(path);
    if (mount == NULL)
        return 0;
    uint64_t id = (uint64_t)mount->link.id + 1;
    session_pool_put(&mount_pool, mount);
    return id;
}

uint32_t posix_vfs_stat_flags(const char *path) {
    const struct posix_mount *mount = mount_for(path);
    if (mount == NULL)
        return 0;
    uint32_t flags = (uint32_t)mount->link.id + 1U;
    if (path[mount->length] == 0)
        flags |= AETHER_POSIX_STAT_MOUNT_ROOT;
    session_pool_put(&mount_pool, mount);
    return flags;
}

size_t posix_vfs_mountinfo(char *buffer, size_t capacity, size_t offset) {
    struct mount_text text = {
        .buffer = buffer, .capacity = capacity, .offset = offset};
    ulock_lock(&mount_pool.lock);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        const struct posix_mount *mount = (const struct posix_mount *)link;
        /* The kernel's own field order: which mount this is, which mount it
         * hangs from, the device it is on, the root within that filesystem
         * (always "/" here -- nothing mounts a subtree), where it appears, and
         * how it is mounted. */
        put_number(&text, (uint32_t)(mount->link.id + 1));
        put_literal(&text, " ");
        put_number(&text, mount_parent_locked(mount));
        put_literal(&text, " ");
        put_number(&text, AETHER_DEVICE_MAJOR(mount->device));
        put_literal(&text, ":");
        put_number(&text, AETHER_DEVICE_MINOR(mount->device));
        put_literal(&text, " / ");
        put_field(&text, mount->path);
        put_literal(&text, " ");
        put(&text, mount_access(mount), 2);
        put_mount_flags(&text, mount);
        put_literal(&text, " - ");
        put_field(&text, mount->type);
        put_literal(&text, " ");
        put_field(&text, mount->source);
        put_literal(&text, " ");
        put(&text, mount_access(mount), 2);
        put_literal(&text, "\n");
    }
    ulock_unlock(&mount_pool.lock);
    return text.length;
}

size_t posix_vfs_mounts(char *buffer, size_t capacity, size_t offset) {
    struct mount_text text = {
        .buffer = buffer, .capacity = capacity, .offset = offset};
    ulock_lock(&mount_pool.lock);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        const struct posix_mount *mount = (const struct posix_mount *)link;
        /* The older format, which says nothing about where a mount hangs or
         * what it is on, and ends with the two numbers a kernel filled in for a
         * filesystem that does not keep them. */
        put_field(&text, mount->source);
        put_literal(&text, " ");
        put_field(&text, mount->path);
        put_literal(&text, " ");
        put_field(&text, mount->type);
        put_literal(&text, " ");
        put(&text, mount_access(mount), 2);
        /* This format has one options field rather than two, so everything a
         * mount is mounted with goes here -- which is what Linux does with it
         * too, and what makes the flags visible in /proc/mounts and not only in
         * a mountinfo line. */
        put_mount_flags(&text, mount);
        put_literal(&text, " 0 0\n");
    }
    ulock_unlock(&mount_pool.lock);
    return text.length;
}

int posix_vfs_lookup(const char *path, struct aether_archive_entry *entry) {
    const struct posix_mount *mount = mount_for(path);
    if (mount == NULL)
        return AETHER_NOT_FOUND;
    int result = mount->filesystem->lookup(mount->context, path, entry);
    session_pool_put(&mount_pool, mount);
    return result;
}

int posix_vfs_next(const char *path, uint64_t *position,
                   struct aether_archive_entry *entry,
                   char name[AETHER_POSIX_NAME_MAX]) {
    const struct posix_mount *mount = mount_for(path);
    if (mount == NULL)
        return AETHER_NOT_FOUND;
    /* The mount is held for the length of the walk, and the walk has five ways
     * out, so the answer is carried to the one return rather than given back
     * where it is found -- a put that is missed on one path is a session that
     * is never reused. */
    int answer = AETHER_OK;
    /* What the mount below is, read out of the table while the table is still
     * there to read: the lookup that follows needs the child's name, context
     * and filesystem, and none of the three may be fetched after the lock that
     * keeps the child alive has been given up. */
    const char *child_path = NULL;
    void *child_context = NULL;
    const struct posix_filesystem *child_filesystem = NULL;
    size_t children = child_mounts(mount, path);
    if (*position < children) {
        size_t wanted = (size_t)*position;
        answer = AETHER_NOT_FOUND;
        ulock_lock(&mount_pool.lock);
        for (struct session_link *link = mount_pool.live; link != NULL;
             link = link->next) {
            const struct posix_mount *child = (const struct posix_mount *)link;
            if (!mounted_under(mount, path, child))
                continue;
            if (wanted != 0) {
                --wanted;
                continue;
            }
            const char *child_name = posix_vfs_child(path, child->path);
            size_t length = strlen(child_name);
            if (length >= AETHER_POSIX_NAME_MAX) {
                answer = AETHER_POSIX_NAME_TOO_LONG;
                break;
            }
            memcpy(name, child_name, length + 1);
            ++*position;
            /* The filesystem behind the mount below is asked where it is, and
             * it is asked after the table has been let go: a lookup is the
             * filesystem's own work and takes no lock of this one's. */
            child_path = child->path;
            child_context = child->context;
            child_filesystem = child->filesystem;
            break;
        }
        ulock_unlock(&mount_pool.lock);
        if (child_filesystem != NULL)
            answer = child_filesystem->lookup(child_context, child_path, entry);
    } else {
        for (;;) {
            uint64_t cursor = *position - children;
            int result = mount->filesystem->next(mount->context, path, &cursor,
                                                 entry, name);
            *position = children + cursor;
            if (result != AETHER_OK) {
                answer = result;
                break;
            }
            if (name[0] == '.' &&
                (name[1] == 0 || (name[1] == '.' && name[2] == 0)))
                continue;
            /* A mount at this level hides the entry the filesystem behind it
             * has under the same name. */
            bool shadowed = false;
            ulock_lock(&mount_pool.lock);
            for (struct session_link *link = mount_pool.live;
                 link != NULL && !shadowed; link = link->next) {
                const struct posix_mount *child =
                    (const struct posix_mount *)link;
                if (!mounted_under(mount, path, child))
                    continue;
                const char *child_name = posix_vfs_child(path, child->path);
                shadowed = strlen(child_name) == strlen(name) &&
                           memcmp(child_name, name, strlen(name)) == 0;
            }
            ulock_unlock(&mount_pool.lock);
            if (!shadowed)
                break;
        }
    }
    session_pool_put(&mount_pool, mount);
    return answer;
}

const struct posix_filesystem *posix_vfs_driver(const char *path,
                                                void **context) {
    return posix_vfs_driver_hold(path, context, NULL);
}

const struct posix_filesystem *
posix_vfs_driver_hold(const char *path, void **context, void **hold) {
    struct posix_mount *mount = mount_for(path);
    if (hold != NULL)
        *hold = mount;
    if (mount == NULL)
        return NULL;
    const struct posix_filesystem *filesystem = mount->filesystem;
    if (context != NULL)
        *context = mount->context;
    if (hold == NULL)
        session_pool_put(&mount_pool, mount);
    return filesystem;
}

const struct posix_filesystem *posix_vfs_owner(uint64_t identifier,
                                               void **context) {
    return posix_vfs_owner_hold(identifier, context, NULL);
}

const struct posix_filesystem *
posix_vfs_owner_hold(uint64_t identifier, void **context, void **hold) {
    if (hold != NULL)
        *hold = NULL;
    if (identifier == 0)
        return NULL;
    /* The `owns` of each filesystem is asked with the table's lock held, which
     * is only sound because none of them asks the table anything: each compares
     * the identifier against something of its own. */
    const struct posix_filesystem *owner = NULL;
    ulock_lock(&mount_pool.lock);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        const struct posix_mount *mount = (const struct posix_mount *)link;
        const struct posix_filesystem *filesystem = mount->filesystem;
        if (filesystem->owns == NULL)
            continue;
        if (!filesystem->owns(mount->context, identifier))
            continue;
        if (context != NULL)
            *context = mount->context;
        /* The hold is what has the filesystem still there to be read after the
         * table has stopped naming it: `owns` is a question about a mount in
         * the table, and a file read later must not have to ask it again. */
        if (hold != NULL)
            *hold = session_pool_hold_locked(&mount_pool, mount);
        owner = filesystem;
        break;
    }
    ulock_unlock(&mount_pool.lock);
    return owner;
}

void posix_vfs_release_owner(void *hold) {
    if (hold != NULL)
        session_pool_put(&mount_pool, hold);
}

int posix_vfs_create(const char *path, uint32_t mode, struct posix_owner owner,
                     struct aether_archive_entry *entry) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_driver(path, &context);
    if (filesystem == NULL)
        return AETHER_NOT_FOUND;
    if (filesystem->read_only || posix_vfs_read_only(path) ||
        filesystem->create == NULL)
        return AETHER_POSIX_READ_ONLY;
    return filesystem->create(context, path, mode, owner, entry);
}

int posix_vfs_mknod(const char *path, uint32_t mode, uint64_t device,
                    struct posix_owner owner,
                    struct aether_archive_entry *entry) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_driver(path, &context);
    if (filesystem == NULL)
        return AETHER_NOT_FOUND;
    if (filesystem->mknod == NULL)
        return AETHER_POSIX_NOT_SUPPORTED;
    if (filesystem->read_only || posix_vfs_read_only(path))
        return AETHER_POSIX_READ_ONLY;
    return filesystem->mknod(context, path, mode, device, owner, entry);
}

int posix_vfs_chown(uint64_t identifier, uint32_t uid, uint32_t gid) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_owner(identifier, &context);
    /* An ownership is the filesystem's to keep and not the path's, which is why
     * this is named by the inode: the entry the caller resolved is the thing
     * being given away, and a second walk would be a second answer. */
    if (filesystem == NULL)
        return AETHER_NOT_FOUND;
    if (filesystem->read_only || filesystem->chown == NULL)
        return AETHER_POSIX_READ_ONLY;
    return filesystem->chown(context, identifier, uid, gid);
}

int posix_vfs_utimens(const char *path, uint64_t identifier,
                      const int64_t times[4]) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_owner(identifier, &context);
    if (filesystem == NULL)
        filesystem = posix_vfs_driver(path, &context);
    if (filesystem == NULL)
        return AETHER_NOT_FOUND;
    if (filesystem->utimens == NULL)
        return AETHER_POSIX_NOT_SUPPORTED;
    if (filesystem->read_only || posix_vfs_read_only(path))
        return AETHER_POSIX_READ_ONLY;
    return filesystem->utimens(context, identifier, times);
}

int posix_vfs_unlink(const char *path, bool directory) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_driver(path, &context);
    if (filesystem == NULL)
        return AETHER_NOT_FOUND;
    if (filesystem->read_only || posix_vfs_read_only(path) ||
        filesystem->unlink == NULL)
        return AETHER_POSIX_READ_ONLY;
    return filesystem->unlink(context, path, directory);
}

int posix_vfs_symlink(const char *path, const char *target,
                      struct posix_owner owner,
                      struct aether_archive_entry *entry) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_driver(path, &context);
    if (filesystem == NULL)
        return AETHER_NOT_FOUND;
    if (filesystem->read_only || posix_vfs_read_only(path) ||
        filesystem->symlink == NULL)
        return AETHER_POSIX_READ_ONLY;
    return filesystem->symlink(context, path, target, owner, entry);
}

int posix_vfs_link(const char *source, const char *path,
                   struct aether_archive_entry *entry) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_driver(path, &context);
    if (filesystem == NULL)
        return AETHER_NOT_FOUND;
    /* Only the name being made is asked about, because that is the end that
     * changes: a link writes nothing to the file it names again, so a link into
     * a read-only mount from a writable one is still a change to the read-only
     * mount. */
    if (filesystem->read_only || posix_vfs_read_only(path))
        return AETHER_POSIX_READ_ONLY;
    /* A filesystem that cannot hold two names for one file says so, and the two
     * answers are kept apart on purpose: a read-only mount is a mount that
     * would not take the name, and this is a filesystem that has no second name
     * to give. */
    if (filesystem->link == NULL)
        return AETHER_POSIX_NOT_SUPPORTED;
    struct aether_archive_entry resolved;
    int result = posix_vfs_lookup(source, &resolved);
    if (result != AETHER_OK)
        return result;
    return filesystem->link(context, resolved.identifier, path, entry);
}

int posix_vfs_rename(const char *from, const char *to) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_driver(from, &context);
    if (filesystem == NULL)
        return AETHER_NOT_FOUND;
    /* Both ends are asked about: a rename takes a name away as well as giving
     * one, so a read-only mount refuses it at either end. */
    if (filesystem->read_only || posix_vfs_read_only(from) ||
        posix_vfs_read_only(to) || filesystem->rename == NULL)
        return AETHER_POSIX_READ_ONLY;
    return filesystem->rename(context, from, to);
}

/* The initramfs, wrapped in the same interface every other filesystem
 * implements. */
static int archive_lookup(void *context, const char *path,
                          struct aether_archive_entry *entry) {
    (void)context;
    if (path[0] == '/' && path[1] == 0) {
        *entry = (struct aether_archive_entry){
            .name = "/", .mode = 0040755, .links = 1, .identifier = 1};
        return AETHER_OK;
    }
    return aether_archive_find(image_archive, path, entry);
}

static int archive_next(void *context, const char *path, uint64_t *position,
                        struct aether_archive_entry *entry,
                        char name[AETHER_POSIX_NAME_MAX]) {
    (void)context;
    size_t cursor = (size_t)*position;
    int result;
    while ((result = aether_archive_next(image_archive, &cursor, entry)) ==
           AETHER_OK) {
        const char *child = posix_vfs_child(path, entry->name);
        if (child == NULL || strlen(child) >= AETHER_POSIX_NAME_MAX)
            continue;
        memcpy(name, child, strlen(child) + 1);
        *position = cursor;
        return AETHER_OK;
    }
    *position = cursor;
    return result;
}

/* The unit the initramfs is measured in: a page, which is how the image was
 * mapped and the only granularity its size has. */
#define POSIX_ARCHIVE_BLOCK 4096U

/* What the initramfs is made of is the image, and the image is a fixed number
 * of bytes of memory handed to the server at startup. */
static int archive_stats(void *context, struct posix_filesystem_space *space) {
    (void)context;
    *space = (struct posix_filesystem_space){
        .block_size = POSIX_ARCHIVE_BLOCK,
        .blocks = (image_bytes + POSIX_ARCHIVE_BLOCK - 1) / POSIX_ARCHIVE_BLOCK,
        .free_blocks = 0,
        .reserved_blocks = 0,
        .inodes = 0,
        .free_inodes = 0};
    return AETHER_OK;
}

static const struct posix_filesystem archive_filesystem = {
    .name = "initramfs",
    .read_only = true,
    .lookup = archive_lookup,
    .next = archive_next,
    .stats = archive_stats};

void posix_vfs_init(const struct aether_archive *archive, aether_handle_t image,
                    const uint8_t *image_data, size_t image_size) {
    image_archive = archive;
    image_bytes = image_size;
    image_source = image_data;
    image_memory = image;
    /* The pools begin empty, as the tables these replaced began empty, so
     * there is nothing to clear here; the server is initialized once. */
    (void)posix_vfs_volume(image, image_data, image_size);
    /* Made from the image the kernel handed the server, which is the name the
     * mount table reports it by: nothing else in the system can say where the
     * root came from. */
    (void)posix_vfs_mount("/", &archive_filesystem, NULL,
                          &(struct posix_mount_origin){.source = "initramfs"});
}
