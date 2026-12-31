#include "tree.h"
#include <aether/config.h>
#include <aether/hashmap.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

static struct aether_archive archive;
static aether_handle_t image;
static struct uhashmap nodes;
static struct node *root, *orphans;
static uint64_t sequence, insertion;

struct node *by_id(uint64_t id) { return uhashmap_get(&nodes, id); }

static char *copy_name(const char *text, size_t length) {
    if (length == SIZE_MAX)
        return NULL;
    char *name = umalloc(length + 1);
    if (name) {
        memcpy(name, text, length);
        name[length] = 0;
    }
    return name;
}

static void link_node(struct node *node, struct node *parent) {
    node->parent = parent;
    if (parent) {
        node->cookie = ++insertion;
        node->next = parent->children;
        parent->children = node;
    }
}

struct node *create_node(struct node *parent, const char *name, uint32_t mode) {
    struct node *node = ucalloc(1, sizeof(*node));
    if (!node)
        return NULL;
    node->info.id = ++sequence;
    node->info.mode = mode;
    node->info.modified =
        (uint64_t)aether_clock(AETHER_CLOCK_REALTIME) / UINT64_C(1000000000);
    node->name = copy_name(name, strlen(name));
    if (!node->name || !uhashmap_put(&nodes, node->info.id, node)) {
        ufree(node->name);
        ufree(node);
        return NULL;
    }
    link_node(node, parent);
    return node;
}

static void unlink_node(struct node *node) {
    struct node **link = &node->parent->children;
    while (*link != node)
        link = &(*link)->next;
    *link = node->next;
    node->parent = NULL;
}

void orphan_node(struct node *node) {
    unlink_node(node);
    node->next = orphans;
    orphans = node;
}

/* Unlinked files survive while a client still holds a memory capability. */
void reclaim_nodes(void) {
    for (struct node **link = &orphans; *link;) {
        struct node *n = *link;
        if (n->memory && aether_memory_busy(n->memory)) {
            link = &n->next;
            continue;
        }
        *link = n->next;
        (void)uhashmap_remove(&nodes, n->info.id);
        if (n->memory)
            (void)aether_destroy_handle(n->memory);
        ufree(n->target);
        ufree(n->name);
        ufree(n);
    }
}

static struct node *child(struct node *parent, const char *name) {
    for (struct node *n = parent->children; n; n = n->next)
        if (uequal(n->name, name))
            return n;
    return NULL;
}

int find_child(struct node *dir, const char *name, struct node **out) {
    *out = child(dir, name);
    if (*out)
        return AETHER_OK;
    return dir->inode && !dir->scanned ? volume_child(dir, name, out)
                                       : AETHER_NOT_FOUND;
}

static int walk(struct node *dir, char *path, bool follow, struct node **out) {
    if (*path == '/')
        dir = root;
    while (*path) {
        while (*path == '/')
            ++path;
        if (!*path)
            break;
        if ((dir->info.mode & TREE_KIND) != TREE_DIRECTORY)
            return AETHER_WRONG_TYPE;
        char *name = path;
        while (*path && *path != '/')
            ++path;
        if (*path)
            *path++ = 0;
        if (uequal(name, "."))
            continue;
        if (uequal(name, "..")) {
            if (dir->parent)
                dir = dir->parent;
            continue;
        }
        struct node *next;
        int lookup = find_child(dir, name, &next);
        if (lookup)
            return lookup;
        if ((next->info.mode & TREE_KIND) == TREE_LINK && (*path || follow)) {
            if (next->resolving)
                return AETHER_CYCLE;
            char *target = copy_name(next->target ? next->target
                                                  : (const char *)next->source,
                                     (size_t)next->info.size);
            if (!target)
                return AETHER_NO_MEMORY;
            next->resolving = true;
            int status = walk(dir, target, true, &dir);
            next->resolving = false;
            ufree(target);
            if (status)
                return status;
        } else {
            dir = next;
        }
    }
    *out = dir;
    return AETHER_OK;
}

