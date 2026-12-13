#include "files.h"
#include "flock.h"
#include "blockclient.h"
#include "credential.h"
#include "exec.h"
#include "cdevclient.h"
#include "drmclient.h"
#include "fsclient.h"
#include "inotify.h"
#include "inputclient.h"
#include "inet.h"
#include "memfd.h"
#include "nodes.h"
#include "pager.h"
#include "pipe.h"
#include "procfs.h"
#include "pty.h"
#include "terminal.h"
#include "soundclient.h"
#include "vfs.h"
#include "vt.h"
#include <aether/ambus.h>
#include <aether/input.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>

/* Whether `AETHER_POSIX_NAME_TO_HANDLE` should follow a link at the end of the
 * path it was given. */
#define POSIX_AT_SYMLINK_FOLLOW 0x400U
#define POSIX_AT_SYMLINK_NOFOLLOW 0x100U
#define POSIX_AT_EMPTY_PATH 0x1000U

static const struct aether_bootstrap *boot;
static uint32_t page_size;

/* The devices a console driver is behind. */
static struct {
    uint64_t device;
    const char *service;
    aether_handle_t endpoint;
    struct posix_terminal terminal;
} terminal_devices[] = {
    {.device = AETHER_DEVICE_CONSOLE, .service = "console/0"}};

void posix_files_init(const struct aether_archive *source,
                      const struct aether_bootstrap *bootstrap, uint32_t page) {
    (void)source;
    boot = bootstrap;
    page_size = page;
    posix_vt_init(&terminal_devices[0].terminal);
}

/* Which entry of the driver table a device number names, or -1 when no console
 * driver is behind it. */
static int terminal_index(struct posix_terminal *controlling, uint64_t device) {
    if (device == AETHER_DEVICE_TTY) {
        if (controlling == NULL)
            return -1;
        for (size_t index = 0;
             index < sizeof(terminal_devices) / sizeof(terminal_devices[0]);
             ++index)
            if (posix_terminal_backend(controlling) ==
                &terminal_devices[index].terminal)
                return (int)index;
        return -1;
    }
    /* A virtual terminal is served by the same console driver as /dev/console
     * and differs from it in what it means rather than in who answers. */
    if (AETHER_DEVICE_MAJOR(device) == AETHER_MAJOR_VT) {
        for (size_t index = 0;
             index < sizeof(terminal_devices) / sizeof(terminal_devices[0]);
             ++index)
            if (terminal_devices[index].device == AETHER_DEVICE_CONSOLE)
                return (int)index;
        return -1;
    }
    for (size_t index = 0;
         index < sizeof(terminal_devices) / sizeof(terminal_devices[0]);
         ++index)
        if (terminal_devices[index].device == device)
            return (int)index;
    return -1;
}

static int lookup(const char *path, struct aether_archive_entry *entry) {
    return posix_vfs_lookup(path, entry);
}

/* A descriptor carries the entry it was opened with, which for a file that can
 * grow is only true until the next write. */
static int refresh(struct posix_description *description) {
    /* Reopened memfds share their metadata through the anonymous file. */
    if (description->kind == POSIX_DESCRIPTION_MEMFD) {
        description->entry.size = description->memfd->length;
        return AETHER_OK;
    }
    if (description->kind == POSIX_DESCRIPTION_PIDFD)
        return AETHER_OK;
    if (posix_nodes_owns(description->entry.identifier))
        return posix_nodes_refresh(description->entry.identifier,
                                   &description->entry);
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_owner(description->entry.identifier, &context);
    if (filesystem == NULL || filesystem->stat == NULL)
        return AETHER_OK;
    /* A file that is gone or unreadable leaves the descriptor with what it
       was opened with, rather than with an entry that is not there. */
    struct aether_archive_entry entry = description->entry;
    int result =
        filesystem->stat(context, description->entry.identifier, &entry);
    if (result == AETHER_BUSY)
        return result;
    if (result == AETHER_OK)
        description->entry = entry;
    return AETHER_OK;
}

/* Whether an entry is something whose length can be set. */
static bool truncatable(const struct aether_archive_entry *entry) {
    return (entry->mode & 0170000U) == 0100000U;
}

/* Why a file that cannot be truncated is refused. */
static int refusal(const struct aether_archive_entry *entry) {
    if ((entry->mode & 0170000U) == 0040000U)
        return AETHER_POSIX_IS_DIRECTORY;
    return AETHER_INVALID;
}

/* Set the length of the file an inode names. */
static int truncate_inode(uint64_t identifier, uint64_t length) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_owner(identifier, &context);
    if (filesystem == NULL || filesystem->truncate == NULL)
        return AETHER_POSIX_READ_ONLY;
    return filesystem->truncate(context, identifier, length);
}

/* Make what has been written of an inode outlive a crash. */
static int flush_inode(uint64_t identifier) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_owner(identifier, &context);
    if (filesystem == NULL || filesystem->flush == NULL)
        return AETHER_OK;
    return filesystem->flush(context, identifier);
}

/* Set the permissions of the entry an inode names. */
static int chmod_inode(uint64_t identifier, uint32_t mode) {
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_owner(identifier, &context);
    /* A filesystem that cannot be written to, and one that has nothing to write
     * with, are told apart nowhere: what a caller asked for is a change this
     * file cannot be given, and both are that. */
    if (filesystem == NULL || filesystem->chmod == NULL ||
        filesystem->read_only)
        return AETHER_POSIX_READ_ONLY;
    return filesystem->chmod(context, identifier, mode);
}

/* Give a file to somebody else, or give it a group. */
static int chown_entry(const struct posix_process *process,
                       const struct aether_archive_entry *entry, uint32_t uid,
                       uint32_t gid) {
    bool root = posix_capable(process, AETHER_POSIX_CAP_CHOWN);
    uint32_t wanted_uid =
        uid == AETHER_POSIX_CREDENTIAL_SAME ? entry->uid : uid;
    uint32_t wanted_gid =
        gid == AETHER_POSIX_CREDENTIAL_SAME ? entry->gid : gid;
    if (!root && process->euid != entry->uid)
        return AETHER_POSIX_PERMISSION;
    if (wanted_uid != entry->uid && !root)
        return AETHER_POSIX_PERMISSION;
    if (wanted_gid != entry->gid && !root &&
        (!posix_credential_owns(process, entry) ||
         !posix_credential_group(process, wanted_gid)))
        return AETHER_POSIX_PERMISSION;
    return posix_vfs_chown(entry->identifier, wanted_uid, wanted_gid);
}

static void parent(char *path) {
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] != '/')
        --length;
    if (length > 1)
        --length;
    path[length] = 0;
}

/* The directory above one, for a process that is held to the top of a tree:
 * ".." at what a process was given as its root is the root itself, which is
 * what makes that name the top of its filesystem rather than a directory in
 * somebody else's. */
static void ascend(char *path, const char *root) {
    size_t length = strlen(path);
    size_t root_length = strlen(root);
    if (length != root_length || memcmp(path, root, length) != 0)
        parent(path);
}

/* What a link points at, whether it stored that or not. */
static int link_target(const struct posix_process *process,
                       const struct aether_archive_entry *entry, char *target,
                       size_t capacity) {
    if (entry->data != NULL && entry->size != 0) {
        if (entry->size + 1 > capacity)
            return AETHER_POSIX_NAME_TOO_LONG;
        /* A target is a path, and a path has no nulls in it: one that does is a
         * filesystem's own mistake, and following it would go somewhere the
         * name never said. */
        for (size_t index = 0; index < entry->size; ++index)
            if (entry->data[index] == 0)
                return AETHER_INVALID;
        memcpy(target, entry->data, entry->size);
        target[entry->size] = 0;
        return AETHER_OK;
    }
    void *context;
    const struct posix_filesystem *owner =
        posix_vfs_owner(entry->identifier, &context);
    if (owner == NULL || owner->link_target == NULL)
        return AETHER_NOT_FOUND;
    return owner->link_target(context, entry->identifier, process->pid, target,
                              capacity);
}

/* Walk `path` to the entry it names, and say whether the process was allowed to
 * walk it. */
static int resolve_path_with_file(
    const struct posix_process *process, const char *path,
    const char *directory, bool follow, struct aether_archive_entry *entry,
    struct aether_archive_entry *holder, char canonical[AETHER_POSIX_PATH_MAX],
    struct posix_description **file, bool socket, bool stat_target,
    const struct posix_file_identity *identity) {
    struct posix_file_identity effective;
    if (identity == NULL) {
        effective = posix_credential_file_identity(process, true);
        identity = &effective;
    }
    canonical[0] = 0;
    size_t length = strnlen(path, AETHER_POSIX_PATH_MAX);
    if (length == 0)
        return AETHER_NOT_FOUND;
    if (length == AETHER_POSIX_PATH_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;
    char pending[AETHER_POSIX_PATH_MAX];
    memcpy(pending, path, length + 1);
    /* Where the two kinds of path start. */
    const char *base = path[0] == '/' ? process->root : directory;
    memcpy(canonical, base, strlen(base) + 1);
    int result = lookup(canonical, entry);
    if (result != AETHER_OK) {
        canonical[0] = 0;
        return result;
    }
    char *cursor = pending;
    unsigned int links = 0;
    for (;;) {
        while (*cursor == '/')
            ++cursor;
        if (*cursor == 0)
            return AETHER_OK;
        /* Descending into `entry`. */
        if (!posix_file_identity_access(identity, entry, POSIX_ACCESS_EXECUTE))
            return AETHER_POSIX_ACCESS;
        if (holder != NULL)
            *holder = *entry;
        char *component = cursor;
        while (*cursor != 0 && *cursor != '/')
            ++cursor;
        size_t count = (size_t)(cursor - component);
        if (count == 1 && component[0] == '.')
            continue;
        if (count == 2 && component[0] == '.' && component[1] == '.') {
            ascend(canonical, process->root);
            result = lookup(canonical, entry);
            if (result != AETHER_OK) {
                canonical[0] = 0;
                return result;
            }
            continue;
        }
        if (count > 255)
            return AETHER_POSIX_NAME_TOO_LONG;
        size_t used = strlen(canonical);
        size_t separator = used > 1 ? 1 : 0;
        if (count + separator >= AETHER_POSIX_PATH_MAX - used)
            return AETHER_POSIX_NAME_TOO_LONG;
        if (separator != 0)
            canonical[used++] = '/';
        memcpy(canonical + used, component, count);
        canonical[used + count] = 0;
        result = lookup(canonical, entry);
        if (result != AETHER_OK) {
            /* Only an absent final component can be created. A prefix is not
             * the requested destination when a parent directory is missing. */
            const char *remaining = cursor;
            while (*remaining == '/')
                ++remaining;
            if (*remaining != 0)
                canonical[0] = 0;
            return result;
        }
        uint32_t type = entry->mode & 0170000U;
        if (type == 0120000U && (follow || *cursor == '/')) {
            if (++links > 40)
                return AETHER_POSIX_SYMLINK_LOOP;
            if (stat_target && *cursor == 0) {
                struct posix_description *description;
                result = posix_procfs_self_fd(process, entry->identifier,
                                              &description);
                if (result != AETHER_OK)
                    return result;
                if (description != NULL) {
                    result = refresh(description);
                    if (result == AETHER_OK)
                        *entry = description->entry;
                    return result;
                }
            }
            if (file != NULL && *cursor == 0) {
                result = posix_procfs_reopen(process, entry->identifier, socket,
                                             file);
                if (result != AETHER_OK)
                    return result;
                if (*file != NULL) {
                    *entry = (*file)->entry;
                    if ((*file)->kind == POSIX_DESCRIPTION_MEMFD)
                        entry->size = (*file)->memfd->length;
                    return AETHER_OK;
                }
            }
            size_t suffix = strlen(cursor);
            char expanded[AETHER_POSIX_PATH_MAX];
            result = link_target(process, entry, expanded, sizeof(expanded));
            if (result != AETHER_OK) {
                canonical[0] = 0;
                return result;
            }
            size_t expanded_length = strlen(expanded);
            if (expanded_length == 0)
                return AETHER_NOT_FOUND;
            if (expanded_length + suffix + 1 > sizeof(expanded))
                return AETHER_POSIX_NAME_TOO_LONG;
            memcpy(expanded + expanded_length, cursor, suffix + 1);
            /* A link that points at a place rather than at a name in the
             * directory it is in: where that place is is the top of this
             * process's filesystem again, which is also what keeps a link out
             * of the tree it is in from climbing out of it. */
            if (expanded[0] == '/') {
                memcpy(canonical, process->root, strlen(process->root) + 1);
            } else {
                ascend(canonical, process->root);
            }
            memcpy(pending, expanded, expanded_length + suffix + 1);
            cursor = pending;
            result = lookup(canonical, entry);
            if (result != AETHER_OK) {
                canonical[0] = 0;
                return result;
            }
            continue;
        }
        if (*cursor == '/' && type != 0040000U)
            return AETHER_POSIX_NOT_DIRECTORY;
    }
}

static int resolve_path(const struct posix_process *process, const char *path,
                        const char *directory, bool follow,
                        struct aether_archive_entry *entry,
                        struct aether_archive_entry *holder,
                        char canonical[AETHER_POSIX_PATH_MAX]) {
    return resolve_path_with_file(process, path, directory, follow, entry,
                                  holder, canonical, NULL, false, false, NULL);
}

int posix_resolve(const struct posix_process *process, const char *path,
                  bool follow, struct aether_archive_entry *entry,
                  char canonical[AETHER_POSIX_PATH_MAX]) {
    return resolve_path(process, path, process->cwd, follow, entry, NULL,
                        canonical);
}

/* Bind a socket to a path, which is the one path operation whose last component
 * is expected *not* to be there: making the name is what the call does. */
static int bind_path(struct posix_process *process, const char *path,
                     uint64_t descriptor) {
    size_t length = strlen(path);
    const char *slash = NULL;
    for (size_t index = 0; index < length; ++index)
        if (path[index] == '/')
            slash = path + index;
    const char *name = slash != NULL ? slash + 1 : path;
    /* A path that ends in a slash names a directory, and a directory is not a
     * name a socket can be bound to. */
    if (*name == 0 || strlen(name) > AETHER_POSIX_NAME_MAX)
        return AETHER_NOT_FOUND;
    char holder[AETHER_POSIX_PATH_MAX];
    if (slash == NULL) {
        /* A name on its own is a name in the current directory. */
        memcpy(holder, ".", 2);
    } else if (slash == path) {
        memcpy(holder, "/", 2);
    } else {
        size_t count = (size_t)(slash - path);
        memcpy(holder, path, count);
        holder[count] = 0;
    }
    struct aether_archive_entry directory;
    char canonical[AETHER_POSIX_PATH_MAX];
    int result = resolve_path(process, holder, process->cwd, true, &directory,
                              NULL, canonical);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    /* Binding a socket is making a name, like a `mkfifo` or a `mknod` is, so it
     * is the directory's write bit that decides it. */
    if (!posix_credential_access(process, &directory, POSIX_ACCESS_WRITE))
        return AETHER_POSIX_ACCESS;
    size_t used = strlen(canonical);
    size_t separator = used > 1 ? 1 : 0;
    size_t count = strlen(name);
    if (used + separator + count + 1 > sizeof(canonical))
        return AETHER_POSIX_NAME_TOO_LONG;
    if (separator != 0)
        canonical[used++] = '/';
    memcpy(canonical + used, name, count + 1);
    return posix_socket_bind(process, descriptor, canonical, path);
}

static int named_path(const struct posix_description *description, char *path,
                      size_t capacity) {
    /* A file that was opened by a path is named by the path it was opened by.
     */
    if (description->path != NULL) {
        size_t length = strlen(description->path);
        if (length + 1 > capacity)
            return AETHER_POSIX_NAME_TOO_LONG;
        memcpy(path, description->path, length + 1);
        return AETHER_OK;
    }
    if (posix_nodes_owns(description->entry.identifier))
        return posix_nodes_path(description->entry.identifier, path, capacity);
    /* A filesystem that stores its entries by inode has no name to hand back
       with them, so it is the one that has to produce the path. */
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_owner(description->entry.identifier, &context);
    if (filesystem != NULL && filesystem->path != NULL)
        return filesystem->path(context, description->entry.identifier, path,
                                capacity);
    const char *name = description->entry.name;
    if (name == NULL)
        return AETHER_NOT_FOUND;
    while (name[0] == '/' || (name[0] == '.' && name[1] == '/'))
        name += name[0] == '/' ? 1 : 2;
    size_t length = strnlen(name, capacity);
    if (length >= capacity - 1)
        return AETHER_POSIX_NAME_TOO_LONG;
    path[0] = '/';
    memcpy(path + 1, name, length + 1);
    return AETHER_OK;
}

/* The path a descriptor was opened by, when the file it names has one. */
int posix_files_descriptor_path(const struct posix_process *process,
                                uint32_t descriptor, char *path,
                                size_t capacity) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[descriptor].description == NULL)
        return AETHER_BAD_HANDLE;
    return named_path(process->descriptors[descriptor].description, path,
                      capacity);
}

