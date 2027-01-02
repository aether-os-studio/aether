#include "tree.h"
#include <aether/fs.h>
#include <aether/config.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

/* One shared transfer window per volume. File mappings live independently
 * of the window, and are populated only when a client opens the file. */
struct volume {
    struct fs_session fs;
    uint8_t *window;
    uint32_t capacity;
    uint64_t id;
    char name[];
};

static int request(struct volume *v, uint32_t method, uint64_t inode,
                   uint64_t position, uint32_t mode, uint32_t length,
                   uint32_t *done) {
    struct fs_command cmd = {.operation = method,
                             .inode = inode,
                             .position = position,
                             .mode = mode,
                             .length = length};
    return fs_control(&v->fs, &cmd, done);
}

static int metadata(struct volume *v, uint32_t method, uint64_t inode,
                    const char *name, uint32_t mode,
                    struct aether_fs_stat *stat) {
    if (name) {
        size_t n = strlen(name);
        if (n > AETHER_FS_NAME_MAX)
            return AETHER_LIMIT;
        memcpy(v->window, name, n + 1);
    }
    uint32_t done;
    int status = request(v, method, inode, 0, mode, v->capacity, &done);
    if (!status && stat) {
        if (done != sizeof(*stat))
            return AETHER_INVALID;
        memcpy(stat, v->window, sizeof(*stat));
    }
    return status;
}

static int contents(struct node *node, uint64_t offset, uint64_t size,
                    bool writing) {
    struct volume *v = node->volume;
    while (size) {
        uint32_t chunk = size < v->capacity ? (uint32_t)size : v->capacity;
        uint32_t done;
        int status;
        if (writing) {
            status = aether_memory_read(node->memory, offset, v->window, chunk);
            if (status)
                return status;
        }
        status = request(v, writing ? AETHER_FS_COMMIT : AETHER_FS_FETCH,
                         node->inode, offset, 0, chunk, &done);
        if (status || !done)
            return status ? status : AETHER_FAULT;
        if (!writing) {
            status = aether_memory_write(node->memory, offset, v->window, done);
            if (status)
                return status;
        }
        size -= done;
        offset += done;
    }
    return AETHER_OK;
}

int volume_load(struct node *node) {
    return contents(node, 0, node->info.size, false);
}

int volume_commit(struct node *node, uint64_t offset, uint64_t size) {
    if (!node->inode || !node->parent)
        return AETHER_OK;
    if (!node->memory || offset > node->info.size ||
        size > node->info.size - offset)
        return AETHER_INVALID;
    return contents(node, offset, size, true);
}

static int populate(struct node *node, const struct aether_fs_stat *stat) {
    struct volume *v = node->volume;
    node->inode = stat->inode;
    node->info.size = stat->size;
    node->info.mode = stat->mode;
    node->info.owner = (struct aether_identity){stat->uid, stat->gid};
    node->info.modified = stat->mtime;
    if ((stat->mode & TREE_KIND) != TREE_LINK)
        return AETHER_OK;
    if (!stat->size || stat->size >= SIZE_MAX)
        return AETHER_INVALID;
    char *target = umalloc((size_t)stat->size + 1);
    if (!target)
        return AETHER_NO_MEMORY;
    uint64_t pos = 0;
    while (pos < stat->size) {
        uint64_t left = stat->size - pos;
        uint32_t done;
        int status =
            request(v, AETHER_FS_FETCH, stat->inode, pos, 0,
                    left < v->capacity ? (uint32_t)left : v->capacity, &done);
        if (status || !done) {
            ufree(target);
            return status ? status : AETHER_INVALID;
        }
        memcpy(target + pos, v->window, done);
        pos += done;
    }
    target[pos] = 0;
    node->target = target;
    return AETHER_OK;
}

void volume_close(struct volume *v) {
    if (!v)
        return;
    device_disconnect(&v->fs.device);
    ufree(v);
}

int volume_open(struct node *root, aether_handle_t bus, const char *name) {
    size_t length = strlen(name) + 1;
    if (length > SIZE_MAX - sizeof(struct volume))
        return AETHER_LIMIT;
    struct volume *v = ucalloc(1, sizeof(*v) + length);
    if (!v)
        return AETHER_NO_MEMORY;
    memcpy(v->name, name, length);
    int status = fs_connect(&v->fs, bus, name, 0, AETHER_PAGE_SIZE * 16);
    if (!status) {
        v->capacity = (uint32_t)v->fs.window->capacity;
        v->window = device_window(v->fs.window, 0, v->capacity);
        if (!v->window)
            status = AETHER_FAULT;
    }
    struct aether_fs_stat stat;
    if (!status)
        status = metadata(v, AETHER_FS_STAT, AETHER_FS_ROOT, NULL, 0, &stat);
    if (!status && (stat.mode & TREE_KIND) != TREE_DIRECTORY)
        status = AETHER_WRONG_TYPE;
    if (!status) {
        v->id = root->info.id;
        root->volume = v;
        status = populate(root, &stat);
    }
    if (status) {
        root->volume = NULL;
        volume_close(v);
    }
    return status;
}

bool volume_writable(const struct node *node) {
    return !node->volume ||
           (node->volume->fs.device.features & AETHER_FS_MUTATE);
}

int volume_flush(const struct node *node) {
    return node->volume && volume_writable(node)
               ? request(node->volume, AETHER_FS_FLUSH, 0, 0, 0, 0, NULL)
               : AETHER_OK;
}