static int parent_of(char *path, struct node **dir, char **name) {
    size_t len = strlen(path);
    while (len && path[len - 1] == '/')
        path[--len] = 0;
    while (len && path[len - 1] != '/')
        --len;
    *name = path + len;
    if (!**name || uequal(*name, ".") || uequal(*name, ".."))
        return AETHER_INVALID;
    *dir = root;
    if (len) {
        path[len - 1] = 0;
        int status = walk(root, path, true, dir);
        if (status)
            return status;
    }
    return ((*dir)->info.mode & TREE_KIND) == TREE_DIRECTORY
               ? AETHER_OK
               : AETHER_WRONG_TYPE;
}

int change_path(uint32_t method, char *path, uint64_t arg, struct node **out) {
    if (method == TREE_LOOKUP)
        return walk(root, path, arg != 0, out);
    struct node *dir;
    char *name;
    int status = parent_of(path, &dir, &name);
    if (status) {
        /* Root, "." and ".." already denote directories. */
        if (method == TREE_CREATE && status == AETHER_INVALID)
            return AETHER_EXISTS;
        return status;
    }
    struct node *existing;
    status = find_child(dir, name, &existing);
    if (status && status != AETHER_NOT_FOUND)
        return status;
    if (method == TREE_CREATE) {
        if (existing)
            return AETHER_EXISTS;
        uint32_t kind = (uint32_t)arg & TREE_KIND;
        if (arg > 0177777U || (kind != TREE_REGULAR && kind != TREE_DIRECTORY))
            return AETHER_INVALID;
        *out = create_node(dir, name, (uint32_t)arg);
        if (!*out)
            return AETHER_NO_MEMORY;
        if (dir->inode && (status = volume_create(*out))) {
            orphan_node(*out);
            return status;
        }
        return AETHER_OK;
    }
    if (method == TREE_REMOVE && !existing)
        return AETHER_NOT_FOUND;
    if (existing && (existing->source || existing->children))
        return existing->source ? AETHER_DENIED : AETHER_BUSY;
    if (method == TREE_REMOVE) {
        if (((existing->info.mode & TREE_KIND) == TREE_DIRECTORY) != (arg != 0))
            return AETHER_WRONG_TYPE;
        if (existing->inode && (status = volume_remove(existing)))
            return status;
        orphan_node(existing);
        return AETHER_OK;
    }
    if (method != TREE_MOVE)
        return AETHER_NOT_SUPPORTED;
    struct node *node = by_id(arg);
    if (!node || !node->parent || node->source)
        return AETHER_DENIED;
    if (node == existing)
        return AETHER_OK;
    for (struct node *p = dir; p; p = p->parent)
        if (p == node)
            return AETHER_CYCLE;
    if (existing &&
        (existing->info.mode & TREE_KIND) != (node->info.mode & TREE_KIND))
        return AETHER_WRONG_TYPE;
    char *new_name = copy_name(name, strlen(name));
    if (!new_name)
        return AETHER_NO_MEMORY;
    if (node->inode && (status = volume_move(node, dir, new_name))) {
        ufree(new_name);
        return status;
    }
    if (existing)
        orphan_node(existing);
    unlink_node(node);
    ufree(node->name);
    node->name = new_name;
    link_node(node, dir);
    return AETHER_OK;
}

int mount_root(const struct aether_bootstrap *boot) {
    root = create_node(NULL, "", TREE_DIRECTORY | 0755);
    if (!root)
        return AETHER_NO_MEMORY;
    if (boot->argument_count == 2) {
        const char *const *args = (void *)(uintptr_t)boot->argv;
        return volume_open(root, boot->endpoint, args[1]);
    }
    int status = uarchive_map(boot, &archive);
    if (status)
        return status;
    image = boot->initramfs;
    size_t cursor = 0;
    struct aether_archive_entry entry;
    while (!(status = aether_archive_next(&archive, &cursor, &entry))) {
        if (!entry.name[0] || uequal(entry.name, "."))
            continue;
        char *path = copy_name(entry.name, strlen(entry.name));
        if (!path)
            return AETHER_NO_MEMORY;
        char *name;
        struct node *dir;
        status = parent_of(path, &dir, &name);
        if (status)
            return status;
        struct node *node = create_node(dir, name, entry.mode);
        ufree(path);
        if (!node)
            return AETHER_NO_MEMORY;
        node->source = entry.data;
        node->info.size = entry.size;
        node->info.modified = entry.modified;
    }
    if (status != AETHER_NOT_FOUND)
        return status;
    if (!child(root, "tmp") &&
        !create_node(root, "tmp", TREE_DIRECTORY | 01777))
        return AETHER_NO_MEMORY;
    return AETHER_OK;
}