static int directory_path(const struct posix_process *process,
                          uint64_t descriptor,
                          char path[AETHER_POSIX_PATH_MAX]) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[descriptor].description == NULL)
        return AETHER_BAD_HANDLE;
    const struct posix_description *description =
        process->descriptors[descriptor].description;
    if (!description->file || (description->entry.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    return named_path(description, path, AETHER_POSIX_PATH_MAX);
}

static int path_access(struct posix_process *process, const char *path,
                       const uint64_t *arguments,
                       char canonical[AETHER_POSIX_PATH_MAX]) {
    uint64_t mode = arguments[0], relative = arguments[1], flags = arguments[2];
    if (mode > 7 || (flags & ~(uint64_t)(AETHER_POSIX_ACCESS_EFFECTIVE |
                                         AETHER_POSIX_ACCESS_NOFOLLOW |
                                         AETHER_POSIX_ACCESS_EMPTY_PATH)) != 0)
        return AETHER_INVALID;

    struct posix_file_identity identity = posix_credential_file_identity(
        process, (flags & AETHER_POSIX_ACCESS_EFFECTIVE) != 0);
    struct aether_archive_entry entry;
    struct posix_description *description = NULL;
    int result;
    if (path[0] == 0) {
        if ((flags & AETHER_POSIX_ACCESS_EMPTY_PATH) == 0)
            return AETHER_NOT_FOUND;
        if (relative != 0) {
            if (relative > AETHER_POSIX_FD_LIMIT ||
                process->descriptors[relative - 1].description == NULL)
                return AETHER_BAD_HANDLE;
            description = process->descriptors[relative - 1].description;
            result = refresh(description);
            entry = description->entry;
        } else {
            memcpy(canonical, process->cwd, strlen(process->cwd) + 1);
            result = lookup(canonical, &entry);
        }
    } else {
        char directory[AETHER_POSIX_PATH_MAX];
        const char *base = process->cwd;
        if (relative != 0 && path[0] != '/') {
            result = directory_path(process, relative - 1, directory);
            if (result != AETHER_OK)
                return result;
            base = directory;
        }
        result = resolve_path_with_file(
            process, path, base, (flags & AETHER_POSIX_ACCESS_NOFOLLOW) == 0,
            &entry, NULL, canonical, NULL, false, false, &identity);
    }
    if (result != AETHER_OK || mode == 0)
        return result;
    if (!posix_file_identity_access(&identity, &entry, (uint32_t)mode))
        return AETHER_POSIX_ACCESS;

    uint32_t type = entry.mode & 0170000U;
    uint32_t mount =
        description != NULL
            ? posix_vfs_held_mount_flags(description->filesystem_hold)
            : posix_vfs_mount_flags(canonical);
    if (type == 0100000U && (mode & POSIX_ACCESS_EXECUTE) != 0 &&
        (mount & AETHER_POSIX_MOUNT_NOEXEC) != 0)
        return AETHER_POSIX_ACCESS;
    if ((mode & POSIX_ACCESS_WRITE) != 0 &&
        (type == 0100000U || type == 0040000U || type == 0120000U)) {
        const struct posix_filesystem *filesystem =
            description != NULL ? description->filesystem
                                : posix_vfs_driver(canonical, NULL);
        if ((mount & AETHER_POSIX_MOUNT_READ_ONLY) != 0 ||
            (filesystem != NULL && filesystem->read_only))
            return AETHER_POSIX_READ_ONLY;
    }
    return AETHER_OK;
}

/* "." and ".." are answered here rather than by any filesystem: they name the
 * directory that was listed and the one above it, which is a property of the
 * walk and not of what is stored. */
static int directory_next(const char *path, uint64_t *position,
                          struct aether_posix_directory_entry *output) {
    struct aether_archive_entry entry;
    char name[AETHER_POSIX_NAME_MAX];
    const char *reported = NULL;
    for (;;) {
        if (*position < 2) {
            uint64_t index = (*position)++;
            char target[AETHER_POSIX_PATH_MAX];
            memcpy(target, path, strlen(path) + 1);
            if (index == 1)
                parent(target);
            reported = index == 0 ? "." : "..";
            int result = lookup(target, &entry);
            if (result != AETHER_OK)
                return result;
        } else {
            uint64_t cursor = *position - 2;
            int result = posix_vfs_next(path, &cursor, &entry, name);
            if (result != AETHER_OK)
                return result;
            *position = 2 + cursor;
            reported = name;
        }
        size_t length = strnlen(reported, sizeof(output->name));
        if (length == sizeof(output->name))
            return AETHER_POSIX_NAME_TOO_LONG;
        *output = (struct aether_posix_directory_entry){
            .inode = entry.identifier,
            .next = *position,
            .mode = entry.mode,
            .name_length = (uint32_t)length};
        memcpy(output->name, reported, length + 1);
        return AETHER_OK;
    }
}

static aether_handle_t directory_memory;
static struct aether_posix_directory_entry *directory_records;
static struct ulock directory_lock;

static int directory_request(struct posix_process *process,
                             struct aether_posix_control *control,
                             aether_handle_t memory,
                             const struct aether_completion *completion) {
    _Static_assert(sizeof(struct aether_posix_directory_entry) == 280,
                   "directory entry ABI");
    char path[AETHER_POSIX_PATH_MAX];
    uint64_t descriptor = control->arguments[0];
    int result = directory_path(process, descriptor, path);
    if (result != AETHER_OK)
        return result;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description->identifier != control->arguments[1] ||
        (description->status & AETHER_POSIX_READ) == 0)
        return AETHER_BAD_HANDLE;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 ||
        completion->length < sizeof(struct aether_posix_directory_entry) ||
        completion->length > AETHER_INFO_MAX_READ)
        return AETHER_INVALID;
    /* Reuse our own mapping; copying out avoids a shootdown per refill. */
    ulock_lock(&directory_lock);
    if (directory_records == NULL) {
        int64_t created = aether_memory_create(
            AETHER_INFO_MAX_READ, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (created < 0) {
            ulock_unlock(&directory_lock);
            return (int)created;
        }
        int64_t window =
            aether_map_any(0, (uint64_t)created, 0, AETHER_INFO_MAX_READ,
                           AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (window < 0) {
            (void)aether_destroy_handle((uint64_t)created);
            ulock_unlock(&directory_lock);
            return (int)window;
        }
        directory_memory = (uint64_t)created;
        directory_records = (void *)(uintptr_t)window;
    }
    uint64_t position = description->offset;
    size_t count = 0;
    struct aether_posix_directory_entry *records = directory_records;
    size_t capacity = (size_t)completion->length / sizeof(*records);
    while (count < capacity) {
        result = directory_next(path, &position, &records[count]);
        if (result != AETHER_OK)
            break;
        ++count;
    }
    if (result == AETHER_OK || result == AETHER_NOT_FOUND)
        result = count == 0 ? AETHER_OK
                            : aether_memory_copy(directory_memory, 0, memory, 0,
                                                 count * sizeof(*records));
    ulock_unlock(&directory_lock);
    if (result != AETHER_OK)
        return result;
    int64_t seek =
        posix_seek(process, (uint32_t)descriptor, (int64_t)position, 0);
    if (seek < 0)
        return (int)seek;
    control->arguments[0] = count;
    return AETHER_OK;
}

static int path_snapshot(aether_handle_t memory,
                         const struct aether_completion *completion,
                         char path[AETHER_POSIX_PATH_MAX]) {
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length == 0 ||
        completion->length > AETHER_POSIX_PATH_MAX) {
        return AETHER_INVALID;
    }
    int result =
        aether_memory_read(memory, 0, path, (size_t)completion->length);
    if (result != AETHER_OK)
        return result;
    size_t length = strnlen(path, (size_t)completion->length);
    if (length + 1 == completion->length)
        return AETHER_OK;
    return AETHER_INVALID;
}

static bool xattr_operation(uint32_t operation) {
    return operation >= AETHER_POSIX_SETXATTR &&
           operation <= AETHER_POSIX_REMOVEXATTR;
}

/* The path at the head of a request, for the calls that carry something after
 * it. */
static int path_prefix(aether_handle_t memory,
                       const struct aether_completion *completion,
                       char path[AETHER_POSIX_PATH_MAX]) {
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length == 0)
        return AETHER_INVALID;
    /* Only as much of the request as could hold a path is looked at. */
    uint64_t length = completion->length;
    if (length > AETHER_POSIX_PATH_MAX)
        length = AETHER_POSIX_PATH_MAX;
    int result = aether_memory_read(memory, 0, path, (size_t)length);
    if (result != AETHER_OK)
        return result;
    /* A request with no null in it has no path in it, which is the same
     * malformed request `path_snapshot` refuses a request of several paths for.
     */
    return strnlen(path, (size_t)length) < (size_t)length ? AETHER_OK
                                                          : AETHER_INVALID;
}

static uint64_t mode_links(const struct aether_archive_entry *entry) {
    return entry->mode | (uint64_t)entry->links << 32;
}

static uint64_t owners(const struct aether_archive_entry *entry) {
    return entry->uid | (uint64_t)entry->gid << 32;
}

static int xattr_request(struct posix_process *process,
                         struct aether_posix_control *control,
                         aether_handle_t memory, size_t length,
                         const char *path, char *canonical) {
    uint32_t operation = control->operation;
    const uint64_t *args = control->arguments;
    size_t offset = strlen(path) + 1;
    bool list = operation == AETHER_POSIX_LISTXATTR;
    bool remove = operation == AETHER_POSIX_REMOVEXATTR;
    bool set = operation == AETHER_POSIX_SETXATTR;
    uint64_t size = list ? args[0] : remove ? 0 : args[1];
    uint64_t flags = set ? args[2] : 0;
    if ((flags != 0 && flags != AETHER_POSIX_XATTR_CREATE &&
         flags != AETHER_POSIX_XATTR_REPLACE) ||
        (set && size > AETHER_POSIX_XATTR_SIZE_MAX) || size > length - offset)
        return AETHER_INVALID;
    size_t payload = length - (size_t)size;
    char name[AETHER_POSIX_NAME_MAX];
    if (!list) {
        size_t name_length = payload - offset;
        if (args[0] != offset || name_length < 2 || name_length > sizeof(name))
            return AETHER_INVALID;
        int result = aether_memory_read(memory, offset, name, name_length);
        if (result != AETHER_OK)
            return result;
        if (strnlen(name, name_length) + 1 != name_length)
            return AETHER_INVALID;
    } else if (payload != offset)
        return AETHER_INVALID;

    uint64_t selector = args[3];
    struct aether_archive_entry entry;
    const char *changed = NULL;
    if (selector == 0 || selector == AETHER_POSIX_XATTR_NOFOLLOW) {
        int result =
            posix_resolve(process, path, selector == 0, &entry, canonical);
        if (result != AETHER_OK)
            return result;
        changed = canonical;
    } else {
        if (*path != 0)
            return AETHER_INVALID;
        if (selector > AETHER_POSIX_FD_LIMIT)
            return AETHER_BAD_HANDLE;
        struct posix_description *description =
            process->descriptors[selector - 1].description;
        if (description == NULL || !description->file)
            return AETHER_BAD_HANDLE;
        entry = description->entry;
        if ((set || remove) && named_path(description, canonical,
                                          AETHER_POSIX_PATH_MAX) == AETHER_OK)
            changed = canonical;
    }
    if (changed != NULL && (set || remove) && posix_vfs_read_only(changed))
        return AETHER_POSIX_READ_ONLY;
    int result = posix_nodes_xattr(
        process, entry.identifier, operation, list ? NULL : name,
        (uint32_t)flags, memory, payload, (size_t)size, &control->arguments[0]);
    if (result == AETHER_OK && changed != NULL && (set || remove))
        posix_inotify_notify(changed, (entry.mode & 0170000U) == 0040000U,
                             AETHER_POSIX_IN_ATTRIB, AETHER_POSIX_IN_ATTRIB);
    return result;
}

/* What a client needs to act on an open descriptor without asking again: the
 * stat fields, and whatever the bytes themselves live in. */