const char *volume_name(const struct node *node) {
    return node->volume ? node->volume->name : "ramfs";
}

uint64_t volume_id(const struct node *node) {
    return node->volume ? node->volume->id : 0;
}

int volume_space(const struct node *node, struct aether_fs_space *space) {
    struct volume *v = node->volume;
    uint32_t size;
    int status = request(v, AETHER_FS_STATS, 0, 0, 0, sizeof(*space), &size);
    if (!status && size != sizeof(*space))
        status = AETHER_INVALID;
    if (!status)
        memcpy(space, v->window, sizeof(*space));
    return status;
}

int volume_child(struct node *dir, const char *name, struct node **out) {
    struct aether_fs_stat stat;
    int status =
        metadata(dir->volume, AETHER_FS_LOOKUP, dir->inode, name, 0, &stat);
    if (status)
        return status;
    struct node *n = create_node(dir, name, stat.mode);
    if (!n)
        return AETHER_NO_MEMORY;
    status = populate(n, &stat);
    if (status) {
        orphan_node(n);
        return status;
    }
    *out = n;
    return AETHER_OK;
}

int volume_scan(struct node *dir) {
    if (!dir->inode || dir->scanned)
        return AETHER_OK;
    struct volume *v = dir->volume;
    struct aether_fs_dirent *entries = umalloc(v->capacity);
    if (!entries)
        return AETHER_NO_MEMORY;
    uint64_t offset = 0;
    int status;
    for (;;) {
        uint32_t bytes;
        status = request(v, AETHER_FS_ENUMERATE, dir->inode, offset, 0,
                         v->capacity, &bytes);
        if (status || !bytes)
            break;
        if (bytes % sizeof(*entries)) {
            status = AETHER_INVALID;
            break;
        }
        memcpy(entries, v->window, bytes);
        for (size_t i = 0; i < bytes / sizeof(*entries); ++i) {
            struct aether_fs_dirent *e = &entries[i];
            if (e->next <= offset || !e->name_length ||
                e->name_length > AETHER_FS_NAME_MAX) {
                status = AETHER_INVALID;
                break;
            }
            offset = e->next;
            e->name[e->name_length] = 0;
            if (uequal(e->name, ".") || uequal(e->name, ".."))
                continue;
            struct node *n;
            status = find_child(dir, e->name, &n);
            if (status)
                break;
        }
        if (status)
            break;
    }
    ufree(entries);
    dir->scanned = !status;
    return status;
}

int volume_create(struct node *node) {
    struct aether_fs_stat stat;
    uint32_t op = (node->info.mode & TREE_KIND) == TREE_DIRECTORY
                      ? AETHER_FS_MKDIR
                      : AETHER_FS_CREATE;
    struct volume *v = node->volume;
    size_t name = strlen(node->name) + 1;
    if (name > AETHER_FS_NAME_MAX + 1 || name > v->capacity)
        return AETHER_LIMIT;
    memcpy(v->window, node->name, name);
    size_t bytes = name;
    if (node->target) {
        size_t target = strlen(node->target) + 1;
        if (target > v->capacity - name)
            return AETHER_LIMIT;
        memcpy(v->window + name, node->target, target);
        bytes += target;
    }
    struct fs_command cmd = {
        .operation = op,
        .inode = node->parent->inode,
        .mode =
            op == AETHER_FS_MKDIR ? node->info.mode & 07777U : node->info.mode,
        .uid = node->info.owner.uid,
        .gid = node->info.owner.gid,
        .length = (uint32_t)(bytes < sizeof(stat) ? sizeof(stat) : bytes)};
    uint32_t done;
    int status = fs_control(&v->fs, &cmd, &done);
    if (status || done != sizeof(stat))
        return status ? status : AETHER_INVALID;
    memcpy(&stat, v->window, sizeof(stat));
    node->inode = stat.inode;
    node->info.modified = stat.mtime;
    return AETHER_OK;
}

int volume_remove(struct node *node) {
    return metadata(node->volume, AETHER_FS_UNLINK, node->parent->inode,
                    node->name, 0, NULL);
}

int volume_move(struct node *node, struct node *dir, const char *name) {
    struct volume *v = node->volume;
    size_t first = strlen(node->name) + 1, last = strlen(name) + 1;
    if (last > AETHER_FS_NAME_MAX + 1 || first + last > v->capacity)
        return AETHER_LIMIT;
    memcpy(v->window, node->name, first);
    memcpy(v->window + first, name, last);
    return request(v, AETHER_FS_RENAME, dir->inode, node->parent->inode, 0,
                   (uint32_t)(first + last), NULL);
}

int volume_resize(struct node *node, uint64_t size) {
    return request(node->volume, AETHER_FS_TRUNCATE, node->inode, size, 0, 0,
                   NULL);
}

int volume_chmod(struct node *node, uint64_t mode) {
    return request(node->volume, AETHER_FS_CHMOD, node->inode, mode, 0, 0,
                   NULL);
}

int volume_chown(struct node *node, struct aether_identity owner) {
    struct fs_command cmd = {.operation = AETHER_FS_CHOWN,
                             .inode = node->inode,
                             .uid = owner.uid,
                             .gid = owner.gid};
    return fs_control(&node->volume->fs, &cmd, NULL);
}