static size_t rounded(uint64_t size) {
    if (size > SIZE_MAX - AETHER_PAGE_SIZE)
        return 0;
    return size ? ((size_t)size + AETHER_PAGE_SIZE - 1) &
                      ~(size_t)(AETHER_PAGE_SIZE - 1)
                : (size_t)AETHER_PAGE_SIZE;
}

int resize_node(struct node *node, uint64_t size) {
    if (node->source || (node->info.mode & TREE_KIND) != TREE_REGULAR)
        return AETHER_DENIED;
    size_t bytes = rounded(size);
    if (!bytes)
        return AETHER_LIMIT;
    if (node->inode && node->parent) {
        int status = volume_resize(node, size);
        if (status)
            return status;
    }
    if (node->memory) {
        int status = aether_memory_resize(node->memory, bytes);
        if (status)
            return status;
        static const uint8_t zero[AETHER_PAGE_SIZE];
        for (uint64_t at = size; at < node->info.size && at < bytes;) {
            uint64_t chunk = node->info.size - at;
            if (chunk > bytes - at)
                chunk = bytes - at;
            if (chunk > sizeof(zero))
                chunk = sizeof(zero);
            status = aether_memory_write(node->memory, at, zero, (size_t)chunk);
            if (status)
                return status;
            at += chunk;
        }
    }
    node->info.size = size;
    node->info.modified =
        (uint64_t)aether_clock(AETHER_CLOCK_REALTIME) / UINT64_C(1000000000);
    return AETHER_OK;
}

int map_node(struct node *node, bool writable, struct device_cap *result) {
    if ((node->info.mode & TREE_KIND) == TREE_DIRECTORY)
        return AETHER_WRONG_TYPE;
    if (writable && node->source)
        return AETHER_DENIED;
    size_t size = rounded(node->info.size);
    if (!size)
        return AETHER_LIMIT;
    if (!node->memory) {
        int64_t memory =
            node->source && node->info.size
                ? aether_memory_view(
                      image, (size_t)(node->source - archive.data),
                      (size_t)node->info.size, size, 0, AETHER_PROT_READ)
                : aether_memory_create_shared(size, AETHER_PROT_READ |
                                                        AETHER_PROT_WRITE);
        if (memory < 0)
            return (int)memory;
        node->memory = (aether_handle_t)memory;
        if (node->inode) {
            int status = volume_load(node);
            if (status) {
                (void)aether_destroy_handle(node->memory);
                node->memory = 0;
                return status;
            }
        }
    }
    uint32_t rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
                      AETHER_RIGHT_TRANSFER | AETHER_RIGHT_DUPLICATE |
                      (writable ? AETHER_RIGHT_WRITE : 0U);
    int64_t copy = aether_duplicate_handle(node->memory, 0, rights);
    if (copy < 0)
        return (int)copy;
    *result = (struct device_cap){
        .handle = (aether_handle_t)copy, .length = size, .rights = rights};
    return AETHER_OK;
}

int snapshot_node(struct node *node, struct device_cap *result) {
    if (node->source)
        return map_node(node, false, result);
    if ((node->info.mode & TREE_KIND) != TREE_REGULAR)
        return AETHER_WRONG_TYPE;
    size_t bytes = rounded(node->info.size);
    if (!bytes)
        return AETHER_LIMIT;
    int64_t copy =
        aether_memory_create(bytes, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (copy < 0)
        return (int)copy;
    *result = (struct device_cap){
        .handle = (aether_handle_t)copy,
        .length = bytes,
        .rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP | AETHER_RIGHT_TRANSFER |
                  AETHER_RIGHT_DUPLICATE};
    if (node->inode && !node->memory && node->info.size) {
        struct node snapshot = *node;
        snapshot.memory = result->handle;
        int status = volume_load(&snapshot);
        if (status)
            return status;
    } else if (node->memory && node->info.size) {
        int status = aether_memory_copy(node->memory, 0, result->handle, 0,
                                        (size_t)node->info.size);
        if (status)
            return status;
    }
    return aether_memory_seal(result->handle);
}