_Static_assert(AETHER_POSIX_SLOTS == 6,
               "the reply below is written slot by slot");

static void file_data(struct posix_request *request,
                      struct aether_posix_control *control, uint32_t descriptor,
                      const struct posix_description *description) {
    bool no_memory =
        control->operation == AETHER_POSIX_OPEN
            ? (control->arguments[2] & AETHER_POSIX_OPEN_NO_MEMORY) != 0
            : control->arguments[2] != 0;
    const struct aether_archive_entry *entry = &description->entry;
    if (control->operation == AETHER_POSIX_OPEN) {
        control->arguments[0] = descriptor;
        control->arguments[1] = entry->device;
        control->arguments[2] = entry->size;
        control->arguments[3] = mode_links(entry);
        control->arguments[4] = owners(entry);
        control->arguments[5] = entry->modified;
    } else {
        control->arguments[0] = entry->device;
        control->arguments[1] = description->identifier;
        control->arguments[2] = entry->size;
        control->arguments[3] = mode_links(entry);
        control->arguments[4] = owners(entry);
        control->arguments[5] = entry->modified;
    }
    /* The kinds of file whose bytes travel over a channel the descriptor holds:
     * a device a driver answers for, and a byte stream -- a pipe or a socket,
     * which are the same thing here and differ only in what a caller is told it
     * is holding. */
    uint32_t type = entry->mode & 0170000U;
    if (type == 0020000U || type == 0010000U || type == 0140000U) {
        if (description->channel != 0) {
            request->response.capability = description->channel;
            request->response.rights = AMBUS_CHANNEL_RIGHTS;
        }
        return;
    }
    if (!no_memory && type == 0100000U && entry->size != 0) {
        const struct posix_volume *volume = posix_vfs_volume_of(entry->data);
        /* No image holds these bytes, so there is nothing to map: the
         * filesystem that owns the file fetches them when they are asked for,
         * and the size in the reply is all the caller needs to ask at all. */
        if (volume == NULL)
            return;
        request->response.memory = volume->memory;
        request->response.offset = (uint64_t)(entry->data - volume->data);
        request->response.length = entry->size;
        request->response.rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP;
        /* Three numbers out of the volume and the caller has a handle to the
         * memory itself, which the reply keeps alive on its own. */
        posix_vfs_release_volume(volume);
    }
}

/* Let go of the window a waiting data request left mapped. */
void posix_files_release_window(struct posix_request *request) {
    if (request->sendfile_memory != 0) {
        (void)aether_destroy_handle(request->sendfile_memory);
        request->sendfile_memory = 0;
    }
    if (request->file_window == 0)
        return;
    (void)aether_unmap(0, request->file_window, request->file_window_size);
    request->file_window = 0;
    request->file_window_size = 0;
}

/* Where a data request moves at: the position the descriptor keeps, or one the
 * caller named for this call alone. */
static uint64_t position_of(const uint64_t *arguments,
                            const struct posix_description *description) {
    return arguments[3] == AETHER_POSIX_AT_DESCRIPTOR ? description->offset
                                                      : arguments[3];
}

/* The descriptor a data request names, with its entry brought up to date: a
 * file another descriptor grew has to be seen at its new length. */
static int described(struct posix_process *process, uint64_t *arguments,
                     uint32_t access, struct posix_description **out) {
    if (arguments[0] >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[arguments[0]].description;
    if (description == NULL || description->identifier != arguments[1] ||
        !description->file || (description->status & access) != access)
        return AETHER_BAD_HANDLE;
    if (description->input_revoked)
        return AETHER_POSIX_DEVICE_REVOKED;
    int result = refresh(description);
    if (result != AETHER_OK)
        return result;
    *out = description;
    return AETHER_OK;
}

/* Whether a request can be answered without the filesystem. */
uint64_t posix_file_request_device(struct posix_process *process,
                                   struct aether_posix_control *control) {
    if (control->operation != AETHER_POSIX_FD_READ &&
        control->operation != AETHER_POSIX_FD_READ_DATA)
        return 0;
    uint64_t descriptor = control->arguments[0];
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return 0;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL)
        return 0;
    return description->entry.device;
}

bool posix_file_request_is_local(struct posix_process *process,
                                 struct aether_posix_control *control) {
    if (control->operation == AETHER_POSIX_FD_READAHEAD)
        return true;
    if (control->operation == AETHER_POSIX_RECORD_LOCK)
        return control->arguments[3] != 2;
    /* A device is not in a filesystem: a read of one is a driver's to answer
     * and never reaches the filesystem, which is the whole of what both callers
     * of this are asking about. */
    if (posix_file_request_device(process, control) != 0)
        return true;
    /* A memory object is the other thing that is already here rather than in a
     * filesystem. */
    bool pending = control->operation == AETHER_POSIX_FD_IOCTL &&
                   control->arguments[3] == 0x541bU;
    if (!pending && control->operation != AETHER_POSIX_FD_READ &&
        control->operation != AETHER_POSIX_FD_READ_DATA &&
        control->operation != AETHER_POSIX_SENDFILE)
        return false;
    uint64_t descriptor = control->arguments[0];
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return false;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    return description != NULL &&
           (description->kind == POSIX_DESCRIPTION_MEMFD ||
            (pending &&
             (description->pipe != NULL || description->socket != NULL)));
}

/* The bytes of a file this server holds or knows how to ask for at `position`.
 */
int posix_file_bytes(struct posix_description *description, uint64_t position,
                     aether_handle_t memory, uint64_t memory_offset,
                     size_t count, size_t *actual) {
    *actual = 0;
    const struct posix_volume *volume =
        posix_vfs_volume_of(description->entry.data);
    if (volume != NULL) {
        uint64_t length = description->entry.size;
        size_t take = 0;
        if (position < length) {
            take = (size_t)(length - position);
            if (take > count)
                take = count;
        }
        uintptr_t base = (uintptr_t)volume->data;
        uintptr_t data = (uintptr_t)description->entry.data;
        uint64_t source = data >= base ? data - base : UINT64_MAX;
        int result =
            source > volume->size || position > volume->size - source ||
                    take > volume->size - source - position
                ? AETHER_INVALID
            : take == 0 ? AETHER_OK
                        : aether_memory_copy(volume->memory, source + position,
                                             memory, memory_offset, take);
        posix_vfs_release_volume(volume);
        if (result != AETHER_OK)
            return result;
        *actual = take;
        return AETHER_OK;
    }
    /* The filesystem the file was opened in, when it was resolved then: it is
     * an answer the mount table cannot give any more, and the read is of the
     * file it was opened as. */
    void *context = description->filesystem_context;
    const struct posix_filesystem *driver = description->filesystem;
    if (driver == NULL)
        driver = posix_vfs_owner(description->entry.identifier, &context);
    if (driver == NULL || driver->read == NULL)
        return AETHER_NOT_SUPPORTED;
    /* Arm before reading the current value so a concurrent update remains
     * pending even if it happens while the filesystem is filling the buffer. */
    if (position == 0 && count != 0 && description->file_watch != NULL)
        posix_file_watch_acknowledge(description->file_watch);
    return driver->read(context, description->entry.identifier, position,
                        memory, memory_offset, count, actual);
}

