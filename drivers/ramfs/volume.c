#include "tree.h"
#include <aether/fs.h>
#include <aether/config.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

/* One shared transfer window per volume. File mappings live independently
 * of the window, and are populated only when a client opens the file. */
static struct fs_session fs;
static uint8_t *window;
static uint32_t capacity;

static int request(uint32_t method, uint64_t inode, uint64_t position,
                   uint32_t mode, uint32_t length, uint32_t *done) {
    struct fs_command cmd = {.operation = method,
                             .inode = inode,
                             .position = position,
                             .mode = mode,
                             .length = length};
    return fs_control(&fs, &cmd, done);
}

static int metadata(uint32_t method, uint64_t inode, const char *name,
                    uint32_t mode, struct aether_fs_stat *stat) {
    if (name) {
        size_t n = strlen(name);
        if (n > AETHER_FS_NAME_MAX)
            return AETHER_LIMIT;
        memcpy(window, name, n + 1);
    }
    uint32_t done;
    int status = request(method, inode, 0, mode, capacity, &done);
    if (!status && stat) {
        if (done != sizeof(*stat))
            return AETHER_INVALID;
        memcpy(stat, window, sizeof(*stat));
    }
    return status;
}

static int contents(struct node *node, uint64_t offset, uint64_t size,
                    bool writing) {
    while (size) {
        uint32_t chunk = size < capacity ? (uint32_t)size : capacity;
        uint32_t done;
        int status;
        if (writing) {
            status = aether_memory_read(node->memory, offset, window, chunk);
            if (status)
                return status;
        }
        status = request(writing ? AETHER_FS_COMMIT : AETHER_FS_FETCH,
                         node->inode, offset, 0, chunk, &done);
        if (status || !done)
            return status ? status : AETHER_FAULT;
        if (!writing) {
            status = aether_memory_write(node->memory, offset, window, done);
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
    node->inode = stat->inode;
    node->info.size = stat->size;
    node->info.mode = stat->mode;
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
            request(AETHER_FS_FETCH, stat->inode, pos, 0,
                    left < capacity ? (uint32_t)left : capacity, &done);
        if (status || !done) {
            ufree(target);
            return status ? status : AETHER_INVALID;
        }
        memcpy(target + pos, window, done);
        pos += done;
    }
    target[pos] = 0;
    node->target = target;
    return AETHER_OK;
}

int volume_open(struct node *root, aether_handle_t bus, const char *name) {
    int status = fs_connect(&fs, bus, name, 0, AETHER_PAGE_SIZE * 16);
    if (status)
        return status;
    capacity = (uint32_t)fs.window->capacity;
    window = device_window(fs.window, 0, capacity);
    if (!window)
        return AETHER_FAULT;
    struct aether_fs_stat stat;
    status = metadata(AETHER_FS_STAT, AETHER_FS_ROOT, NULL, 0, &stat);
    if (status)
        return status;
    if ((stat.mode & TREE_KIND) != TREE_DIRECTORY)
        return AETHER_WRONG_TYPE;
    return populate(root, &stat);
}

bool volume_writable(void) {
    return (fs.device.features & AETHER_FS_MUTATE) != 0;
}

int volume_flush(void) { return request(AETHER_FS_FLUSH, 0, 0, 0, 0, NULL); }

int volume_child(struct node *dir, const char *name, struct node **out) {
    struct aether_fs_stat stat;
    int status = metadata(AETHER_FS_LOOKUP, dir->inode, name, 0, &stat);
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
    struct aether_fs_dirent *entries = umalloc(capacity);
    if (!entries)
        return AETHER_NO_MEMORY;
    uint64_t offset = 0;
    int status;
    for (;;) {
        uint32_t bytes;
        status = request(AETHER_FS_ENUMERATE, dir->inode, offset, 0, capacity,
                         &bytes);
        if (status || !bytes)
            break;
        if (bytes % sizeof(*entries)) {
            status = AETHER_INVALID;
            break;
        }
        memcpy(entries, window, bytes);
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
    int status = metadata(op, node->parent->inode, node->name,
                          node->info.mode & 07777U, &stat);
    return status ? status : populate(node, &stat);
}

int volume_remove(struct node *node) {
    return metadata(AETHER_FS_UNLINK, node->parent->inode, node->name, 0, NULL);
}

int volume_move(struct node *node, struct node *dir, const char *name) {
    size_t first = strlen(node->name) + 1, last = strlen(name) + 1;
    if (last > AETHER_FS_NAME_MAX + 1 || first + last > capacity)
        return AETHER_LIMIT;
    memcpy(window, node->name, first);
    memcpy(window + first, name, last);
    return request(AETHER_FS_RENAME, dir->inode, node->parent->inode, 0,
                   (uint32_t)(first + last), NULL);
}

int volume_resize(struct node *node, uint64_t size) {
    return request(AETHER_FS_TRUNCATE, node->inode, size, 0, 0, NULL);
}

int volume_chmod(struct node *node, uint64_t mode) {
    return request(AETHER_FS_CHMOD, node->inode, mode, 0, 0, NULL);
}
