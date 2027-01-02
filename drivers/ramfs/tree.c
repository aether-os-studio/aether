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

struct mount {
    struct mount *next;
    struct node *point, *root;
};

static struct mount *mounts;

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
    node->volume = parent ? parent->volume : NULL;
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

bool tree_traverse(const struct node *node, struct aether_identity who) {
    for (const struct node *dir = node->parent; dir; dir = dir->parent)
        if (!tree_permitted(&dir->info, who, TREE_EXECUTE))
            return false;
    return true;
}

static int walk(struct node *dir, char *path, bool follow,
                struct aether_identity who, struct node **out) {
    if (*path == '/')
        dir = root;
    while (*path) {
        while (*path == '/')
            ++path;
        if (!*path)
            break;
        if ((dir->info.mode & TREE_KIND) != TREE_DIRECTORY)
            return AETHER_WRONG_TYPE;
        if (!tree_permitted(&dir->info, who, TREE_EXECUTE))
            return AETHER_DENIED;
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
        if (next->mounted)
            next = next->mounted;
        if ((next->info.mode & TREE_KIND) == TREE_LINK && (*path || follow)) {
            if (next->resolving)
                return AETHER_CYCLE;
            char *target = copy_name(next->target ? next->target
                                                  : (const char *)next->source,
                                     (size_t)next->info.size);
            if (!target)
                return AETHER_NO_MEMORY;
            next->resolving = true;
            int status = walk(dir, target, true, who, &dir);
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

int lookup_at(uint64_t directory, char *path, bool follow,
              struct aether_identity who, struct node **out) {
    struct node *dir = directory && *path != '/' ? by_id(directory) : root;
    if (!dir)
        return AETHER_NOT_FOUND;
    if (!tree_traverse(dir, who))
        return AETHER_DENIED;
    return walk(dir, path, follow, who, out);
}

static int parent_of(char *path, struct aether_identity who, struct node *base,
                     struct node **dir, char **name) {
    size_t len = strlen(path);
    while (len && path[len - 1] == '/')
        path[--len] = 0;
    while (len && path[len - 1] != '/')
        --len;
    *name = path + len;
    if (!**name || uequal(*name, ".") || uequal(*name, ".."))
        return AETHER_INVALID;
    *dir = path[0] == '/' ? root : base;
    if (len) {
        path[len - 1] = 0;
        int status = walk(*dir, path, true, who, dir);
        if (status)
            return status;
    }
    return ((*dir)->info.mode & TREE_KIND) == TREE_DIRECTORY
               ? AETHER_OK
               : AETHER_WRONG_TYPE;
}

static bool can_remove(const struct node *node, struct aether_identity who) {
    const struct node *dir = node->parent;
    return tree_permitted(&dir->info, who, TREE_EXECUTE | TREE_WRITE) &&
           (!(dir->info.mode & 01000U) || !who.uid ||
            who.uid == dir->info.owner.uid || who.uid == node->info.owner.uid);
}

static void assign_owner(struct node *node, struct aether_identity who) {
    node->info.owner = who;
    if (node->parent->info.mode & 02000U) {
        node->info.owner.gid = node->parent->info.owner.gid;
        if ((node->info.mode & TREE_KIND) == TREE_DIRECTORY)
            node->info.mode |= 02000U;
    }
}

int change_path(uint32_t method, char *path, uint64_t arg,
                struct aether_identity who, struct node **out) {
    return change_path_at(method, path, arg, 0, 0, who, out);
}

int change_path_at(uint32_t method, char *path, uint64_t arg,
                   uint64_t directory, uint64_t flags,
                   struct aether_identity who, struct node **out) {
    if (method == TREE_LOOKUP)
        return lookup_at(0, path, arg != 0, who, out);
    if (method == TREE_LOOKUP_AT)
        return lookup_at(directory, path, arg != 0, who, out);
    struct node *base = directory && path[0] != '/' ? by_id(directory) : root;
    if (!base)
        return AETHER_NOT_FOUND;
    if (!tree_traverse(base, who))
        return AETHER_DENIED;
    struct node *dir;
    char *name;
    int status = parent_of(path, who, base, &dir, &name);
    if (status) {
        /* Root, "." and ".." already denote directories. */
        if (method == TREE_CREATE && status == AETHER_INVALID)
            return AETHER_EXISTS;
        return status;
    }
    if (!volume_writable(dir) ||
        !tree_permitted(&dir->info, who, TREE_EXECUTE | TREE_WRITE))
        return AETHER_DENIED;
    struct node *existing;
    status = find_child(dir, name, &existing);
    if (status && status != AETHER_NOT_FOUND)
        return status;
    if (method == TREE_CREATE || method == TREE_CREATE_AT) {
        if (existing)
            return AETHER_EXISTS;
        uint32_t kind = (uint32_t)arg & TREE_KIND;
        if (arg > 0177777U || (kind != TREE_REGULAR && kind != TREE_DIRECTORY))
            return AETHER_INVALID;
        uint32_t mode = (uint32_t)arg & ~04000U;
        if (who.uid && who.gid != dir->info.owner.gid)
            mode &= ~02000U;
        *out = create_node(dir, name, mode);
        if (!*out)
            return AETHER_NO_MEMORY;
        assign_owner(*out, who);
        if (dir->inode && (status = volume_create(*out))) {
            orphan_node(*out);
            return status;
        }
        return AETHER_OK;
    }
    if ((method == TREE_REMOVE || method == TREE_REMOVE_AT) && !existing)
        return AETHER_NOT_FOUND;
    if (existing && !can_remove(existing, who))
        return AETHER_DENIED;
    if (existing && existing->mounted)
        return AETHER_BUSY;
    if (existing && (existing->source || existing->children))
        return existing->source ? AETHER_DENIED : AETHER_BUSY;
    if (method == TREE_REMOVE || method == TREE_REMOVE_AT) {
        if (((existing->info.mode & TREE_KIND) == TREE_DIRECTORY) != (arg != 0))
            return AETHER_WRONG_TYPE;
        if (existing->inode && (status = volume_remove(existing)))
            return status;
        orphan_node(existing);
        return AETHER_OK;
    }
    if (method != TREE_MOVE && method != TREE_MOVE_AT)
        return AETHER_NOT_SUPPORTED;
    if (flags & ~(TREE_RENAME_NOREPLACE | TREE_RENAME_EXCHANGE))
        return AETHER_INVALID;
    if (flags & TREE_RENAME_EXCHANGE)
        return AETHER_NOT_SUPPORTED;
    if ((flags & TREE_RENAME_NOREPLACE) && existing)
        return AETHER_EXISTS;
    struct node *node = by_id(arg);
    if (!node || !node->parent || node->source)
        return AETHER_DENIED;
    if (!tree_traverse(node, who) || !can_remove(node, who))
        return AETHER_DENIED;
    if (node->mounted || (node->volume && node->inode == AETHER_FS_ROOT))
        return AETHER_BUSY;
    if (node->volume != dir->volume)
        return AETHER_NOT_SUPPORTED;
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

int make_symlink(char *path, const char *target, struct aether_identity who) {
    return make_symlink_at(path, target, 0, who);
}

int make_symlink_at(char *path, const char *target, uint64_t directory,
                    struct aether_identity who) {
    if (!*target)
        return AETHER_INVALID;
    struct node *base = directory && path[0] != '/' ? by_id(directory) : root;
    if (!base)
        return AETHER_NOT_FOUND;
    if (!tree_traverse(base, who))
        return AETHER_DENIED;
    struct node *dir, *existing;
    char *name;
    int status = parent_of(path, who, base, &dir, &name);
    if (status)
        return status;
    if (!volume_writable(dir) ||
        !tree_permitted(&dir->info, who, TREE_EXECUTE | TREE_WRITE))
        return AETHER_DENIED;
    status = find_child(dir, name, &existing);
    if (status != AETHER_NOT_FOUND)
        return status ? status : AETHER_EXISTS;
    struct node *node = create_node(dir, name, TREE_LINK | 0777);
    if (!node)
        return AETHER_NO_MEMORY;
    assign_owner(node, who);
    node->info.size = strlen(target);
    node->target = copy_name(target, (size_t)node->info.size);
    status = node->target ? AETHER_OK : AETHER_NO_MEMORY;
    if (!status && dir->volume)
        status = volume_create(node);
    if (status)
        orphan_node(node);
    return status;
}

int mount_volume(aether_handle_t bus, char *path, const char *name) {
    struct node *dir, *point;
    int status = walk(root, path, true, (struct aether_identity){0}, &dir);
    if (status)
        return status;
    if (dir == root || (dir->volume && dir->inode == AETHER_FS_ROOT))
        return AETHER_BUSY;
    point = dir;
    if (uequal(volume_name(root), name))
        return AETHER_BUSY;
    for (struct mount *m = mounts; m; m = m->next)
        if (uequal(volume_name(m->root), name))
            return AETHER_BUSY;
    if ((point->info.mode & TREE_KIND) != TREE_DIRECTORY)
        return AETHER_WRONG_TYPE;
    struct mount *mount = umalloc(sizeof(*mount));
    if (!mount)
        return AETHER_NO_MEMORY;
    dir = create_node(NULL, point->name, TREE_DIRECTORY | 0755);
    if (!dir) {
        ufree(mount);
        return AETHER_NO_MEMORY;
    }
    status = volume_open(dir, bus, name);
    if (status) {
        dir->next = orphans;
        orphans = dir;
        ufree(mount);
        return status;
    }
    point->mounted = dir;
    dir->parent = point->parent;
    *mount = (struct mount){.next = mounts, .point = point, .root = dir};
    mounts = mount;
    return AETHER_OK;
}

static struct node *descend(struct node *node, const struct node *boundary) {
    if (node->children)
        return node->children;
    while (node != boundary && !node->next)
        node = node->parent;
    return node == boundary ? NULL : node->next;
}

int unmount_volume(char *path) {
    struct node *dir;
    int status = walk(root, path, true, (struct aether_identity){0}, &dir);
    if (status)
        return status;
    struct mount **link = &mounts;
    while (*link && (*link)->root != dir)
        link = &(*link)->next;
    if (!*link)
        return AETHER_NOT_FOUND;
    for (struct node *node = dir; node; node = descend(node, dir))
        if (node->mounted || (node->memory && aether_memory_busy(node->memory)))
            return AETHER_BUSY;
    for (struct node *node = orphans; node; node = node->next)
        if (node->volume == dir->volume && node->memory &&
            aether_memory_busy(node->memory))
            return AETHER_BUSY;
    status = volume_flush(dir);
    if (status)
        return status;
    struct mount *mount = *link;
    *link = mount->next;
    mount->point->mounted = NULL;
    struct volume *volume = dir->volume;
    struct node *node = dir;
    while (node) {
        if (node->children) {
            node = node->children;
            continue;
        }
        struct node *parent = node->parent;
        if (node == dir) {
            node->parent = NULL;
            node->next = orphans;
            orphans = node;
            node = NULL;
        } else {
            orphan_node(node);
            node = parent;
        }
    }
    reclaim_nodes();
    volume_close(volume);
    ufree(mount);
    return AETHER_OK;
}

int describe_mount(uint64_t after, char **path, const char **name,
                   uint64_t *id) {
    const struct node *point = root, *volume = root;
    if (after) {
        struct mount *next = NULL;
        for (struct mount *m = mounts; m && m->root->info.id > after;
             m = m->next)
            next = m;
        if (!next)
            return AETHER_NOT_FOUND;
        point = next->point;
        volume = next->root;
    }
    size_t length = 1;
    for (const struct node *p = point; p != root; p = p->parent) {
        if (__builtin_add_overflow(length, strlen(p->name) + 1, &length))
            return AETHER_LIMIT;
    }
    *path = umalloc(length + (point == root));
    if (!*path)
        return AETHER_NO_MEMORY;
    char *end = *path + length - 1;
    *end = 0;
    for (const struct node *p = point; p != root; p = p->parent) {
        size_t size = strlen(p->name);
        end -= size;
        memcpy(end, p->name, size);
        *--end = '/';
    }
    if (point == root)
        memcpy(*path, "/", 2);
    *id = volume->info.id;
    *name = volume_name(volume);
    return AETHER_OK;
}

int tree_space(const struct node *node, struct aether_fs_space *space) {
    if (node->volume)
        return volume_space(node, space);
    struct aether_kernel_info info;
    int64_t result =
        aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info));
    if (result != sizeof(info))
        return result < 0 ? (int)result : AETHER_FAULT;
    *space = (struct aether_fs_space){.block_size = info.page_size,
                                      .blocks = info.total_pages,
                                      .free_blocks = info.available_pages};
    return AETHER_OK;
}

int flush_tree(void) {
    int status = volume_flush(root);
    for (struct mount *m = mounts; m && !status; m = m->next)
        status = volume_flush(m->root);
    return status;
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
        status =
            parent_of(path, (struct aether_identity){0}, root, &dir, &name);
        if (status)
            return status;
        struct node *node = create_node(dir, name, entry.mode);
        ufree(path);
        if (!node)
            return AETHER_NO_MEMORY;
        node->source = entry.data;
        node->info.size = entry.size;
        node->info.modified = entry.modified;
        node->info.owner = (struct aether_identity){entry.uid, entry.gid};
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
    if (node->source || !volume_writable(node) ||
        (node->info.mode & TREE_KIND) != TREE_REGULAR)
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
    if (writable && (node->source || !volume_writable(node)))
        return AETHER_DENIED;
    size_t size = rounded(node->info.size);
    if (!size)
        return AETHER_LIMIT;
    if (writable && (node->info.mode & TREE_KIND) == TREE_LINK)
        return AETHER_DENIED;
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
        if (node->target || node->inode) {
            int status =
                node->target
                    ? aether_memory_write(node->memory, 0, node->target,
                                          (size_t)node->info.size)
                    : volume_load(node);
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