static int sendfile_request(struct posix_process *process,
                            struct aether_posix_control *control) {
    uint64_t *args = control->arguments;
    if (args[0] >= AETHER_POSIX_FD_LIMIT || args[2] >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *input = process->descriptors[args[0]].description;
    struct posix_description *output =
        process->descriptors[args[2]].description;
    if (input == NULL || input->identifier != args[1] ||
        (input->status & AETHER_POSIX_READ) == 0 || output == NULL ||
        output->identifier != args[3] ||
        (output->status & AETHER_POSIX_WRITE) == 0)
        return AETHER_BAD_HANDLE;
    if (!input->file || (input->entry.mode & 0170000U) != 0100000U ||
        (output->status & AETHER_POSIX_APPEND) != 0)
        return AETHER_INVALID;
    /* shortcut: only stream sinks, extend when file-to-file sendfile is needed.
     */
    bool inet = output->socket != NULL && output->socket->inet != NULL &&
                output->socket->type == POSIX_SOCKET_STREAM &&
                (output->socket->domain == 2 || output->socket->domain == 10);
    if ((!inet && output->pipe == NULL) ||
        (output->socket != NULL && output->socket->type != POSIX_SOCKET_STREAM))
        return AETHER_INVALID;
    uint64_t position =
        args[5] == AETHER_POSIX_AT_DESCRIPTOR ? input->offset : args[5];
    if (position > INT64_MAX)
        return AETHER_INVALID;
    int result = refresh(input);
    if (result != AETHER_OK)
        return result;
    size_t count = args[4] > AETHER_POSIX_TRANSFER_MAX
                       ? AETHER_POSIX_TRANSFER_MAX
                       : (size_t)args[4];
    if (position >= input->entry.size)
        count = 0;
    else if (count > input->entry.size - position)
        count = (size_t)(input->entry.size - position);
    if (count > INT64_MAX - position)
        return AETHER_LIMIT;
    size_t actual = 0;
    if (count != 0) {
        aether_handle_t memory;
        uint64_t offset = position;
        const struct posix_volume *volume = NULL;
        if (input->kind == POSIX_DESCRIPTION_MEMFD)
            memory = input->memfd->memory;
        else if ((volume = posix_vfs_volume_of(input->entry.data)) != NULL) {
            uint64_t base =
                (uintptr_t)input->entry.data - (uintptr_t)volume->data;
            if (base > volume->size || position > volume->size - base ||
                count > volume->size - base - position) {
                posix_vfs_release_volume(volume);
                return AETHER_INVALID;
            }
            memory = volume->memory;
            offset += base;
        } else {
            if ((inet && !posix_inet_ready(output->socket, true)) ||
                (!inet && output->pipe->writes != NULL &&
                 !output->pipe->shut_writes &&
                 !posix_pipe_writable(output->pipe->writes)))
                return AETHER_POSIX_WOULD_BLOCK;
            if (process->request->sendfile_memory == 0) {
                int64_t created =
                    aether_memory_create(AETHER_POSIX_TRANSFER_MAX,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
                if (created < 0)
                    return (int)created;
                process->request->sendfile_memory = (aether_handle_t)created;
            }
            memory = process->request->sendfile_memory;
            result =
                posix_file_bytes(input, position, memory, 0, count, &actual);
            if (result != AETHER_OK)
                return result;
            if (actual > count)
                return AETHER_INVALID;
            count = actual;
            offset = 0;
        }
        actual = 0;
        if (count != 0)
            result = inet ? posix_inet_send_memory(output->socket, memory,
                                                   offset, count, &actual)
                          : posix_pipe_send_memory(output->pipe, memory, offset,
                                                   count, &actual);
        if (volume != NULL)
            posix_vfs_release_volume(volume);
        if (result != AETHER_OK)
            return result == AETHER_BUSY ? AETHER_POSIX_WOULD_BLOCK : result;
        if (actual > count)
            return AETHER_INVALID;
    }
    position += actual;
    if (args[5] == AETHER_POSIX_AT_DESCRIPTOR)
        posix_advance(input, position);
    args[0] = actual;
    args[1] = position;
    return AETHER_OK;
}

static int read_data_request(struct posix_process *process,
                             struct aether_posix_control *control,
                             aether_handle_t memory,
                             const struct aether_completion *completion) {
    uint64_t *arguments = control->arguments;
    uint64_t count = arguments[2];
    struct posix_description *description;
    int result = described(process, arguments, AETHER_POSIX_READ, &description);
    if (result != AETHER_OK)
        return result;
    if (count > AETHER_POSIX_TRANSFER_MAX)
        return AETHER_INVALID;
    arguments[0] = 0;
    /* A descriptor that names a process has no bytes in it, before that process
     * ends or after: what a read of one would be is the end of the process, and
     * a readiness probe is what asks about that -- the read itself is a
     * mistake, and Linux answers EINVAL for it. */
    if (description->kind == POSIX_DESCRIPTION_PIDFD)
        return AETHER_INVALID;
    /* A mount context is read for its messages, and none are ever queued;
     * libmount reads until -1 and would spin on 0. */
    if (description->kind == POSIX_DESCRIPTION_MEMFD &&
        description->memfd->fs_context &&
        arguments[3] == AETHER_POSIX_AT_DESCRIPTOR)
        return AETHER_POSIX_NO_DATA;
    if ((description->entry.mode & 0170000U) == 0040000U)
        return AETHER_POSIX_IS_DIRECTORY;
    /* A position named for this call alone is one only a file or a disk has,
     * as it is for a seek: anything else is read where it is, and `pread` of
     * it is answered ESPIPE rather than read. */
    uint32_t type = description->entry.mode & 0170000U;
    if (arguments[3] != AETHER_POSIX_AT_DESCRIPTOR && type != 0100000U &&
        type != 0060000U)
        return AETHER_POSIX_ILLEGAL_SEEK;
    if (count == 0)
        return AETHER_OK;
    uint64_t device = description->entry.device;
    /* A device the server answers is one whose position it decides, and the
       read is told where the descriptor is rather than adding to it itself. */
    bool served = device != 0 && posix_nodes_self_served(device);
    bool events = device != 0 && posix_inputclient_owns(device);
    bool pseudoterminal = device != 0 && posix_pty_owns(device);
    bool block = device != 0 && posix_blockclient_owns(device);
    bool sound = device != 0 && posix_soundclient_owns(device);
    if (device != 0 && !served && !events && !pseudoterminal && !block &&
        !sound)
        return AETHER_POSIX_NO_DEVICE;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length < count)
        return AETHER_INVALID;
    /* A read of /dev/null answers with nothing and looks at nothing to say so,
     * so it needs no window either. */
    bool discarding = served && device == AETHER_DEVICE_NULL;
    bool mapped = (device != 0 && !block && !sound) ||
                  description->kind == POSIX_DESCRIPTION_MEMFD;
    size_t size = ((size_t)count + page_size - 1) & ~((size_t)page_size - 1);
    int64_t window = mapped ? (int64_t)process->request->file_window : 0;
    /* Deferred reads retain this request's capability and mapped destination.
     */
    if (mapped && !discarding && window == 0) {
        window = aether_map_any(0, memory, 0, size,
                                AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (window < 0)
            return (int)window;
        process->request->file_window = (uint64_t)window;
        process->request->file_window_size = size;
    }
    size_t actual = 0;
    uint64_t position = position_of(arguments, description);
    /* A file no volume describes -- one on a disk, as against one folded into
       the initramfs image -- has its bytes brought here instead of mapped. */
    if (device != 0) {
        if (sound)
            result = posix_soundclient_read(
                device, description->identifier, description->status, memory,
                completion->offset, (size_t)count, &actual);
        else if (served)
            result = posix_nodes_device_read(device, &position,
                                             (uint8_t *)(uintptr_t)window,
                                             (size_t)count, &actual);
        else if (events)
            /* An event device is read where it is, and what is read is not a
             * place in it: the events that have happened are kept by the server
             * and a position is how far into them this descriptor is. */
            result = posix_inputclient_read(
                device, (description->status & AETHER_POSIX_NONBLOCK) == 0,
                &description->input_position, (uint8_t *)(uintptr_t)window,
                (size_t)count, &actual);
        else if (pseudoterminal) {
            /* A pseudoterminal is read where it is, like an event device and
             * for the same reason: there is no place in a terminal that the
             * bytes came from. */
            /* The count is taken before the read and not after it: a write that
             * lands between the two is one the read itself sees, and one that
             * lands after it is one the count has moved for -- where a count
             * taken afterwards would be one a write had already moved, and the
             * request would wait for a change that had been and gone. */
            uint64_t generation = posix_pty_generation();
            result = posix_pty_read(description, (uint8_t *)(uintptr_t)window,
                                    (size_t)count, &actual);
            /* And what this request is waiting for is the pair, which the pass
             * that runs parked requests again has to know: a pair with a reader
             * already parked is not a reason to hold up a request that is
             * waiting for something else. */
            if (result == AETHER_BUSY) {
                process->request->file_terminal = true;
                process->request->file_terminal_generation = generation;
            }
        } else
            /* A block device is read where it is: the sectors the caller's
               range falls in are fetched from the driver that holds it, with
               the caller's memory object passed through when whole sectors
               are covered. */
            result = posix_blockclient_transfer(
                process->request->identifier, false, device, position, memory,
                completion->offset, (size_t)count, &actual);
    } else if (description->kind == POSIX_DESCRIPTION_MEMFD) {
        /* A memfd is a file whose bytes the server holds itself: there is no
         * filesystem to ask for them and no driver, so they are copied out of
         * the memory object the descriptor stands for, at the position the
         * descriptor is at. */
        result = posix_memfd_read(description, position,
                                  (uint8_t *)(uintptr_t)window, (size_t)count,
                                  &actual);
    } else {
        /* A file whose bytes are in an image this server holds -- an initramfs
         * entry, or a file in a tmpfs -- has them here already, and a read of
         * one is a copy out of where they lie. */
        if (description->filesystem == &posix_fsclient_filesystem &&
            posix_fsclient_read_cached(process->request->identifier,
                                       description->entry.identifier, position,
                                       memory, (size_t)count, &actual))
            result = AETHER_OK;
        else
            result = posix_file_bytes(description, position, memory, 0,
                                      (size_t)count, &actual);
    }
    /* The bytes of an answer that is still to come are written into this window
     * as it arrives, so a read that has to wait keeps it. */
    if (result == AETHER_BUSY && mapped && !discarding) {
        process->request->file_window = (uint64_t)window;
        process->request->file_window_size = size;
        return result;
    }
    int unmapped = !mapped || discarding
                       ? AETHER_OK
                       : aether_unmap(0, (uint64_t)window, size);
    process->request->file_window = 0;
    process->request->file_window_size = 0;
    /* An event device is the one read that leaves the descriptor where it was:
     * there is no place in it that the events were taken from, and a position
     * that grew by what was read would be a length of a file that has none. */
    if (result == AETHER_OK && !events && !pseudoterminal &&
        arguments[3] == AETHER_POSIX_AT_DESCRIPTOR)
        posix_advance(description,
                      served ? position : description->offset + actual);
    if (unmapped != AETHER_OK)
        return unmapped;
    if (result != AETHER_OK)
        return result;
    arguments[0] = actual;
    return AETHER_OK;
}

/* A device's own request, answered by the server out of what it knows about the
 * device. */
static int ioctl_request(struct posix_process *process,
                         struct aether_posix_control *control,
                         aether_handle_t memory,
                         const struct aether_completion *completion) {
    uint64_t *arguments = control->arguments;
    uint64_t count = arguments[2];
    uint64_t request = arguments[3];
    /* A pass that follows one which had to wait starts by letting go of the
       window that pass left mapped. */
    posix_files_release_window(process->request);
    struct posix_description *description;
    int result = described(process, arguments, 0, &description);
    if (result != AETHER_OK)
        return result;
    /* A request with no room is a request with nowhere to put its answer. */
    if (count > AETHER_POSIX_TRANSFER_MAX)
        return AETHER_INVALID;
    arguments[0] = 0;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length < count)
        return AETHER_INVALID;
    size_t size =
        count == 0 ? page_size
                   : ((size_t)count + page_size - 1) & ~((size_t)page_size - 1);
    int64_t window = aether_map_any(0, memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    size_t actual = 0;
    uint64_t device = description->entry.device;
    if ((request == 0x8901U || request == 0x8903U) &&
        count == sizeof(int32_t)) {
        result = posix_async_owner(process, description, request == 0x8901U,
                                   (int32_t *)(uintptr_t)window);
        actual = sizeof(int32_t);
    } else if (request == 0x8914U && description->socket &&
               !posix_capable(process, AETHER_POSIX_CAP_NET_ADMIN))
        result = AETHER_POSIX_PERMISSION;
    else if (description->socket != NULL && description->socket->inet != NULL)
        result =
            posix_inet_ioctl(description->socket, request,
                             (void *)(uintptr_t)window, (size_t)count, &actual);
    else if (request == 0x541bU && count == sizeof(int32_t) &&
             (description->pipe != NULL || description->socket != NULL)) {
        result = posix_pipe_pending(description, (int32_t *)(uintptr_t)window);
        actual = sizeof(int32_t);
    } else if (request == 0x541bU && count == sizeof(int32_t) &&
               (description->entry.mode & 0170000U) == 0100000U) {
        uint64_t pending = description->offset < description->entry.size
                               ? description->entry.size - description->offset
                               : 0;
        *(int32_t *)(uintptr_t)window =
            pending > INT32_MAX ? INT32_MAX : (int32_t)pending;
        result = AETHER_OK;
        actual = sizeof(int32_t);
    } else if (posix_soundclient_owns(device))
        result = posix_soundclient_ioctl(
            device, description->identifier, description->status, request,
            (void *)(uintptr_t)window, (size_t)count, memory, &actual);
    else if (posix_inputclient_owns(device)) {
        if (request == AETHER_INPUT_IOCTL_REVOKE) {
            const int32_t *argument = (const int32_t *)(uintptr_t)window;
            if (count != sizeof(*argument) || *argument != 0)
                result = AETHER_INVALID;
            else {
                description->input_revoked = true;
                result = AETHER_OK;
            }
        } else
            result = posix_inputclient_ioctl(device, request,
                                             (uint8_t *)(uintptr_t)window,
                                             (size_t)count, &actual);
    } else if (posix_pty_owns(device))
        /* A pseudoterminal's own requests: its number, its lock, and the
         * terminal attributes a program reaches through `tcgetattr` rather than
         * through `ioctl`. */
        result =
            posix_pty_ioctl(description, request, (uint8_t *)(uintptr_t)window,
                            (size_t)count, &actual);
    else
        /* A descriptor that is not a device the server answers has no requests
         * of its own: its requests belong to a driver, and the C library hands
         * them to that driver without asking here. */
        result = AETHER_POSIX_NOT_TERMINAL;
    int unmapped = aether_unmap(0, (uint64_t)window, size);
    if (unmapped != AETHER_OK)
        return unmapped;
    if (result != AETHER_OK)
        return result;
    arguments[0] = actual;
    return AETHER_OK;
}

/* Whether a call on a device the server answers would return now. */
bool posix_files_device_ready(struct posix_process *process,
                              uint64_t descriptor, uint32_t direction,
                              int *ready, int *hangup) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return false;
    *hangup = 0;
    const struct posix_description *description =
        process->descriptors[descriptor].description;
    /* A memfd is always ready, as a file is on Linux; so is a dma-buf, whose
     * fences are never pending here. */
    if (description != NULL && description->kind == POSIX_DESCRIPTION_MEMFD) {
        *ready = 1;
        return true;
    }
    if (description == NULL || !description->file)
        return false;
    /* A descriptor that names a process is ready in one direction and only when
     * that process is gone. */
    if (description->kind == POSIX_DESCRIPTION_PIDFD) {
        if (direction != 0) {
            *ready = 0;
            return true;
        }
        struct posix_process *watched = posix_find(description->pidfd);
        *ready = watched == NULL || watched->state == AETHER_POSIX_ZOMBIE;
        return true;
    }
    uint64_t device = description->entry.device;
    if (posix_soundclient_owns(device)) {
        int result = posix_soundclient_ready(device, description->identifier,
                                             direction, ready);
        *hangup = result != AETHER_OK;
        return true;
    }
    if (description->input_revoked) {
        *ready = 0;
        *hangup = 1;
        return true;
    }
    /* An event node is a device a driver serves, and whether it has anything to
     * hand over is the driver's answer to give and not this server's -- so it
     * is asked on the program's behalf and the answer is what the last question
     * found. */
    if (posix_inputclient_owns(device)) {
        if (direction != 0) {
            /* An event node is read and never written: there is no byte a
             * program can put into a keyboard. */
            *ready = 1;
            return true;
        }
        int waiting = 0;
        (void)posix_inputclient_ready(device, description->input_position,
                                      &waiting);
        *ready = waiting;
        return true;
    }
    /* A pseudoterminal is asked about rather than guessed at, and it is the one
     * device here whose answer can be "at an end": a read of an end whose peer
     * has gone returns nothing and goes on returning nothing, and a program
     * waiting for a terminal's shell to exit is waiting for exactly that. */
    if (posix_pty_owns(device))
        return posix_pty_ready(process->descriptors[descriptor].description,
                               direction, ready, hangup);
    if (device == 0 || !posix_nodes_self_served(device))
        return false;
    if (direction != 0 || device != AETHER_DEVICE_KMSG) {
        *ready = 1;
        return true;
    }
    int64_t pending = aether_get_kernel_info(AETHER_INFO_KMSG_PENDING,
                                             description->offset, NULL, 0);
    /* A log that cannot be asked is a log with nothing to hand over. */
    *ready = pending > 0 ? 1 : 0;
    return true;
}

static int write_data_request(struct posix_process *process,
                              struct aether_posix_control *control,
                              aether_handle_t memory,
                              const struct aether_completion *completion) {
    uint64_t *arguments = control->arguments;
    uint64_t count = arguments[2];
    struct posix_description *description;
    int result =
        described(process, arguments, AETHER_POSIX_WRITE, &description);
    if (result != AETHER_OK)
        return result;
    if (count > AETHER_POSIX_TRANSFER_MAX)
        return AETHER_INVALID;
    /* The number is kept because the slot it came in is about to hold the
     * answer: a write reports how much it wrote where the caller said which
     * descriptor to write to, and anything later in this call that wants to
     * name the descriptor again -- telling the watchers which name changed --
     * has to have kept it. */
    uint32_t number = (uint32_t)arguments[0];
    arguments[0] = 0;
    if (count == 0)
        return AETHER_OK;
    uint64_t device = description->entry.device;
    /* A device the server answers keeps whatever position it keeps, and a write
     * to one does not move it: what was written to the log was written to the
     * log, and where the next line goes is not a place in the file the
     * descriptor is at. */
    bool served = device != 0 && posix_nodes_self_served(device);
    bool sound = device != 0 && posix_soundclient_owns(device);
    bool pseudoterminal = device != 0 && posix_pty_owns(device);
    bool block = device != 0 && posix_blockclient_owns(device);
    if (device != 0 && !served && !pseudoterminal && !block && !sound)
        return AETHER_POSIX_NO_DEVICE;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length < count)
        return AETHER_INVALID;
    /* A write to a device the server answers itself -- other than the log,
     * which is the one that keeps what it is given -- is a write to something
     * that keeps nothing: the handler reports the bytes as taken and never
     * looks at them. */
    bool discarding = served && device != AETHER_DEVICE_KMSG &&
                      device != AETHER_DEVICE_CONSOLE;
    bool filesystem =
        device == 0 && description->kind != POSIX_DESCRIPTION_MEMFD;
    size_t size = ((size_t)count + page_size - 1) & ~((size_t)page_size - 1);
    int64_t window = 0;
    bool mapped = !discarding && !filesystem && !block && !sound;
    if (mapped) {
        window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
        if (window < 0)
            return (int)window;
    }
    const uint8_t *bytes = (const uint8_t *)(uintptr_t)window;
    bool moving = arguments[3] == AETHER_POSIX_AT_DESCRIPTOR;
    uint64_t offset = position_of(arguments, description);
    /* Appending is a property of the descriptor, so it decides where a write
     * that follows the descriptor lands -- and not where one that names its own
     * position does. */
    if (moving && (description->status & AETHER_POSIX_APPEND) != 0)
        offset = description->entry.size;
    size_t actual = 0;
    if (device != 0) {
        if (sound)
            result = posix_soundclient_write(
                device, description->identifier, description->status, memory,
                completion->offset, (size_t)count, &actual);
        else if (served)
            result =
                posix_nodes_device_write(device, bytes, (size_t)count, &actual);
        else if (pseudoterminal)
            /* What a program prints, which is the other direction through the
             * same pair. */
            result =
                posix_pty_write(description, bytes, (size_t)count, &actual);
        else
            /* The driver owns the sectors, so the bytes go there rather than
               anywhere this server can reach. Whole sectors can be sent from
               the caller's memory object without mapping it here. */
            result = posix_blockclient_transfer(
                process->request->identifier, true, device, offset, memory,
                completion->offset, (size_t)count, &actual);
    } else if (description->kind == POSIX_DESCRIPTION_MEMFD) {
        /* The same as a read in the other direction, and the one place a write
         * does something a file on a disk cannot: a write past the end of a
         * memfd may have to make it longer, which is a new memory object and is
         * refused if the old one could have been mapped. */
        result = posix_memfd_write(description, offset, bytes, (size_t)count,
                                   &actual);
    } else {
        void *context;
        const struct posix_filesystem *driver =
            posix_vfs_owner(description->entry.identifier, &context);
        if (driver == NULL || driver->write == NULL)
            result = AETHER_POSIX_READ_ONLY;
        else
            result =
                driver->write(context, process, description->entry.identifier,
                              offset, memory, 0, (size_t)count, &actual);
    }
    int unmapped =
        !mapped ? AETHER_OK : aether_unmap(0, (uint64_t)window, size);
    /* A filesystem that runs out of room mid-write still wrote what fit, and
     * saying so is what lets the caller report a short write rather than losing
     * the bytes. */
    if (result != AETHER_OK && actual == 0)
        return unmapped != AETHER_OK ? unmapped : result;
    int synced = AETHER_OK;
    if (filesystem && actual != 0 &&
        (description->status & (AETHER_POSIX_DSYNC | AETHER_POSIX_SYNC)) != 0) {
        /* Both modes use the filesystem's full flush. A parked request
         * replays the filesystem's write and flush results in order. */
        synced = flush_inode(description->entry.identifier);
        if (synced == AETHER_BUSY)
            return synced;
    }
    result = refresh(description);
    if (result == AETHER_BUSY)
        return result;
    if (actual != 0 && description->filesystem == &posix_fsclient_filesystem) {
        result = posix_pager_written(description->entry.identifier, offset,
                                     memory, actual);
        if (result != AETHER_OK)
            return result;
    }
    if (moving && !served)
        posix_advance(description, offset + actual);
    if (unmapped != AETHER_OK)
        return unmapped;
    /* A file whose bytes changed, told to whoever is watching the name it has
     * -- which is asked of the descriptor rather than carried here, because
     * what a descriptor was opened by is the file layer's business and a write
     * has no path of its own. */
    if (actual != 0) {
        char named[AETHER_POSIX_PATH_MAX];
        if (posix_files_descriptor_path(process, number, named,
                                        sizeof(named)) == AETHER_OK)
            posix_inotify_notify(named, false, AETHER_POSIX_IN_MODIFY,
                                 AETHER_POSIX_IN_MODIFY);
    }
    arguments[0] = actual;
    return synced;
}

static int getcwd_request(struct posix_process *process,
                          struct aether_posix_control *control,
                          aether_handle_t memory,
                          const struct aether_completion *completion) {
    /* The name in the server's tree with the top of this process's filesystem
     * taken off, because that is the path the program knows the directory by:
     * standing at the top is "/", and a process held to nothing -- whose root
     * is the tree's own "/" -- has nothing taken off it at all. */
    const char *view = process->cwd;
    size_t root_length = strlen(process->root);
    if (root_length > 1 && memcmp(view, process->root, root_length) == 0 &&
        (view[root_length] == 0 || view[root_length] == '/'))
        view += root_length;
    if (view[0] == 0)
        view = "/";
    size_t length = strlen(view) + 1;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length == 0 ||
        completion->length > AETHER_POSIX_PATH_MAX)
        return AETHER_INVALID;
    if (length > completion->length)
        return AETHER_LIMIT;
    uint64_t size =
        (completion->length + page_size - 1) & ~((uint64_t)page_size - 1);
    int64_t window = aether_map_any(0, memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    memcpy((void *)(uintptr_t)window, view, length);
    int result = aether_unmap(0, (uint64_t)window, size);
    if (result == AETHER_OK)
        control->arguments[0] = length;
    return result;
}

/* The path a descriptor was opened by, which the server records when the
 * descriptor is made and the caller has no other way to ask for. */
static int descriptor_path_request(struct posix_process *process,
                                   struct aether_posix_control *control,
                                   aether_handle_t memory,
                                   const struct aether_completion *completion) {
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length == 0 ||
        completion->length > AETHER_POSIX_PATH_MAX)
        return AETHER_INVALID;
    char path[AETHER_POSIX_PATH_MAX];
    int result = posix_files_descriptor_path(
        process, (uint32_t)control->arguments[0], path, sizeof(path));
    if (result != AETHER_OK)
        return result;
    size_t length = strlen(path) + 1;
    if (length > completion->length)
        return AETHER_LIMIT;
    uint64_t size =
        (completion->length + page_size - 1) & ~((uint64_t)page_size - 1);
    int64_t window = aether_map_any(0, memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    memcpy((void *)(uintptr_t)window, path, length);
    result = aether_unmap(0, (uint64_t)window, size);
    if (result == AETHER_OK)
        control->arguments[0] = length;
    return result;
}

static void statfs_reply(struct aether_posix_control *control,
                         const struct posix_filesystem_space *space,
                         uint32_t type) {
    uint64_t reserved = space->reserved_blocks > space->free_blocks
                            ? space->free_blocks
                            : space->reserved_blocks;
    control->arguments[0] = space->block_size;
    control->arguments[1] = space->blocks;
    control->arguments[2] = space->free_blocks;
    control->arguments[3] = space->free_blocks - reserved;
    control->arguments[4] = space->inodes;
    control->arguments[5] = space->free_inodes;
    control->flags = type;
}

static int descriptor_statfs(struct posix_process *process,
                             struct aether_posix_control *control) {
    uint64_t fd = control->arguments[0];
    if (fd >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    const struct posix_description *description =
        process->descriptors[fd].description;
    if (description == NULL)
        return AETHER_BAD_HANDLE;

    struct posix_filesystem_space space = {.block_size = page_size};
    uint32_t type;
    int result = AETHER_OK;
    switch (description->kind) {
    case POSIX_DESCRIPTION_PIDFD:
    case POSIX_DESCRIPTION_SYNC:
    case POSIX_DESCRIPTION_EVENTFD:
        type = 0x09041934U; /* ANON_INODE_FS_MAGIC */
        break;
    case POSIX_DESCRIPTION_PIPE:
        type = 0x50495045U; /* PIPEFS_MAGIC */
        break;
    case POSIX_DESCRIPTION_SOCKET:
        type = 0x534f434bU; /* SOCKFS_MAGIC */
        break;
    case POSIX_DESCRIPTION_MEMFD:
        type = 0x01021994U; /* TMPFS_MAGIC */
        break;
    default:
        if (description->filesystem_hold != NULL) {
            result = posix_vfs_mount_space(description->filesystem_hold, &space,
                                           &type);
        } else {
            char path[AETHER_POSIX_PATH_MAX];
            result = named_path(description, path, sizeof(path));
            if (result == AETHER_OK)
                result = posix_vfs_space(path, &space, &type);
        }
        break;
    }
    if (result == AETHER_OK)
        statfs_reply(control, &space, type);
    return result;
}

/* Read and write notification generations. */
int posix_files_stamp(struct posix_process *process,
                      struct aether_posix_control *control) {
    uint64_t descriptor = control->arguments[0];
    control->arguments[0] = 0;
    control->arguments[1] = 0;
    if (descriptor >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[descriptor].description == NULL)
        return AETHER_BAD_HANDLE;
    uint64_t identifier =
        process->descriptors[descriptor].description->entry.identifier;
    if (posix_procfs_mount_table(identifier))
        control->arguments[0] = posix_vfs_mount_generation();
    else
        posix_pipe_stamp(process, descriptor, &control->arguments[0],
                         &control->arguments[1]);
    return AETHER_OK;
}

/* Reading what a symbolic link points at. */
static int readlink_request(struct posix_process *process,
                            struct aether_posix_control *control,
                            aether_handle_t memory,
                            const struct aether_completion *completion) {
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length < 2 ||
        completion->length > 2 * (uint64_t)AETHER_POSIX_PATH_MAX)
        return AETHER_INVALID;
    size_t size =
        ((size_t)completion->length + page_size - 1) & ~((size_t)page_size - 1);
    int64_t window = aether_map_any(0, memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    char *region = (void *)(uintptr_t)window;
    size_t limit = (size_t)completion->length;
    size_t used = strnlen(region, limit);
    /* What is left after the path is the room it has for the target, and a
     * caller that left none is asking for an answer it cannot be given. */
    size_t room = used < limit ? limit - (used + 1) : 0;
    char path[AETHER_POSIX_PATH_MAX];
    if (used == limit || room == 0) {
        (void)aether_unmap(0, (uint64_t)window, size);
        return AETHER_INVALID;
    }
    memcpy(path, region, used + 1);
    char *target = region + used + 1;
    char directory[AETHER_POSIX_PATH_MAX];
    const char *base = process->cwd;
    uint64_t relative = control->arguments[1];
    int result = AETHER_OK;
    if (relative != 0 && path[0] != '/') {
        result = directory_path(process, relative - 1, directory);
        base = directory;
    }
    struct aether_archive_entry entry;
    char canonical[AETHER_POSIX_PATH_MAX];
    if (result == AETHER_OK)
        result =
            resolve_path(process, path, base, false, &entry, NULL, canonical);
    if (result == AETHER_OK) {
        /* Everything that is not a link answers the same way: it has nothing to
         * point at, and a name that is not a link is not what was asked about.
         */
        if ((entry.mode & 0170000U) != 0120000U) {
            result = AETHER_INVALID;
        } else {
            char store[AETHER_POSIX_PATH_MAX];
            result = link_target(process, &entry, store, sizeof(store));
            if (result == AETHER_OK) {
                size_t length = strnlen(store, sizeof(store));
                if (length > room)
                    length = room;
                memcpy(target, store, length);
                control->arguments[0] = length;
            }
        }
    }
    int unmapped = aether_unmap(0, (uint64_t)window, size);
    return unmapped == AETHER_OK ? result : unmapped;
}

/* Watching a name: the instance comes from the descriptor the request named,
 * and the name comes from the request the way every other name does. */
static int watch_request(struct posix_process *process,
                         struct aether_posix_control *control,
                         aether_handle_t memory,
                         const struct aether_completion *completion) {
    uint64_t *arguments = control->arguments;
    if (arguments[1] > UINT32_MAX || arguments[2] != 0 || arguments[3] != 0 ||
        arguments[4] != 0 || arguments[5] != 0)
        return AETHER_INVALID;
    struct posix_inotify *instance =
        posix_inotify_instance(process, arguments[0]);
    if (instance == NULL)
        return AETHER_BAD_HANDLE;
    uint32_t mask = (uint32_t)arguments[1];
    char path[AETHER_POSIX_PATH_MAX], canonical[AETHER_POSIX_PATH_MAX];
    int result = path_snapshot(memory, completion, path);
    if (result != AETHER_OK) {
        posix_inotify_release(instance);
        return result;
    }
    struct aether_archive_entry entry;
    bool follow = (mask & AETHER_POSIX_IN_DONT_FOLLOW) == 0;
    result = resolve_path(process, path, process->cwd, follow, &entry, NULL,
                          canonical);
    if (result != AETHER_OK) {
        posix_inotify_release(instance);
        return result;
    }
    /* A watch is a way of reading a name one change at a time, so it needs what
     * reading it needs. */
    if (!posix_credential_access(process, &entry, POSIX_ACCESS_READ)) {
        posix_inotify_release(instance);
        return AETHER_POSIX_ACCESS;
    }
    /* IN_ONLYDIR is the caller saying it would rather be told no than be handed
     * a watch on the wrong kind of thing; a name that is not a directory is
     * refused rather than watched anyway. */
    if ((mask & AETHER_POSIX_IN_ONLYDIR) != 0 &&
        (entry.mode & 0170000U) != 0040000U) {
        posix_inotify_release(instance);
        return AETHER_POSIX_NOT_DIRECTORY;
    }
    uint32_t number = 0;
    result = posix_inotify_watch(instance, canonical, mask, &number);
    if (result == AETHER_OK)
        arguments[0] = number;
    posix_inotify_release(instance);
    return result;
}

/* Make a name that points somewhere else. */
static int symlink_request(const struct posix_process *process,
                           const char *target, const char *path,
                           uint64_t relative) {
    size_t length = strnlen(target, AETHER_POSIX_PATH_MAX);
    if (length == 0)
        return AETHER_INVALID;
    if (length == AETHER_POSIX_PATH_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;
    char directory[AETHER_POSIX_PATH_MAX];
    const char *base = process->cwd;
    if (relative != 0 && path[0] != '/') {
        int result = directory_path(process, (uint32_t)relative - 1, directory);
        if (result != AETHER_OK)
            return result;
        base = directory;
    }
    char canonical[AETHER_POSIX_PATH_MAX];
    struct aether_archive_entry entry;
    struct aether_archive_entry holder;
    /* The name the link is to have is what is being resolved, and it must not
     * be there: a name already in use is a name already in use, whatever kind
     * of thing answers to it, and making a link is not replacing one. */
    int result =
        resolve_path(process, path, base, false, &entry, &holder, canonical);
    if (result != AETHER_NOT_FOUND)
        return result == AETHER_OK ? AETHER_EXISTS : result;
    if (canonical[0] == 0)
        return AETHER_NOT_FOUND;
    if (!posix_credential_access(process, &holder, POSIX_ACCESS_WRITE))
        return AETHER_POSIX_ACCESS;
    if (posix_vfs_mounted(canonical))
        return AETHER_POSIX_PERMISSION;
    result = posix_vfs_symlink(canonical, target,
                               posix_credential_owner(process), &entry);
    if (result == AETHER_OK)
        posix_inotify_notify(canonical, false, 0, AETHER_POSIX_IN_CREATE);
    return result;
}

/* A second name for a file that already has one. */
static int link_request(const struct posix_process *process, const char *source,
                        const char *path, uint64_t relative_source,
                        uint64_t relative_path) {
    char base_source[AETHER_POSIX_PATH_MAX];
    char base_path[AETHER_POSIX_PATH_MAX];
    const char *source_base = process->cwd;
    const char *path_base = process->cwd;
    int result = AETHER_OK;
    if (relative_source != 0 && source[0] != '/') {
        result =
            directory_path(process, (uint32_t)relative_source - 1, base_source);
        if (result != AETHER_OK)
            return result;
        source_base = base_source;
    }
    if (relative_path != 0 && path[0] != '/') {
        result =
            directory_path(process, (uint32_t)relative_path - 1, base_path);
        if (result != AETHER_OK)
            return result;
        path_base = base_path;
    }
    char canonical_source[AETHER_POSIX_PATH_MAX];
    char canonical_path[AETHER_POSIX_PATH_MAX];
    struct aether_archive_entry entry;
    result = resolve_path(process, source, source_base, false, &entry, NULL,
                          canonical_source);
    if (result != AETHER_OK)
        return result;
    /* A directory is not a file that can have two names: the tree above it
     * would have two parents. */
    if ((entry.mode & 0170000U) == 0040000U)
        return AETHER_POSIX_PERMISSION;
    struct aether_archive_entry destination;
    struct aether_archive_entry holder;
    result = resolve_path(process, path, path_base, false, &destination,
                          &holder, canonical_path);
    if (result != AETHER_NOT_FOUND)
        return result == AETHER_OK ? AETHER_EXISTS : result;
    if (canonical_path[0] == 0)
        return AETHER_NOT_FOUND;
    if (!posix_credential_access(process, &holder, POSIX_ACCESS_WRITE))
        return AETHER_POSIX_ACCESS;
    /* The two names have to be in one filesystem. */
    void *source_context;
    void *path_context;
    const struct posix_filesystem *source_driver =
        posix_vfs_driver(canonical_source, &source_context);
    const struct posix_filesystem *path_driver =
        posix_vfs_driver(canonical_path, &path_context);
    if (source_driver == NULL)
        return AETHER_NOT_FOUND;
    if (path_driver != source_driver || path_context != source_context)
        return AETHER_POSIX_CROSS_DEVICE;
    /* The name may not be where something is mounted, for the reason a rename
     * may not: what is mounted is not an entry of the filesystem below it, and
     * a name made there would bury the mount where nothing could reach it. */
    if (posix_vfs_mounted(canonical_path))
        return AETHER_POSIX_PERMISSION;
    result = posix_vfs_link(canonical_source, canonical_path, &entry);
    if (result == AETHER_OK)
        posix_inotify_notify(canonical_path, false, 0, AETHER_POSIX_IN_CREATE);
    return result;
}

/* Give an entry the name it is to have instead of the one it has. */
static int rename_request(const struct posix_process *process, const char *from,
                          const char *to, uint64_t relative_from,
                          uint64_t relative_to) {
    char base_from[AETHER_POSIX_PATH_MAX];
    char base_to[AETHER_POSIX_PATH_MAX];
    const char *from_base = process->cwd;
    const char *to_base = process->cwd;
    int result = AETHER_OK;
    if (relative_from != 0 && from[0] != '/') {
        result =
            directory_path(process, (uint32_t)relative_from - 1, base_from);
        if (result != AETHER_OK)
            return result;
        from_base = base_from;
    }
    if (relative_to != 0 && to[0] != '/') {
        result = directory_path(process, (uint32_t)relative_to - 1, base_to);
        if (result != AETHER_OK)
            return result;
        to_base = base_to;
    }
    char canonical_from[AETHER_POSIX_PATH_MAX];
    char canonical_to[AETHER_POSIX_PATH_MAX];
    struct aether_archive_entry entry_from;
    struct aether_archive_entry entry_to;
    struct aether_archive_entry holder_from;
    struct aether_archive_entry holder_to;
    result = resolve_path(process, from, from_base, false, &entry_from,
                          &holder_from, canonical_from);
    if (result != AETHER_OK)
        return result;
    /* A name that is not there yet is not a failure: the destination directory
     * simply does not hold it, which is the ordinary case. */
    result = resolve_path(process, to, to_base, false, &entry_to, &holder_to,
                          canonical_to);
    if (result != AETHER_OK && result != AETHER_NOT_FOUND)
        return result;
    if (result == AETHER_NOT_FOUND && canonical_to[0] == 0)
        return AETHER_NOT_FOUND;
    /* A rename takes a name out of one directory and puts it in another, so it
     * is two permissions and not one: the directory it is leaving, and the
     * directory it is arriving in. */
    if (!posix_credential_access(process, &holder_from, POSIX_ACCESS_WRITE) ||
        !posix_credential_access(process, &holder_to, POSIX_ACCESS_WRITE))
        return AETHER_POSIX_ACCESS;
    if (!posix_credential_sticky(process, &holder_from, &entry_from))
        return AETHER_POSIX_PERMISSION;
    /* Landing on a name that is already there is removing it, so a sticky
     * destination directory asks the same question of it that an unlink does --
     * and the answer being no is what stops a rename from being the way around
     * that rule. */
    if (result == AETHER_OK &&
        !posix_credential_sticky(process, &holder_to, &entry_to))
        return AETHER_POSIX_PERMISSION;
    /* The two ends have to be in the same filesystem. */
    void *from_context;
    void *to_context;
    const struct posix_filesystem *from_driver =
        posix_vfs_driver(canonical_from, &from_context);
    const struct posix_filesystem *to_driver =
        posix_vfs_driver(canonical_to, &to_context);
    if (from_driver == NULL)
        return AETHER_NOT_FOUND;
    if (to_driver != from_driver || to_context != from_context)
        return AETHER_POSIX_CROSS_DEVICE;
    /* Neither name may be where something is mounted. */
    if (posix_vfs_mounted(canonical_from) || posix_vfs_mounted(canonical_to))
        return AETHER_POSIX_PERMISSION;
    /* A directory may not be moved inside itself: everything below it would
     * travel with it and the tree would have no way back to the root. */
    size_t prefix = strlen(canonical_from);
    if (strlen(canonical_to) > prefix &&
        memcmp(canonical_from, canonical_to, prefix) == 0 &&
        canonical_to[prefix] == '/')
        return AETHER_INVALID;
    bool directory = (entry_from.mode & 0170000U) == 0040000U;
    result = posix_vfs_rename(canonical_from, canonical_to);
    if (result == AETHER_OK) {
        /* Two names changed, and each is said where the thing watching it is
         * looking: a supervisor watching the directory it is filling hears that
         * a name went and that a name arrived, which is the pair it needs to
         * know a program published a file rather than wrote one. */
        posix_inotify_notify(canonical_from, directory, 0,
                             AETHER_POSIX_IN_MOVED_FROM);
        posix_inotify_notify(canonical_to, directory, 0,
                             AETHER_POSIX_IN_MOVED_TO);
    }
    return result;
}

/* The two calls that name a second path. */
static int pair_request(struct posix_process *process,
                        struct aether_posix_control *control,
                        aether_handle_t memory,
                        const struct aether_completion *completion) {
    uint64_t *arguments = control->arguments;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length < 2 ||
        completion->length > 2 * AETHER_POSIX_PATH_MAX)
        return AETHER_INVALID;
    uint64_t size =
        (completion->length + page_size - 1) & ~((uint64_t)page_size - 1);
    int64_t window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (window < 0)
        return (int)window;
    const char *text = (const char *)(uintptr_t)window;
    size_t length = (size_t)completion->length;
    size_t ends[2];
    size_t cursor = 0;
    bool terminated = true;
    for (size_t index = 0; index < 2 && terminated; ++index) {
        while (cursor < length && text[cursor] != 0)
            ++cursor;
        terminated = cursor < length;
        ends[index] = cursor;
        ++cursor;
    }
    /* Each string ends before the request does and the last one ends exactly
     * where the request does: anything else is not two strings, and reading it
     * as though it were would be reading past what the caller said it sent. */
    int result = AETHER_INVALID;
    if (terminated && ends[1] + 1 == length) {
        const char *first = text;
        const char *second = text + ends[0] + 1;
        if (control->operation == AETHER_POSIX_SYMLINK)
            result = symlink_request(process, first, second, arguments[1]);
        else if (control->operation == AETHER_POSIX_LINK)
            result = link_request(process, first, second, arguments[0],
                                  arguments[1]);
        else
            result = rename_request(process, first, second, arguments[0],
                                    arguments[1]);
    }
    int unmapped = aether_unmap(0, (uint64_t)window, size);
    return unmapped != AETHER_OK ? unmapped : result;
}

uint64_t posix_file_request_order(struct posix_process *process,
                                  const struct aether_posix_control *control) {
    switch (control->operation) {
    case AETHER_POSIX_FD_READ:
    case AETHER_POSIX_FD_READ_DATA:
    case AETHER_POSIX_FD_WRITE_DATA:
    case AETHER_POSIX_SENDFILE:
    case AETHER_POSIX_FD_DATA:
    case AETHER_POSIX_FD_SEEK:
    case AETHER_POSIX_MAP_FILE_SYNC:
    case AETHER_POSIX_READ_DIRECTORY:
    case AETHER_POSIX_FTRUNCATE:
    case AETHER_POSIX_FSYNC:
        break;
    default:
        return 0;
    }
    uint64_t descriptor = control->arguments[0];
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return 0;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    return description != NULL &&
                   description->filesystem == &posix_fsclient_filesystem
               ? description->entry.identifier
               : 0;
}

int posix_file_request(struct posix_process *process,
                       struct aether_posix_control *control,
                       aether_handle_t memory,
                       const struct aether_completion *completion) {
    uint64_t *arguments = control->arguments;
    if (control->operation == AETHER_POSIX_FD_READAHEAD) {
        if (arguments[0] >= AETHER_POSIX_FD_LIMIT)
            return AETHER_BAD_HANDLE;
        struct posix_description *description =
            process->descriptors[arguments[0]].description;
        if (description == NULL || description->identifier != arguments[1] ||
            (description->status & AETHER_POSIX_READ) == 0)
            return AETHER_BAD_HANDLE;
        if (!description->file ||
            (description->entry.mode & 0170000U) != 0100000U)
            return AETHER_INVALID;
        return posix_pager_readahead(description, arguments[3], arguments[2]);
    }

    /* Most of what is below may have to wait on the filesystem, and what waits
     * is the request as a whole: the answers it has collected so far are tied
     * to this one, so that running it again after a wait picks up rather than
     * starting over. */
    /* And one of these waits differently from the rest. */
    bool loading = control->operation == AETHER_POSIX_EXEC ||
                   control->operation == AETHER_POSIX_SPAWN ||
                   control->operation == AETHER_POSIX_SPAWN_IMAGE;
    int begun = posix_file_request_is_local(process, control)
                    ? AETHER_OK
                    : posix_fsclient_begin_file(
                          process->request->identifier,
                          posix_file_request_order(process, control), loading);
    if (begun != AETHER_OK)
        return begun;
    if (control->operation == AETHER_POSIX_SEND_MESSAGE)
        return posix_pipe_send_message(process, control, memory, completion,
                                       page_size);
    if (control->operation == AETHER_POSIX_SENDFILE)
        return sendfile_request(process, control);
    if (control->operation == AETHER_POSIX_FD_SEEK) {
        if (arguments[0] > UINT32_MAX || arguments[2] > UINT32_MAX)
            return AETHER_INVALID;
        int64_t offset =
            posix_seek(process, (uint32_t)arguments[0], (int64_t)arguments[1],
                       (uint32_t)arguments[2]);
        arguments[0] = offset < 0 ? 0 : (uint64_t)offset;
        return offset < 0 ? (int)offset : AETHER_OK;
    }
    if (control->operation == AETHER_POSIX_MAP_FILE_SYNC)
        return posix_pager_sync(
            process, (uint32_t)arguments[AETHER_POSIX_MAP_FILE_SYNC_DESCRIPTOR],
            arguments[AETHER_POSIX_MAP_FILE_SYNC_OFFSET],
            arguments[AETHER_POSIX_MAP_FILE_SYNC_LENGTH]);
    if (control->operation == AETHER_POSIX_RECORD_LOCK)
        return posix_record_lock(process, control);
    /* Starting a program is one of these too: its bytes may be a file on a
       filesystem, and fetching them can have to wait like any other read. */
    if (control->operation == AETHER_POSIX_SPAWN ||
        control->operation == AETHER_POSIX_SPAWN_IMAGE) {
        uint32_t pid = 0;
        int result =
            posix_spawn_image(process, memory, completion, control, &pid);
        arguments[0] = pid;
        return result;
    }
    if (control->operation == AETHER_POSIX_EXEC)
        return posix_exec_begin(process, memory, completion);
    if (control->operation == AETHER_POSIX_READ_DIRECTORY)
        return directory_request(process, control, memory, completion);
    if (control->operation == AETHER_POSIX_FCHDIR) {
        char directory[AETHER_POSIX_PATH_MAX];
        if (arguments[0] >= AETHER_POSIX_FD_LIMIT ||
            process->descriptors[arguments[0]].description == NULL ||
            process->descriptors[arguments[0]].description->identifier !=
                arguments[1])
            return AETHER_BAD_HANDLE;
        /* Entering a directory by the descriptor it was opened with is entering
         * it, and the bit that allows that is the same one the path-shaped
         * `chdir` asks for. */
        if (!posix_credential_access(
                process, &process->descriptors[arguments[0]].description->entry,
                POSIX_ACCESS_EXECUTE))
            return AETHER_POSIX_ACCESS;
        int result = directory_path(process, arguments[0], directory);
        if (result == AETHER_OK)
            memcpy(process->cwd, directory, strlen(directory) + 1);
        return result;
    }
    if (control->operation == AETHER_POSIX_GETCWD)
        return getcwd_request(process, control, memory, completion);
    if (control->operation == AETHER_POSIX_FD_PATH)
        return descriptor_path_request(process, control, memory, completion);
    if (control->operation == AETHER_POSIX_FD_STATFS)
        return descriptor_statfs(process, control);
    if (control->operation == AETHER_POSIX_READLINK)
        return readlink_request(process, control, memory, completion);
    if (control->operation == AETHER_POSIX_FD_READ_DATA)
        return read_data_request(process, control, memory, completion);
    if (control->operation == AETHER_POSIX_FD_WRITE_DATA)
        return write_data_request(process, control, memory, completion);
    if (control->operation == AETHER_POSIX_FD_IOCTL)
        return ioctl_request(process, control, memory, completion);
    if (control->operation == AETHER_POSIX_INOTIFY_ADD_WATCH)
        return watch_request(process, control, memory, completion);
    if (control->operation == AETHER_POSIX_SYMLINK ||
        control->operation == AETHER_POSIX_RENAME ||
        control->operation == AETHER_POSIX_LINK)
        return pair_request(process, control, memory, completion);
    if (control->operation == AETHER_POSIX_FD_READ) {
        uint64_t offset, count;
        if (arguments[0] < AETHER_POSIX_FD_LIMIT) {
            struct posix_description *description =
                process->descriptors[arguments[0]].description;
            if (description != NULL) {
                int refreshed = refresh(description);
                if (refreshed != AETHER_OK)
                    return refreshed;
            }
        }
        int result =
            posix_read_file(process, (uint32_t)arguments[0], arguments[2],
                            arguments[1], &offset, &count);
        if (result == AETHER_OK) {
            arguments[0] = offset;
            arguments[1] = count;
        }
        return result;
    }
    if (control->operation == AETHER_POSIX_FD_DATA) {
        if (arguments[2] > 1)
            return AETHER_INVALID;
        if (arguments[0] >= AETHER_POSIX_FD_LIMIT)
            return AETHER_BAD_HANDLE;
        struct posix_description *description =
            process->descriptors[arguments[0]].description;
        if (description == NULL || description->identifier != arguments[1])
            return AETHER_BAD_HANDLE;
        if (!description->file)
            return AETHER_NOT_SUPPORTED;
        int refreshed = refresh(description);
        if (refreshed != AETHER_OK)
            return refreshed;
        file_data(process->request, control, (uint32_t)arguments[0],
                  description);
        /* The mount the descriptor's file is in, as the path-shaped stat
         * reports it; a descriptor that was not reached by a path is in no
         * mount, and says so with zero. */
        control->flags = description->path != NULL
                             ? posix_vfs_stat_flags(description->path)
                             : 0;
        return AETHER_OK;
    }
    if (control->operation == AETHER_POSIX_FTRUNCATE) {
        if (arguments[0] >= AETHER_POSIX_FD_LIMIT)
            return AETHER_BAD_HANDLE;
        struct posix_description *description =
            process->descriptors[arguments[0]].description;
        if (description == NULL)
            return AETHER_BAD_HANDLE;
        if ((description->status & AETHER_POSIX_WRITE) == 0)
            return AETHER_INVALID;
        /* Refreshed first, so that the entry's kind and identifier are the
         * file's current ones rather than the ones it was opened with. */
        int refreshed = refresh(description);
        if (refreshed != AETHER_OK)
            return refreshed;
        if (!truncatable(&description->entry))
            return refusal(&description->entry);
        /* A memfd looks like a regular file to everything above and is not one
         * to a filesystem: its length is its own, and setting it is a change to
         * the memory object rather than to an inode. */
        if (description->kind == POSIX_DESCRIPTION_MEMFD)
            return posix_memfd_truncate(description, arguments[1]);
        return truncate_inode(description->entry.identifier, arguments[1]);
    }
    if (control->operation == AETHER_POSIX_FSYNC) {
        if (arguments[0] >= AETHER_POSIX_FD_LIMIT)
            return AETHER_BAD_HANDLE;
        struct posix_description *description =
            process->descriptors[arguments[0]].description;
        if (description == NULL)
            return AETHER_BAD_HANDLE;
        /* A memfd is pages, not a place bytes are kept, so there is nothing to
         * write back and the call is done. */
        if (description->kind == POSIX_DESCRIPTION_MEMFD)
            return AETHER_OK;
        /* Something that is not a file at all -- a socket, a pipe, a device --
         * has no bytes of its own to make durable, and Linux refuses those with
         * EINVAL. */
        uint32_t kind = description->entry.mode & 0170000U;
        if (kind != 0100000U && kind != 0040000U)
            return AETHER_INVALID;
        return flush_inode(description->entry.identifier);
    }
    if (control->operation == AETHER_POSIX_FCHMOD) {
        if (arguments[0] >= AETHER_POSIX_FD_LIMIT)
            return AETHER_BAD_HANDLE;
        struct posix_description *description =
            process->descriptors[arguments[0]].description;
        if (description == NULL)
            return AETHER_BAD_HANDLE;
        /* Refreshed for the same reason ftruncate refreshes: the inode the
         * descriptor was opened with is the one to change, and it is named by
         * the entry rather than by the descriptor's own copy of it. */
        int refreshed = refresh(description);
        if (refreshed != AETHER_OK)
            return refreshed;
        /* The same question the path-shaped `chmod` asks, asked of the file a
         * descriptor holds: naming a file by the descriptor it was opened with
         * is a way of reaching it and not a different permission, and a caller
         * that could not change what a file is by name cannot change it by
         * number either. */
        if (!posix_credential_owns(process, &description->entry))
            return AETHER_POSIX_PERMISSION;
        /* Masked rather than refused, which is what Unix does with the same
         * call: a caller that set a bit above the mode's own has asked for a
         * permission that does not exist, and the permissions it did name are
         * still the ones it meant. */
        return chmod_inode(description->entry.identifier,
                           (uint32_t)arguments[1] & 07777U);
    }
    char path[AETHER_POSIX_PATH_MAX], canonical[AETHER_POSIX_PATH_MAX];
    bool xattr = xattr_operation(control->operation);
    int result = (xattr || control->operation == AETHER_POSIX_NAME_TO_HANDLE)
                     ? path_prefix(memory, completion, path)
                     : path_snapshot(memory, completion, path);
    if (result != AETHER_OK)
        return result;
    if (xattr)
        return xattr_request(process, control, memory,
                             (size_t)completion->length, path, canonical);
    if (control->operation == AETHER_POSIX_PATH_ACCESS)
        return path_access(process, path, arguments, canonical);
    if (control->operation == AETHER_POSIX_SOCKET_BIND)
        return bind_path(process, path, arguments[0]);
    bool follow = true;
    bool creating = false;
    if (control->operation == AETHER_POSIX_OPEN) {
        if (arguments[0] > UINT32_MAX ||
            arguments[1] > AETHER_POSIX_FD_CLOEXEC ||
            (arguments[2] &
             ~(uint64_t)(AETHER_POSIX_OPEN_DIRECTORY |
                         AETHER_POSIX_OPEN_NOFOLLOW | AETHER_POSIX_OPEN_CREATE |
                         AETHER_POSIX_OPEN_EXCLUSIVE |
                         AETHER_POSIX_OPEN_TRUNCATE | AETHER_POSIX_OPEN_NOCTTY |
                         AETHER_POSIX_OPEN_PATH |
                         AETHER_POSIX_OPEN_NO_MEMORY)) != 0)
            return AETHER_INVALID;
        if ((arguments[4] & ~(uint64_t)07777) != 0)
            return AETHER_INVALID;
        follow = (arguments[2] & AETHER_POSIX_OPEN_NOFOLLOW) == 0 &&
                 (arguments[2] &
                  (AETHER_POSIX_OPEN_CREATE | AETHER_POSIX_OPEN_EXCLUSIVE)) !=
                     (AETHER_POSIX_OPEN_CREATE | AETHER_POSIX_OPEN_EXCLUSIVE);
        creating = (arguments[2] & AETHER_POSIX_OPEN_CREATE) != 0;
    } else if (control->operation == AETHER_POSIX_PATH_STAT) {
        if (arguments[0] > 1)
            return AETHER_INVALID;
        follow = arguments[0] == 0;
    } else if (control->operation == AETHER_POSIX_MKDIR) {
        if ((arguments[0] & ~(uint64_t)07777) != 0)
            return AETHER_INVALID;
        follow = false;
        creating = true;
    } else if (control->operation == AETHER_POSIX_MKNOD) {
        uint32_t type = (uint32_t)arguments[1] & 0170000U;
        if ((arguments[1] & ~(uint64_t)(07777 | 0170000)) != 0 ||
            (type != 0010000U && type != 0020000U && type != 0060000U))
            return AETHER_INVALID;
        if (type != 0010000U && !posix_capable(process, AETHER_POSIX_CAP_MKNOD))
            return AETHER_POSIX_PERMISSION;
        follow = false;
        creating = true;
    } else if (control->operation == AETHER_POSIX_UTIMENSAT) {
        if ((arguments[1] &
             ~((uint64_t)POSIX_AT_SYMLINK_NOFOLLOW |
               (uint64_t)POSIX_AT_EMPTY_PATH | (UINT64_C(1) << 63))) != 0)
            return AETHER_INVALID;
        follow = (arguments[1] & POSIX_AT_SYMLINK_NOFOLLOW) == 0;
    } else if (control->operation == AETHER_POSIX_CHOWN) {
        /* Two flags and both are about which file is named rather than about
         * what is done to it: AT_SYMLINK_NOFOLLOW stops the walk at a link --
         * that is `lchown` -- and AT_EMPTY_PATH says the path is not what names
         * the file, the descriptor is. */
        if ((arguments[3] & ~((uint64_t)POSIX_AT_SYMLINK_NOFOLLOW |
                              (uint64_t)POSIX_AT_EMPTY_PATH)) != 0)
            return AETHER_INVALID;
        follow = (arguments[3] & POSIX_AT_SYMLINK_NOFOLLOW) == 0;
    } else if (control->operation == AETHER_POSIX_UNLINK) {
        if (arguments[0] > 1)
            return AETHER_INVALID;
        follow = false;
    } else if (control->operation == AETHER_POSIX_NAME_TO_HANDLE) {
        /* Making a handle out of a name follows the last link in it only when
         * it is told to, which is the opposite of every other call here: a
         * handle names the file itself rather than the way to it, so a link at
         * the end of the path is exactly what a caller may be asking about. */
        follow = (arguments[1] & POSIX_AT_SYMLINK_FOLLOW) != 0;
    }
    struct aether_archive_entry entry;
    /* The directory the last name in the path was looked up in, which is what
     * the calls that *change* a directory have to ask about: making a name,
     * removing one and giving one a different name are all changes to the
     * directory rather than to the file, and the walk above is the only thing
     * that saw it. */
    struct aether_archive_entry holder;
    /* Which argument names the directory a relative path is relative to is not
     * the same for every call: it is whichever slot the caller had left, and
     * the C library is what decided that when it built the request. */
    uint64_t relative =
        control->operation == AETHER_POSIX_OPEN    ? arguments[3]
        : control->operation == AETHER_POSIX_CHOWN ? arguments[2]
        : control->operation == AETHER_POSIX_MKNOD ||
                control->operation == AETHER_POSIX_UTIMENSAT
            ? arguments[0]
        : control->operation == AETHER_POSIX_PATH_STAT ||
                control->operation == AETHER_POSIX_MKDIR ||
                control->operation == AETHER_POSIX_UNLINK ||
                control->operation == AETHER_POSIX_SOCKET_CONNECT
            ? arguments[1]
            : 0;
    char directory[AETHER_POSIX_PATH_MAX];
    const char *base = process->cwd;
    /* A request that names its file by descriptor rather than by path --
     * `futimens`, which is how a program stamps a file it is holding -- sends
     * no path at all and says so with AT_EMPTY_PATH. */
    bool empty_descriptor =
        (control->operation == AETHER_POSIX_UTIMENSAT ||
         control->operation == AETHER_POSIX_CHOWN) &&
        path[0] == 0 &&
        (arguments[control->operation == AETHER_POSIX_CHOWN ? 3 : 1] &
         POSIX_AT_EMPTY_PATH) != 0;
    if (!empty_descriptor && relative != 0 && path[0] != '/') {
        result = directory_path(process, relative - 1, directory);
        if (result != AETHER_OK)
            return result;
        base = directory;
    }
    struct posix_description *reopened = NULL;
    bool connecting = control->operation == AETHER_POSIX_SOCKET_CONNECT;
    bool reopening = control->operation == AETHER_POSIX_OPEN &&
                     (arguments[2] & AETHER_POSIX_OPEN_PATH) == 0;
    if (empty_descriptor) {
        if (relative == 0 || relative - 1 >= AETHER_POSIX_FD_LIMIT ||
            process->descriptors[relative - 1].description == NULL)
            return AETHER_BAD_HANDLE;
        struct posix_description *description =
            process->descriptors[relative - 1].description;
        result = refresh(description);
        if (result != AETHER_OK)
            return result;
        entry = description->entry;
        result = posix_files_descriptor_path(process, (uint32_t)(relative - 1),
                                             canonical, sizeof(canonical));
        if (result != AETHER_OK)
            return result;
    } else {
        result = resolve_path_with_file(
            process, path, base, follow, &entry, &holder, canonical,
            connecting || reopening ? &reopened : NULL, connecting,
            control->operation == AETHER_POSIX_PATH_STAT, NULL);
    }

    if (control->operation == AETHER_POSIX_NAME_TO_HANDLE)
        return result == AETHER_OK ? AETHER_POSIX_NOT_SUPPORTED : result;

    /* Connecting follows the name all the way, unlike binding it: what a
     * connector is after is the socket a name leads to, and a link to a socket
     * is one way of naming it. */
    if (connecting) {
        if (result != AETHER_OK)
            return result;
        return posix_socket_connect(process, arguments[0], canonical, reopened);
    }

    if (control->operation == AETHER_POSIX_PATH_STATFS) {
        if (result != AETHER_OK)
            return result;
        struct posix_filesystem_space space;
        uint32_t type;
        result = posix_vfs_space(canonical, &space, &type);
        if (result == AETHER_OK)
            statfs_reply(control, &space, type);
        return result;
    }
    /* Making a name is a change to the directory that holds it and not to the
     * thing being named -- which does not exist yet and so has no mode to be
     * asked about. */
    if (result == AETHER_NOT_FOUND && creating && canonical[0] == 0)
        return AETHER_NOT_FOUND;
    if (result == AETHER_NOT_FOUND && creating &&
        !posix_credential_access(process, &holder, POSIX_ACCESS_WRITE))
        return AETHER_POSIX_ACCESS;
    bool made = false;
    if (result == AETHER_NOT_FOUND && creating) {
        /* The last component is what is missing, and the caller asked for it to
         * be made. */
        bool mkdir = control->operation == AETHER_POSIX_MKDIR;
        uint32_t mode = control->operation == AETHER_POSIX_MKNOD
                            ? (uint32_t)arguments[1]
                            : (mkdir ? 0040000U : 0100000U) |
                                  (uint32_t)arguments[mkdir ? 0 : 4];
        /* What the caller asked for, less what this process asked not to be
         * given by default. */
        mode &= ~posix_umask(process);
        struct posix_owner owner = posix_credential_owner(process);
        result =
            control->operation == AETHER_POSIX_MKNOD
                ? posix_vfs_mknod(canonical, mode, arguments[2], owner, &entry)
                : posix_vfs_create(canonical, mode, owner, &entry);
        made = result == AETHER_OK;
        /* An open that creates is a creation like any other, and it is told to
         * the watchers here rather than at the open's own end: what happened to
         * the directory is the same thing either way, and this is the one place
         * that knows a name appeared. */
        if (made)
            posix_inotify_notify(canonical, mkdir, 0, AETHER_POSIX_IN_CREATE);
    }
    if (result != AETHER_OK)
        return result;
    uint32_t type = entry.mode & 0170000U;
    /* What the caller may do with what it reached. */
    if (!made) {
        uint32_t access = 0;
        if (control->operation == AETHER_POSIX_OPEN) {
            /* A descriptor that only names the file asks nothing of it. */
            if ((arguments[2] & AETHER_POSIX_OPEN_PATH) == 0) {
                if ((arguments[0] & AETHER_POSIX_READ) != 0)
                    access |= POSIX_ACCESS_READ;
                if ((arguments[0] & AETHER_POSIX_WRITE) != 0 ||
                    (type == 0100000U &&
                     (arguments[2] & AETHER_POSIX_OPEN_TRUNCATE) != 0))
                    access |= POSIX_ACCESS_WRITE;
            }
        } else if (control->operation == AETHER_POSIX_TRUNCATE) {
            access = POSIX_ACCESS_WRITE;
        } else if (control->operation == AETHER_POSIX_CHDIR ||
                   control->operation == AETHER_POSIX_CHROOT) {
            /* Entering a directory is searching it: the same bit the walk would
             * have asked for had the path gone on through it. */
            access = POSIX_ACCESS_EXECUTE;
        }
        if (access != 0 && !posix_credential_access(process, &entry, access))
            return AETHER_POSIX_ACCESS;
    }
    if (control->operation == AETHER_POSIX_PATH_STAT) {
        arguments[0] = entry.identifier;
        arguments[1] = entry.size;
        arguments[2] = mode_links(&entry);
        arguments[3] = owners(&entry);
        arguments[4] = entry.modified;
        arguments[5] = entry.device;
        /* Which mount the file is in, in the numbering `/proc` names one by --
         * the first field of `mountinfo` and the `mnt_id` line of `fdinfo`. */
        control->flags = posix_vfs_stat_flags(canonical);
        return AETHER_OK;
    }
    if (control->operation == AETHER_POSIX_MKDIR) {
        /* A name that is new is the most watched thing there is: a program that
         * supervises a directory is waiting for exactly this, and the event
         * says which name arrived. */
        if (made)
            posix_inotify_notify(canonical, true, 0, AETHER_POSIX_IN_CREATE);
        return made ? AETHER_OK : AETHER_EXISTS;
    }
    if (control->operation == AETHER_POSIX_MKNOD) {
        if (made)
            posix_inotify_notify(canonical, false, 0, AETHER_POSIX_IN_CREATE);
        return made ? AETHER_OK : AETHER_EXISTS;
    }
    if (control->operation == AETHER_POSIX_UNLINK) {
        /* A mount point is not an entry of the filesystem below it, so removing
         * the name would leave the mount unreachable rather than gone. */
        if (posix_vfs_mounted(canonical))
            return AETHER_POSIX_PERMISSION;
        /* Removing a name is a change to the directory that holds it, and the
         * file it names has no say in it: a file nobody may write may still be
         * removed by whoever may write the directory it is in, which is what
         * makes a directory of read-only files a directory that can be emptied.
         */
        if (!posix_credential_access(process, &holder, POSIX_ACCESS_WRITE))
            return AETHER_POSIX_ACCESS;
        if (!posix_credential_sticky(process, &holder, &entry))
            return AETHER_POSIX_PERMISSION;
        result = posix_vfs_unlink(canonical, arguments[0] != 0);
        /* A name that went away, said twice because it is two facts: the
         * directory lost an entry, and the name itself is now nothing. */
        if (result == AETHER_OK)
            posix_inotify_notify(canonical, type == 0040000U,
                                 AETHER_POSIX_IN_ATTRIB |
                                     AETHER_POSIX_IN_DELETE_SELF,
                                 AETHER_POSIX_IN_DELETE);
        /* A name that is gone is a name no socket answers to any more. */
        if (result == AETHER_OK && type == 0140000U) {
            posix_socket_unbind(entry.identifier);
        }
        return result;
    }
    if (control->operation == AETHER_POSIX_TRUNCATE) {
        if (!truncatable(&entry))
            return refusal(&entry);
        /* No descriptor to update here: whichever descriptors are open on this
         * file are refreshed against it before they are next used, which is
         * what keeps them from serving a length that is no longer true. */
        result = truncate_inode(entry.identifier, arguments[0]);
        if (result == AETHER_OK)
            posix_inotify_notify(canonical, false, AETHER_POSIX_IN_MODIFY,
                                 AETHER_POSIX_IN_MODIFY);
        return result;
    }
    if (control->operation == AETHER_POSIX_CHMOD) {
        /* The mode is not consulted here, because the mode is the thing being
         * changed: a file the caller may not read is a file the caller may
         * still be the owner of, and the owner is who decides what a file is.
         */
        if (!posix_credential_owns(process, &entry))
            return AETHER_POSIX_PERMISSION;
        result = chmod_inode(entry.identifier, (uint32_t)arguments[0] & 07777U);
        if (result == AETHER_OK)
            posix_inotify_notify(canonical, false, AETHER_POSIX_IN_ATTRIB,
                                 AETHER_POSIX_IN_ATTRIB);
        return result;
    }
    if (control->operation == AETHER_POSIX_CHOWN) {
        result = chown_entry(process, &entry, (uint32_t)arguments[0],
                             (uint32_t)arguments[1]);
        return result;
    }
    if (control->operation == AETHER_POSIX_UTIMENSAT) {
        int64_t times[4] = {(int64_t)arguments[2], (int64_t)arguments[3],
                            (int64_t)arguments[4], (int64_t)arguments[5]};
        if ((arguments[1] & (UINT64_C(1) << 63)) != 0)
            times[1] = times[3] = AETHER_POSIX_UTIME_NOW;
        if (times[1] != AETHER_POSIX_UTIME_NOW &&
            times[1] != AETHER_POSIX_UTIME_OMIT &&
            (times[1] < 0 || times[1] >= 1000000000))
            return AETHER_INVALID;
        if (times[3] != AETHER_POSIX_UTIME_NOW &&
            times[3] != AETHER_POSIX_UTIME_OMIT &&
            (times[3] < 0 || times[3] >= 1000000000))
            return AETHER_INVALID;
        /* Setting the times is not writing the file, and both are ways of being
         * allowed to: the owner may stamp what it owns, and anyone who may
         * write the file may say when it was last written -- which is what
         * `touch` on a file somebody else owns and has left world-writable
         * does. */
        if (!posix_credential_owns(process, &entry) &&
            !posix_credential_access(process, &entry, POSIX_ACCESS_WRITE))
            return AETHER_POSIX_PERMISSION;
        result = posix_vfs_utimens(canonical, entry.identifier, times);
        if (result == AETHER_OK)
            posix_inotify_notify(canonical, false, AETHER_POSIX_IN_ATTRIB,
                                 AETHER_POSIX_IN_ATTRIB);
        return result;
    }
    if (control->operation == AETHER_POSIX_CHDIR) {
        if (type != 0040000U)
            return AETHER_POSIX_NOT_DIRECTORY;
        memcpy(process->cwd, canonical, strlen(canonical) + 1);
        return AETHER_OK;
    }
    if (control->operation == AETHER_POSIX_CHROOT) {
        /* What is written down is the name the directory resolved to, so a root
         * given as a relative path is the directory it led to. */
        if (type != 0040000U)
            return AETHER_POSIX_NOT_DIRECTORY;
        /* A process is held to what it is told only if it is allowed to say: as
         * on Linux, where the call asks for the capability and this is the same
         * question. */
        if (!posix_capable(process, AETHER_POSIX_CAP_SYS_CHROOT))
            return AETHER_POSIX_PERMISSION;
        memcpy(process->root, canonical, strlen(canonical) + 1);
        return AETHER_OK;
    }
    if (control->operation != AETHER_POSIX_OPEN)
        return AETHER_NOT_SUPPORTED;
    /* An exclusive creation of a name that was already there is the one thing
     * O_EXCL refuses. */
    if (!made && (arguments[2] &
                  (AETHER_POSIX_OPEN_CREATE | AETHER_POSIX_OPEN_EXCLUSIVE)) ==
                     (AETHER_POSIX_OPEN_CREATE | AETHER_POSIX_OPEN_EXCLUSIVE))
        return AETHER_EXISTS;
    /* A link is not a thing that can be opened for reading, so an open that got
     * this far with a link asked for something there is not -- unless it asked
     * for a descriptor that only names it. */
    bool naming = (arguments[2] & AETHER_POSIX_OPEN_PATH) != 0;
    if (type == 0120000U && !naming)
        return AETHER_POSIX_SYMLINK_LOOP;
    if ((arguments[2] & AETHER_POSIX_OPEN_DIRECTORY) != 0 && type != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    if (reopened != NULL) {
        bool memfd = reopened->kind == POSIX_DESCRIPTION_MEMFD;
        if (memfd && (arguments[2] & AETHER_POSIX_OPEN_TRUNCATE) != 0) {
            if ((arguments[0] & AETHER_POSIX_WRITE) == 0)
                return AETHER_POSIX_ACCESS;
            result = posix_memfd_truncate(reopened, 0);
            if (result != AETHER_OK)
                return result;
        }
        result =
            memfd
                ? posix_reopen_memfd(process, reopened, (uint32_t)arguments[0],
                                     (uint32_t)arguments[1])
                : posix_reopen_pipe(process, reopened, (uint32_t)arguments[0],
                                    (uint32_t)arguments[1]);
        if (result < 0)
            return result;
        file_data(process->request, control, (uint32_t)result,
                  process->descriptors[result].description);
        return AETHER_OK;
    }
    bool socket_path = type == 0140000U && naming;
    if (type != 0100000U && type != 0040000U && type != 0020000U &&
        type != 0060000U && !(type == 0120000U && naming) && !socket_path)
        return AETHER_NOT_SUPPORTED;
    if (type == 0040000U && (arguments[0] & AETHER_POSIX_WRITE) != 0)
        return AETHER_POSIX_IS_DIRECTORY;
    void *owner_context;
    const struct posix_filesystem *owner =
        posix_vfs_driver(canonical, &owner_context);
    /* A mount that was asked to keep everything under it as it is refuses the
     * descriptor at the moment it is asked for, which is the same moment and
     * the same answer a filesystem that cannot be written to gives: what a
     * caller is told is that it may not write here, and it is better told
     * before it has a descriptor than after. */
    if (type == 0100000U && (arguments[0] & AETHER_POSIX_WRITE) != 0 &&
        (owner == NULL || owner->read_only || owner->write == NULL ||
         posix_vfs_read_only(canonical)))
        return AETHER_POSIX_READ_ONLY;
    if (!naming && type == 0100000U &&
        (arguments[2] & AETHER_POSIX_OPEN_TRUNCATE) != 0) {
        if (owner == NULL || owner->truncate == NULL ||
            posix_vfs_read_only(canonical))
            return AETHER_POSIX_READ_ONLY;
        result = owner->truncate(owner_context, entry.identifier, 0);
        if (result != AETHER_OK)
            return result;
        entry.size = 0;
        /* An open that empties a file changed it as much as a write does, and a
         * program watching a file it is about to read is waiting for exactly
         * this. */
        posix_inotify_notify(canonical, false, AETHER_POSIX_IN_MODIFY,
                             AETHER_POSIX_IN_MODIFY);
    }
    if (type == 0060000U) {
        /* A disk is opened like a device the server keeps, and for the same
         * reason: there is nothing for the descriptor to hold. */
        if (!posix_blockclient_owns(entry.device))
            return AETHER_POSIX_NO_DEVICE;
        result = posix_install_device(process, &entry, (uint32_t)arguments[0],
                                      (uint32_t)arguments[1]);
    } else if (type == 0020000U) {
        struct posix_terminal *controlling = process->terminal;
        int index = terminal_index(controlling, entry.device);
        if (index < 0) {
            /* A card is opened the way a disk is, and the reason is the same
             * one read backwards: there is nothing for the descriptor to hold.
             */
            /* A pseudoterminal is the third kind of node answered this way, and
             * the only one whose open is not just a recording. */
            /* `/dev/tty` is the controlling terminal of whoever opens it,
             * whatever kind that is, and a process whose terminal is a pair is
             * given that pair's slave. */
            if (entry.device == AETHER_DEVICE_TTY && process->pty != NULL) {
                result = posix_pty_controlling_open(
                    process, (uint32_t)arguments[0], (uint32_t)arguments[1]);
            } else if (posix_pty_owns(entry.device)) {
                if (posix_pty_side_of(entry.device) == POSIX_PTY_MASTER) {
                    uint32_t number = 0;
                    result =
                        posix_pty_open_master(process, (uint32_t)arguments[0],
                                              (uint32_t)arguments[1], &number);
                } else {
                    result = posix_pty_open_slave(
                        process, AETHER_DEVICE_MINOR(entry.device),
                        (uint32_t)arguments[0], (uint32_t)arguments[1]);
                }
            } else if (!posix_nodes_self_served(entry.device) &&
                       !posix_soundclient_owns(entry.device) &&
                       !posix_drmclient_owns(entry.device) &&
                       !posix_cdevclient_owns(entry.device) &&
                       !posix_inputclient_owns(entry.device)) {
                return AETHER_POSIX_NO_DEVICE;
            } else {
                result = posix_install_device(process, &entry,
                                              (uint32_t)arguments[0],
                                              (uint32_t)arguments[1]);
            }
        } else {
            struct posix_terminal *backend = &terminal_devices[index].terminal;
            struct posix_terminal *terminal = backend;
            if (AETHER_DEVICE_MAJOR(entry.device) == AETHER_MAJOR_VT) {
                terminal = posix_vt_terminal(AETHER_DEVICE_MINOR(entry.device));
                if (terminal == NULL)
                    return AETHER_POSIX_NO_DEVICE;
            } else if (entry.device == AETHER_DEVICE_TTY) {
                terminal = controlling;
            }
            aether_handle_t *endpoint = &terminal_devices[index].endpoint;
            if (*endpoint != 0 &&
                aether_channel_status(*endpoint) != AETHER_OK) {
                (void)aether_destroy_handle(*endpoint);
                *endpoint = 0;
            }
            if (*endpoint == 0) {
                int64_t resolved = ambus_resolve(
                    boot->endpoint, terminal_devices[index].service,
                    UINT64_C(1000000000));
                if (resolved < 0)
                    return (int)resolved;
                *endpoint = (uint64_t)resolved;
            }
            result = posix_terminal_connect(backend,
                                            terminal_devices[index].service);
            if (result != AETHER_OK)
                return result;
            result = posix_install_character(process, &entry, *endpoint,
                                             (uint32_t)arguments[0],
                                             (uint32_t)arguments[1]);
            if (result >= 0) {
                process->descriptors[result].description->kind =
                    POSIX_DESCRIPTION_TERMINAL;
                process->descriptors[result].description->terminal = terminal;
                /* Console aliases do not become controlling terminals on
                 * open. A session can acquire one explicitly with TIOCSCTTY. */
                bool noctty = (arguments[2] & AETHER_POSIX_OPEN_NOCTTY) != 0 ||
                              entry.device == AETHER_DEVICE_CONSOLE ||
                              entry.device == AETHER_DEVICE_VT(0);
                posix_terminal_open(process, terminal, noctty);
            }
        }
    } else {
        uint32_t status =
            socket_path ? AETHER_POSIX_PATH : (uint32_t)arguments[0];
        result = posix_install_file(process, &entry, status,
                                    (uint32_t)arguments[1], canonical);
    }
    if (result >= 0) {
        file_data(process->request, control, (uint32_t)result,
                  process->descriptors[result].description);
        return AETHER_OK;
    }
    return result;
}
