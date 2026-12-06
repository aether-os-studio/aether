#include "nodes.h"
#include "credential.h"
#include "files.h"
#include "uevent.h"
#include <aether/info.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

static const char acl_name[] = "system.posix_acl_access";

/* Linux's version 2 access ACL xattr layout, in little-endian order on
 * Aether's supported architectures. */
enum acl_tag {
    ACL_USER_OBJ = 0x01,
    ACL_USER = 0x02,
    ACL_GROUP_OBJ = 0x04,
    ACL_GROUP = 0x08,
    ACL_MASK = 0x10,
    ACL_OTHER = 0x20,
};

struct acl_entry {
    uint16_t tag;
    uint16_t permissions;
    uint32_t id;
};

struct posix_acl {
    uint32_t version;
    struct acl_entry entries[];
};

/* A node is one entry of an in-memory filesystem: a directory, a regular file
 * whose bytes are one block of the room files are kept in, or a device that
 * names a driver or the server itself. */
struct posix_node {
    uint64_t identifier;
    uint64_t size;
    uint64_t capacity;
    uint64_t modified;
    uint64_t device;
    /* The directory that holds a name for this node, or zero for the root of
     * a mount, which is named by the mount and not by a directory. */
    uint64_t parent;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    aether_handle_t memory;
    /* How many things hold this node: the names leading to it and the
     * descriptors open on it. */
    /* Counters and not fields: a node is held by every open file description of
     * it and by every name leading to it, and the turns that let those go are
     * the programs that hold them. */
    _Atomic uint32_t references;
    _Atomic uint32_t names;
    /* The names inside it. */
    struct posix_name *entries;
    struct posix_acl *acl;
    size_t acl_size;
};

/* A name inside a directory: what it leads to, and the name. */
struct posix_name {
    struct posix_name *next;
    uint64_t child;
    char text[AETHER_POSIX_NAME_MAX];
};

/* Where one mount of this filesystem answers. */
struct posix_node_mount {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_mount_names names;
    uint64_t root;
    /* A devtmpfs publishes the devices the server knows about: it is not
     * somewhere a program can put a file of its own, and it is where a device
     * that appears after the mount was made is published. */
    bool devices;
};

/* Every node there is, by the number it was given. */
static struct posix_node **nodes;
static uint64_t nodes_capacity;

/* The table, the numbers handed out for it, and the blocks files are served out
 * of -- everything this filesystem has that is not inside one node or one
 * mount. */
static struct ulock nodes_lock;

/* The mounts of this filesystem, in a pool rather than a table of fixed length:
 * how many there are is what the programs on the machine mount, and a number
 * written into the binary is a mount somebody was told they could not make. */
#define NODE_MOUNT_CHUNK 4U
static struct session_pool mount_pool = {.live = NULL,
                                         .free = NULL,
                                         .table = NULL,
                                         .table_capacity = 0,
                                         .next_id = 0,
                                         .id_limit = (size_t)-1,
                                         .element_size =
                                             sizeof(struct posix_node_mount),
                                         .chunk = NODE_MOUNT_CHUNK,
                                         .live_count = 0};

/* The devices a devtmpfs publishes. */
#define PUBLISHED_CHUNK 8U
static struct session_pool published_pool = {.live = NULL,
                                             .free = NULL,
                                             .table = NULL,
                                             .table_capacity = 0,
                                             .next_id = 0,
                                             .id_limit = (size_t)-1,
                                             .element_size =
                                                 sizeof(struct posix_device),
                                             .chunk = PUBLISHED_CHUNK,
                                             .live_count = 0};

static _Atomic uint64_t blocks_used;
static uint64_t next_identifier;
static void block_release(aether_handle_t memory, size_t capacity);

static uint64_t now(void) {
    int64_t seconds = aether_clock(AETHER_CLOCK_RTC);
    return seconds < 0 ? 0 : (uint64_t)seconds;
}

static bool is_directory(const struct posix_node *node) {
    return (node->mode & 0170000U) == 0040000U;
}

/* Whether a number is one this filesystem handed out, without looking for it.
 */
static bool ours(uint64_t identifier) {
    return (identifier >> 40) == (POSIX_NODE_IDENTIFIER_BASE >> 40);
}

/* Where the number of a node is in the table. */
static uint64_t node_slot(uint64_t identifier) {
    return identifier - POSIX_NODE_IDENTIFIER_BASE - 1;
}

/* The lookup itself, for a caller that is already holding `nodes_lock` -- and
 * for `posix_nodes_hold`, which has to look a node up and take a holding on it
 * as one step, because a node found and then held is a node that may have been
 * given back in between. */
static struct posix_node *node_lookup(uint64_t identifier) {
    if (identifier == 0 || !ours(identifier))
        return NULL;
    uint64_t slot = node_slot(identifier);
    if (slot >= nodes_capacity)
        return NULL;
    return nodes[slot];
}

static struct posix_node *node_for(uint64_t identifier) {
    ulock_lock(&nodes_lock);
    struct posix_node *node = node_lookup(identifier);
    ulock_unlock(&nodes_lock);
    return node;
}

static void node_entry(const struct posix_node *node,
                       struct aether_archive_entry *entry);
static bool node_claim(struct posix_node *node);

/* Everything a node holds is given up and its room goes back. */
static void node_free(struct posix_node *node) {
    /* Names inside it hold the nodes they lead to, so they go first: a
     * directory that is being let go of with names still in it -- which is what
     * a mount that failed to be made looks like -- gives those nodes back
     * before it gives itself back. */
    while (node->entries != NULL) {
        struct posix_name *entry = node->entries;
        node->entries = entry->next;
        struct posix_node *child = node_for(entry->child);
        if (child != NULL) {
            /* The name and the holding it carried go together, as one step on
             * the child's count: see `node_claim`. */
            ulock_lock(&nodes_lock);
            if (child->names != 0)
                atomic_fetch_sub_explicit(&child->names, 1,
                                          memory_order_relaxed);
            bool ended = node_claim(child);
            ulock_unlock(&nodes_lock);
            if (ended)
                node_free(child);
        }
        ufree(entry);
    }
    if (node->memory != 0)
        block_release(node->memory, node->capacity);
    ufree(node->acl);
    ufree(node);
}

/* Take one holding off a node and say whether that was the last one, with the
 * node taken out of the table in the same step. */
static bool node_claim(struct posix_node *node) {
    uint32_t previous =
        atomic_fetch_sub_explicit(&node->references, 1, memory_order_acq_rel);
    if (previous == 1) {
        uint64_t slot = node_slot(node->identifier);
        if (slot < nodes_capacity)
            nodes[slot] = NULL;
        return true;
    }
    /* A put with nothing held is one too many, and the count must not be left
     * below zero for it: zero is what says the node has ended. */
    if (previous == 0)
        atomic_fetch_add_explicit(&node->references, 1, memory_order_relaxed);
    return false;
}

/* Let a node go, freeing it when nothing holds it any more. */
static void node_put(struct posix_node *node) {
    ulock_lock(&nodes_lock);
    bool ended = node_claim(node);
    ulock_unlock(&nodes_lock);
    if (ended)
        node_free(node);
}

/* The same, for a caller that has nothing but the number: the lookup and the
 * taking are one step, because a node found by number and then let go is a node
 * another turn may have given back in between -- which would be a holding taken
 * off memory that is somebody else's now. */
static void node_release_by_number(uint64_t identifier) {
    ulock_lock(&nodes_lock);
    struct posix_node *node = node_lookup(identifier);
    bool ended = node != NULL && node_claim(node);
    ulock_unlock(&nodes_lock);
    if (ended)
        node_free(node);
}

static void node_hold(struct posix_node *node) {
    atomic_fetch_add_explicit(&node->references, 1, memory_order_relaxed);
}

/* Room in the table for the numbers up to `wanted`. */
static int node_grow(uint64_t wanted) {
    if (wanted <= nodes_capacity)
        return AETHER_OK;
    uint64_t capacity = nodes_capacity == 0 ? 1024 : nodes_capacity;
    while (capacity < wanted) {
        if (capacity > UINT64_MAX / 2)
            return AETHER_LIMIT;
        capacity *= 2;
    }
    if (capacity > UINT64_MAX / sizeof(*nodes))
        return AETHER_LIMIT;
    struct posix_node **grown =
        urealloc(nodes, (size_t)capacity * sizeof(*grown));
    if (grown == NULL)
        return AETHER_LIMIT;
    memset(grown + nodes_capacity, 0,
           (size_t)(capacity - nodes_capacity) * sizeof(*grown));
    nodes = grown;
    nodes_capacity = capacity;
    return AETHER_OK;
}

/* A node with one holding on it, which is the caller's own. */
static struct posix_node *node_make(uint32_t mode, struct posix_owner owner,
                                    uint64_t parent) {
    /* The number, the room for it in the table and the table entry are one
     * step: two turns making a file at once would otherwise take the same
     * number, or both grow a table that only one of them reallocated -- leaving
     * the other writing into freed memory. */
    struct posix_node *node = umalloc(sizeof(*node));
    if (node == NULL)
        return NULL;
    /* Asked before the lock rather than inside it: it is a call to the kernel,
     * and this lock is held for a handful of loads by everything else. */
    uint64_t modified = now();
    ulock_lock(&nodes_lock);
    if (next_identifier == UINT64_MAX) {
        ulock_unlock(&nodes_lock);
        ufree(node);
        return NULL;
    }
    *node = (struct posix_node){.mode = mode,
                                .uid = owner.uid,
                                .gid = owner.gid,
                                .identifier = POSIX_NODE_IDENTIFIER_BASE +
                                              ++next_identifier,
                                .modified = modified,
                                .parent = parent,
                                .references = 1};
    uint64_t slot = node_slot(node->identifier);
    if (node_grow(slot + 1) != AETHER_OK) {
        ulock_unlock(&nodes_lock);
        ufree(node);
        return NULL;
    }
    nodes[slot] = node;
    ulock_unlock(&nodes_lock);
    return node;
}

/* A name for `child` inside `directory`. */
static struct posix_name *name_add(struct posix_node *directory,
                                   struct posix_node *child, const char *text) {
    size_t length = strlen(text);
    if (length == 0 || length >= AETHER_POSIX_NAME_MAX)
        return NULL;
    struct posix_name *entry = umalloc(sizeof(*entry));
    if (entry == NULL)
        return NULL;
    entry->child = child->identifier;
    memcpy(entry->text, text, length + 1);
    entry->next = directory->entries;
    directory->entries = entry;
    atomic_fetch_add_explicit(&child->names, 1, memory_order_relaxed);
    node_hold(child);
    return entry;
}

/* Take a name away, letting go of what it led to. */
static void name_drop(struct posix_node *directory, struct posix_name *entry) {
    struct posix_name **link = &directory->entries;
    while (*link != NULL && *link != entry)
        link = &(*link)->next;
    if (*link == NULL)
        return;
    *link = entry->next;
    /* The name and the holding it carried go together, as one step on the
     * child's count: see `node_claim`. */
    ulock_lock(&nodes_lock);
    struct posix_node *child = node_lookup(entry->child);
    bool ended = false;
    if (child != NULL) {
        if (child->names != 0)
            atomic_fetch_sub_explicit(&child->names, 1, memory_order_relaxed);
        ended = node_claim(child);
    }
    ulock_unlock(&nodes_lock);
    if (ended)
        node_free(child);
    ufree(entry);
}

static struct posix_name *name_of(const struct posix_node *directory,
                                  const char *text) {
    for (struct posix_name *entry = directory->entries; entry != NULL;
         entry = entry->next) {
        const char *candidate = entry->text;
        size_t position = 0;
        while (candidate[position] != 0 &&
               candidate[position] == text[position])
            ++position;
        if (candidate[position] == text[position])
            return entry;
    }
    return NULL;
}

static int block_alloc(aether_handle_t *result) {
    int64_t memory = aether_memory_create(POSIX_NODE_BLOCK,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    atomic_fetch_add_explicit(&blocks_used, 1, memory_order_relaxed);
    *result = (aether_handle_t)memory;
    return AETHER_OK;
}

/* Give a block back, and with it the room behind it. */
static void block_release(aether_handle_t memory, size_t capacity) {
    (void)aether_destroy_handle(memory);
    atomic_fetch_sub_explicit(&blocks_used, capacity / POSIX_NODE_BLOCK,
                              memory_order_relaxed);
}

static int node_reserve(struct posix_node *node, uint64_t length) {
    if (length <= node->capacity)
        return AETHER_OK;
    size_t capacity = node->capacity ? node->capacity : POSIX_NODE_BLOCK;
    while (capacity < length) {
        if (capacity > SIZE_MAX / 2)
            return AETHER_NO_SPACE;
        capacity *= 2;
    }
    if (node->memory == 0) {
        int result = block_alloc(&node->memory);
        if (result != AETHER_OK)
            return result;
        node->capacity = POSIX_NODE_BLOCK;
        if (capacity == POSIX_NODE_BLOCK)
            return AETHER_OK;
    }
    int result = aether_memory_resize(node->memory, capacity);
    if (result != AETHER_OK)
        return result;
    atomic_fetch_add_explicit(&blocks_used,
                              (capacity - node->capacity) / POSIX_NODE_BLOCK,
                              memory_order_relaxed);
    node->capacity = capacity;
    return AETHER_OK;
}

/* The mode a node reports is its own and its link count is not: a link count is
 * a fact about the directory entries that lead here, and it is counted when it
 * is asked for rather than kept in step as names come and go. */
static void node_entry(const struct posix_node *node,
                       struct aether_archive_entry *entry) {
    uint32_t links = node->names;
    if (is_directory(node)) {
        /* A directory is named by itself and by the `.` inside it, and then by
         * each directory below it: a name for a directory is a link to it, and
         * a name for a file is not. */
        links = 2;
        for (const struct posix_name *name = node->entries; name != NULL;
             name = name->next) {
            const struct posix_node *child = node_for(name->child);
            if (child != NULL && is_directory(child))
                ++links;
        }
    }
    *entry = (struct aether_archive_entry){.name = NULL,
                                           .data = NULL,
                                           .size = (size_t)node->size,
                                           .mode = node->mode,
                                           .uid = node->uid,
                                           .gid = node->gid,
                                           .links = links,
                                           .modified = (uint32_t)node->modified,
                                           .identifier = node->identifier,
                                           .device = node->device};
}

/* Split a path into the directory holding it and the name it has there. */
static int split(const char *path, char *parent, size_t capacity, char *name,
                 size_t name_capacity) {
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/')
        --length;
    size_t index = length;
    while (index > 0 && path[index - 1] != '/')
        --index;
    size_t name_length = length - index;
    if (name_length == 0 || name_length >= name_capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(name, path + index, name_length);
    name[name_length] = 0;
    size_t parent_length = index > 1 ? index - 1 : 1;
    if (parent_length >= capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(parent, path, parent_length);
    parent[parent_length] = 0;
    return AETHER_OK;
}

static int mount_lookup(void *context, const char *path,
                        struct aether_archive_entry *entry) {
    const struct posix_node_mount *mount = context;
    /* What is left of the path after the name this mount answers under, which
     * is where the walk into its own tree starts. */
    const char *cursor = posix_vfs_name_relative(&mount->names, path);
    if (cursor == NULL)
        return AETHER_NOT_FOUND;
    struct posix_node *current = node_for(mount->root);
    if (current == NULL)
        return AETHER_NOT_FOUND;
    while (*cursor == '/')
        ++cursor;
    char component[AETHER_POSIX_NAME_MAX];
    while (*cursor != 0) {
        const char *end = cursor;
        while (*end != 0 && *end != '/')
            ++end;
        size_t length = (size_t)(end - cursor);
        if (length >= AETHER_POSIX_NAME_MAX)
            return AETHER_POSIX_NAME_TOO_LONG;
        memcpy(component, cursor, length);
        component[length] = 0;
        const struct posix_name *found = name_of(current, component);
        if (found == NULL)
            return AETHER_NOT_FOUND;
        /* The name holds what it leads to, so the node is there to be found: a
         * name whose node had gone would be a name this filesystem made and
         * then failed to give back. */
        current = node_for(found->child);
        if (current == NULL)
            return AETHER_NOT_FOUND;
        cursor = end;
        while (*cursor == '/')
            ++cursor;
    }
    node_entry(current, entry);
    return AETHER_OK;
}

/* Where a read of a directory has got to: the names of a directory are a list
 * with one order, and the count of how many have been handed over is enough to
 * find the next one again. */
static int mount_next(void *context, const char *path, uint64_t *position,
                      struct aether_archive_entry *entry,
                      char name[AETHER_POSIX_NAME_MAX]) {
    struct aether_archive_entry directory;
    int result = mount_lookup(context, path, &directory);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    const struct posix_node *node = node_for(directory.identifier);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    const struct posix_name *found = node->entries;
    for (uint64_t skip = 0; skip < *position && found != NULL; ++skip)
        found = found->next;
    if (found == NULL)
        return AETHER_NOT_FOUND;
    const struct posix_node *child = node_for(found->child);
    if (child == NULL)
        return AETHER_NOT_FOUND;
    ++*position;
    memcpy(name, found->text, strlen(found->text) + 1);
    node_entry(child, entry);
    return AETHER_OK;
}

/* Whether a name can be made in a mount, and whether one can be taken away. */
static int mount_create(void *context, const char *path, uint32_t mode,
                        struct posix_owner owner,
                        struct aether_archive_entry *entry) {
    char parent[AETHER_POSIX_PATH_MAX];
    char name[AETHER_POSIX_NAME_MAX];
    int result = split(path, parent, sizeof(parent), name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    struct aether_archive_entry directory;
    result = mount_lookup(context, parent, &directory);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    struct posix_node *holder = node_for(directory.identifier);
    if (holder == NULL)
        return AETHER_NOT_FOUND;
    if (name_of(holder, name) != NULL)
        return AETHER_EXISTS;
    struct posix_node *node = node_make(mode, owner, holder->identifier);
    /* The memory is the machine's, so running out of it is the one reason a
     * name cannot be made. */
    if (node == NULL)
        return AETHER_LIMIT;
    if (name_add(holder, node, name) == NULL) {
        node_put(node);
        return AETHER_LIMIT;
    }
    node_entry(node, entry);
    /* The name holds it now, and the holding this call was given goes. */
    node_put(node);
    return AETHER_OK;
}

/* A second name for a node that already has one. */
static int mount_link(void *context, uint64_t source, const char *path,
                      struct aether_archive_entry *entry) {
    char parent[AETHER_POSIX_PATH_MAX];
    char name[AETHER_POSIX_NAME_MAX];
    int result = split(path, parent, sizeof(parent), name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    struct posix_node *node = node_for(source);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    if ((node->mode & 0170000U) == 0040000U)
        return AETHER_POSIX_PERMISSION;
    struct aether_archive_entry directory;
    result = mount_lookup(context, parent, &directory);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    struct posix_node *holder = node_for(directory.identifier);
    if (holder == NULL)
        return AETHER_NOT_FOUND;
    /* The name is what must be free. */
    if (name_of(holder, name) != NULL)
        return AETHER_EXISTS;
    /* The name takes its own holding on the node as it is made -- see
     * `name_add` -- so there is nothing for this call to give back. */
    if (name_add(holder, node, name) == NULL)
        return AETHER_LIMIT;
    node_entry(node, entry);
    return AETHER_OK;
}

static int mount_mknod(void *context, const char *path, uint32_t mode,
                       uint64_t device, struct posix_owner owner,
                       struct aether_archive_entry *entry) {
    char parent[AETHER_POSIX_PATH_MAX];
    char name[AETHER_POSIX_NAME_MAX];
    int result = split(path, parent, sizeof(parent), name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    struct aether_archive_entry directory;
    result = mount_lookup(context, parent, &directory);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    struct posix_node *holder = node_for(directory.identifier);
    if (holder == NULL)
        return AETHER_NOT_FOUND;
    if (!is_directory(holder))
        return AETHER_POSIX_NOT_DIRECTORY;
    if (name_of(holder, name) != NULL)
        return AETHER_EXISTS;
    struct posix_node *node = node_make(mode, owner, holder->identifier);
    if (node == NULL)
        return AETHER_LIMIT;
    node->device = device;
    if (name_add(holder, node, name) == NULL) {
        node_put(node);
        return AETHER_LIMIT;
    }
    node_entry(node, entry);
    node_put(node);
    return AETHER_OK;
}

static int mount_unlink(void *context, const char *path, bool directory) {
    char parent[AETHER_POSIX_PATH_MAX];
    char name[AETHER_POSIX_NAME_MAX];
    int result = split(path, parent, sizeof(parent), name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    struct aether_archive_entry holding;
    result = mount_lookup(context, parent, &holding);
    if (result != AETHER_OK)
        return result;
    struct posix_node *holder = node_for(holding.identifier);
    if (holder == NULL)
        return AETHER_NOT_FOUND;
    struct posix_name *found = name_of(holder, name);
    if (found == NULL)
        return AETHER_NOT_FOUND;
    struct posix_node *node = node_for(found->child);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    if (is_directory(node)) {
        if (!directory)
            return AETHER_POSIX_IS_DIRECTORY;
        /* A directory that still has names in it is not one to remove: the
         * names lead to nodes, and a node whose only name was inside a
         * directory that was itself removed would be a file nothing can reach.
         */
        if (node->entries != NULL)
            return AETHER_POSIX_NOT_EMPTY;
    } else if (directory) {
        return AETHER_POSIX_NOT_DIRECTORY;
    }
    name_drop(holder, found);
    return AETHER_OK;
}

/* A name that points somewhere else instead of holding bytes of its own. */
static int mount_symlink(void *context, const char *path, const char *target,
                         struct posix_owner owner,
                         struct aether_archive_entry *entry) {
    char parent[AETHER_POSIX_PATH_MAX];
    char name[AETHER_POSIX_NAME_MAX];
    int result = split(path, parent, sizeof(parent), name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    size_t length = strlen(target);
    /* A target is a path, and a path this system cannot hold is not one to
     * write into a file that says it is. */
    if (length == 0 || length >= AETHER_POSIX_PATH_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;
    struct aether_archive_entry directory;
    result = mount_lookup(context, parent, &directory);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    struct posix_node *holder = node_for(directory.identifier);
    if (holder == NULL)
        return AETHER_NOT_FOUND;
    if (name_of(holder, name) != NULL)
        return AETHER_EXISTS;
    /* The mode a link carries is the one Linux gives one: every permission bit
     * set, and none of them meaning anything, because nothing is ever done to a
     * link but read and removed. */
    struct posix_node *node = node_make(0120777U, owner, holder->identifier);
    if (node == NULL)
        return AETHER_LIMIT;
    if (node_reserve(node, length) != AETHER_OK) {
        node_put(node);
        return AETHER_LIMIT;
    }
    result = aether_memory_write(node->memory, 0, target, length);
    if (result != AETHER_OK) {
        node_put(node);
        return result;
    }
    node->size = length;
    if (name_add(holder, node, name) == NULL) {
        node_put(node);
        return AETHER_LIMIT;
    }
    node_entry(node, entry);
    /* The name holds it now, and the holding this call was given goes. */
    node_put(node);
    return AETHER_OK;
}

/* Give an entry a different name, in the same filesystem or another directory
 * of it. */
static int mount_rename(void *context, const char *from, const char *to) {
    char source_parent[AETHER_POSIX_PATH_MAX];
    char source_name[AETHER_POSIX_NAME_MAX];
    char target_parent[AETHER_POSIX_PATH_MAX];
    char target_name[AETHER_POSIX_NAME_MAX];
    int result = split(from, source_parent, sizeof(source_parent), source_name,
                       sizeof(source_name));
    if (result != AETHER_OK)
        return result;
    result = split(to, target_parent, sizeof(target_parent), target_name,
                   sizeof(target_name));
    if (result != AETHER_OK)
        return result;
    struct aether_archive_entry source_holding;
    struct aether_archive_entry target_holding;
    result = mount_lookup(context, source_parent, &source_holding);
    if (result != AETHER_OK)
        return result;
    result = mount_lookup(context, target_parent, &target_holding);
    if (result != AETHER_OK)
        return result;
    struct posix_node *holder = node_for(source_holding.identifier);
    struct posix_node *destination = node_for(target_holding.identifier);
    if (holder == NULL || destination == NULL)
        return AETHER_NOT_FOUND;
    struct posix_name *found = name_of(holder, source_name);
    if (found == NULL)
        return AETHER_NOT_FOUND;
    struct posix_node *node = node_for(found->child);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    /* The name it is going to may be taken. */
    struct posix_name *existing = name_of(destination, target_name);
    if (existing != NULL) {
        struct posix_node *displaced = node_for(existing->child);
        if (displaced == node)
            return AETHER_OK;
        if (displaced != NULL && is_directory(displaced)) {
            if (!is_directory(node))
                return AETHER_POSIX_IS_DIRECTORY;
            if (displaced->entries != NULL)
                return AETHER_POSIX_NOT_EMPTY;
        } else if (is_directory(node)) {
            return AETHER_POSIX_NOT_DIRECTORY;
        }
        name_drop(destination, existing);
    }
    /* The new name goes on before the old one comes off. */
    if (name_add(destination, node, target_name) == NULL)
        return AETHER_LIMIT;
    name_drop(holder, found);
    node->parent = destination->identifier;
    return AETHER_OK;
}

static bool mount_owns(void *context, uint64_t identifier) {
    (void)context;
    return node_for(identifier) != NULL;
}

/* Read bytes back out of a file's block. */
static int mount_read(void *context, uint64_t identifier, uint64_t offset,
                      aether_handle_t memory, uint64_t memory_offset,
                      size_t length, size_t *actual) {
    (void)context;
    struct posix_node *node = node_for(identifier);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    uint32_t type = node->mode & 0170000U;
    if (type == 0040000U)
        return AETHER_POSIX_IS_DIRECTORY;
    /* A device node holds no bytes of its own: what a read of one is belongs
     * to the driver behind it, and this filesystem is not that driver. */
    if (type != 0100000U)
        return AETHER_POSIX_NO_DEVICE;
    *actual = 0;
    if (length == 0 || offset >= node->size)
        return AETHER_OK;
    size_t available = (size_t)(node->size - offset);
    if (length > available)
        length = available;
    int result = AETHER_OK;
    if (node->memory != 0) {
        result = aether_memory_copy(node->memory, offset, memory, memory_offset,
                                    length);
    } else {
        static const uint8_t zeros[256];
        for (size_t copied = 0; copied < length;) {
            size_t count = length - copied;
            if (count > sizeof(zeros))
                count = sizeof(zeros);
            result = aether_memory_write(memory, memory_offset + copied, zeros,
                                         count);
            if (result != AETHER_OK)
                break;
            copied += count;
        }
    }
    if (result != AETHER_OK)
        return result;
    *actual = length;
    return AETHER_OK;
}

static int mount_write(void *context, const struct posix_process *process,
                       uint64_t identifier, uint64_t offset,
                       aether_handle_t memory, uint64_t memory_offset,
                       size_t length, size_t *actual) {
    (void)context;
    (void)process;
    struct posix_node *node = node_for(identifier);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    uint32_t type = node->mode & 0170000U;
    if (type == 0040000U)
        return AETHER_POSIX_IS_DIRECTORY;
    if (type != 0100000U)
        return AETHER_POSIX_NO_DEVICE;
    if (length == 0 || offset > SIZE_MAX - length) {
        *actual = 0;
        return length == 0 ? AETHER_OK : AETHER_NO_SPACE;
    }
    int result = node_reserve(node, offset + length);
    if (result != AETHER_OK) {
        *actual = 0;
        return result;
    }
    int copied =
        aether_memory_copy(memory, memory_offset, node->memory, offset, length);
    if (copied != AETHER_OK) {
        *actual = 0;
        return copied;
    }
    if (offset + length > node->size)
        node->size = offset + length;
    node->modified = now();
    *actual = length;
    return AETHER_OK;
}

static size_t acl_count(size_t size) {
    return (size - sizeof(struct posix_acl)) / sizeof(struct acl_entry);
}

static const struct acl_entry *acl_skip_ids(const struct acl_entry *entry,
                                            const struct acl_entry *end,
                                            uint16_t tag) {
    uint32_t previous = 0;
    for (bool first = true; entry != end && entry->tag == tag; ++entry) {
        if (entry->id == UINT32_MAX || (!first && entry->id <= previous))
            return NULL;
        first = false;
        previous = entry->id;
    }
    return entry;
}

static int acl_mode(const struct posix_acl *acl, size_t size, uint32_t *mode) {
    const struct acl_entry *first = acl->entries;
    const struct acl_entry *end = first + acl_count(size);
    if (acl->version != 2 || first->tag != ACL_USER_OBJ ||
        end[-1].tag != ACL_OTHER)
        return AETHER_INVALID;
    for (const struct acl_entry *entry = first; entry != end; ++entry)
        if (entry->permissions > 7)
            return AETHER_INVALID;
    const struct acl_entry *group = acl_skip_ids(first + 1, end, ACL_USER);
    if (group == NULL || group == end || group->tag != ACL_GROUP_OBJ)
        return AETHER_INVALID;
    const struct acl_entry *mask = acl_skip_ids(group + 1, end, ACL_GROUP);
    if (mask == NULL)
        return AETHER_INVALID;
    if (mask == end - 2 && mask->tag == ACL_MASK)
        group = mask;
    else if (end - first != 3 || mask != end - 1)
        return AETHER_INVALID;
    *mode = ((uint32_t)first->permissions << 6) |
            ((uint32_t)group->permissions << 3) | end[-1].permissions;
    return AETHER_OK;
}

static bool acl_allowed(const struct posix_node *node,
                        const struct posix_file_identity *identity,
                        uint32_t access) {
    if (identity->uid == node->uid)
        return ((node->mode >> 6) & access) == access;
    const struct acl_entry *end =
        node->acl->entries + acl_count(node->acl_size);
    bool group_matched = false, group_allowed = false;
    uint32_t mask = (node->mode >> 3) & 7U;
    for (const struct acl_entry *entry = node->acl->entries + 1; entry != end;
         ++entry) {
        if (entry->tag == ACL_USER && entry->id == identity->uid)
            return (entry->permissions & mask & access) == access;
        if ((entry->tag == ACL_GROUP_OBJ &&
             posix_file_identity_group(identity, node->gid)) ||
            (entry->tag == ACL_GROUP &&
             posix_file_identity_group(identity, entry->id))) {
            group_matched = true;
            group_allowed |= (entry->permissions & mask & access) == access;
        }
    }
    return group_matched ? group_allowed : (node->mode & access) == access;
}

bool posix_nodes_access(const struct posix_file_identity *identity,
                        uint64_t identifier, uint32_t access, bool *allowed) {
    if (!ours(identifier))
        return false;
    ulock_lock(&nodes_lock);
    const struct posix_node *node = node_lookup(identifier);
    *allowed = false;
    if (node != NULL && node->acl != NULL)
        *allowed = acl_allowed(node, identity, access);
    else if (node != NULL) {
        unsigned int shift = identity->uid == node->uid ? 6
                             : posix_file_identity_group(identity, node->gid)
                                 ? 3
                                 : 0;
        *allowed = ((node->mode >> shift) & access) == access;
    }
    ulock_unlock(&nodes_lock);
    return true;
}

static int acl_output(const void *value, size_t length, aether_handle_t memory,
                      size_t offset, size_t size, uint64_t *actual) {
    if (size != 0 && size < length)
        return AETHER_POSIX_RANGE;
    *actual = length;
    return size == 0 || length == 0
               ? AETHER_OK
               : aether_memory_write(memory, offset, value, length);
}

int posix_nodes_xattr(const struct posix_process *process, uint64_t identifier,
                      uint32_t operation, const char *name, uint32_t flags,
                      aether_handle_t memory, size_t offset, size_t size,
                      uint64_t *actual) {
    if (!ours(identifier) ||
        (name != NULL && (strlen(name) != sizeof(acl_name) - 1U ||
                          memcmp(name, acl_name, sizeof(acl_name)) != 0)))
        return AETHER_POSIX_NOT_SUPPORTED;
    struct posix_acl *replacement = NULL;
    uint32_t permissions = 0;
    if (operation == AETHER_POSIX_SETXATTR) {
        if (size < sizeof(*replacement) + 3 * sizeof(struct acl_entry) ||
            (size - sizeof(*replacement)) % sizeof(struct acl_entry) != 0)
            return AETHER_INVALID;
        replacement = umalloc(size);
        if (replacement == NULL)
            return AETHER_NO_MEMORY;
        int result = aether_memory_read(memory, offset, replacement, size);
        if (result == AETHER_OK)
            result = acl_mode(replacement, size, &permissions);
        if (result != AETHER_OK) {
            ufree(replacement);
            return result;
        }
        /* A base ACL is fully represented by the inode's mode. */
        if (acl_count(size) == 3) {
            ufree(replacement);
            replacement = NULL;
        }
    }

    uint64_t modified = now();
    ulock_lock(&nodes_lock);
    struct posix_node *node = node_lookup(identifier);
    int result = AETHER_OK;
    if (node == NULL)
        result = AETHER_NOT_FOUND;
    else if (operation == AETHER_POSIX_LISTXATTR)
        result = acl_output(acl_name, node->acl == NULL ? 0 : sizeof(acl_name),
                            memory, offset, size, actual);
    else if ((node->mode & 0170000U) == 0120000U)
        result = AETHER_POSIX_NOT_SUPPORTED;
    else if (operation == AETHER_POSIX_GETXATTR)
        result = node->acl == NULL ? AETHER_POSIX_NO_DATA
                                   : acl_output(node->acl, node->acl_size,
                                                memory, offset, size, actual);
    else if (process->euid != node->uid &&
             !posix_capable(process, AETHER_POSIX_CAP_FOWNER))
        result = AETHER_POSIX_PERMISSION;
    else if (node->acl == NULL && (operation == AETHER_POSIX_REMOVEXATTR ||
                                   flags == AETHER_POSIX_XATTR_REPLACE))
        result = AETHER_POSIX_NO_DATA;
    else if (node->acl != NULL && flags == AETHER_POSIX_XATTR_CREATE)
        result = AETHER_EXISTS;
    else {
        struct posix_acl *old = node->acl;
        node->acl = replacement;
        node->acl_size = replacement == NULL ? 0 : size;
        replacement = old;
        if (operation == AETHER_POSIX_SETXATTR) {
            node->mode = (node->mode & ~0777U) | permissions;
            if (!posix_credential_group(process, node->gid) &&
                !posix_capable(process, AETHER_POSIX_CAP_FSETID))
                node->mode &= ~02000U;
        }
        node->modified = modified;
    }
    ulock_unlock(&nodes_lock);
    ufree(replacement);
    return result;
}

static int mount_chmod(void *context, uint64_t identifier, uint32_t mode) {
    (void)context;
    uint64_t modified = now();
    ulock_lock(&nodes_lock);
    struct posix_node *node = node_lookup(identifier);
    if (node == NULL) {
        ulock_unlock(&nodes_lock);
        return AETHER_NOT_FOUND;
    }
    if (node->acl != NULL) {
        struct acl_entry *entries = node->acl->entries;
        size_t count = acl_count(node->acl_size);
        entries[0].permissions = (mode >> 6) & 7U;
        entries[count - 2].permissions = (mode >> 3) & 7U;
        entries[count - 1].permissions = mode & 7U;
    }
    node->mode = (node->mode & 0170000U) | (mode & 07777U);
    node->modified = modified;
    ulock_unlock(&nodes_lock);
    return AETHER_OK;
}

static int mount_chown(void *context, uint64_t identifier, uint32_t uid,
                       uint32_t gid) {
    (void)context;
    uint64_t modified = now();
    ulock_lock(&nodes_lock);
    struct posix_node *node = node_lookup(identifier);
    if (node == NULL) {
        ulock_unlock(&nodes_lock);
        return AETHER_NOT_FOUND;
    }
    /* The owner and nothing else: the mode is not part of who a file belongs
     * to, and a chown that changed one would be a chmod wearing the wrong name.
     */
    node->uid = uid;
    node->gid = gid;
    node->modified = modified;
    ulock_unlock(&nodes_lock);
    return AETHER_OK;
}

static int mount_utimens(void *context, uint64_t identifier,
                         const int64_t times[4]) {
    (void)context;
    struct posix_node *node = node_for(identifier);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    if (times[3] != AETHER_POSIX_UTIME_OMIT)
        node->modified =
            times[3] == AETHER_POSIX_UTIME_NOW ? now() : (uint64_t)times[2];
    return AETHER_OK;
}

static int mount_link_target(void *context, uint64_t identifier, uint32_t pid,
                             char *target, size_t capacity) {
    (void)context;
    (void)pid;
    struct posix_node *node = node_for(identifier);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    if ((node->mode & 0170000U) != 0120000U)
        return AETHER_INVALID;
    if (node->size == 0 || node->size >= capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    int result = aether_memory_read(node->memory, 0, target, node->size);
    if (result != AETHER_OK)
        return result;
    for (size_t index = 0; index < node->size; ++index)
        if (target[index] == 0)
            return AETHER_INVALID;
    target[node->size] = 0;
    return AETHER_OK;
}

static int mount_truncate(void *context, uint64_t identifier, uint64_t length) {
    (void)context;
    struct posix_node *node = node_for(identifier);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    uint32_t type = node->mode & 0170000U;
    if (type == 0040000U)
        return AETHER_POSIX_IS_DIRECTORY;
    if (type != 0100000U)
        return AETHER_POSIX_NO_DEVICE;
    int result = node_reserve(node, length);
    if (result != AETHER_OK)
        return result;
    if (length < node->size) {
        static const uint8_t zeros[256];
        for (uint64_t offset = length; offset < node->size;) {
            size_t count = (size_t)(node->size - offset);
            if (count > sizeof(zeros))
                count = sizeof(zeros);
            result = aether_memory_write(node->memory, offset, zeros, count);
            if (result != AETHER_OK)
                return result;
            offset += count;
        }
    }
    node->size = length;
    node->modified = now();
    return AETHER_OK;
}

/* Where this mount answers is a property of the mount rather than of the tree
 * behind it, so being moved or bound somewhere else is a matter of recording
 * the new path here. */
static int mount_attach(void *context, const char *path) {
    return posix_vfs_name_add(&((struct posix_node_mount *)context)->names,
                              path);
}

static int mount_detach(void *context, const char *path) {
    return posix_vfs_name_remove(&((struct posix_node_mount *)context)->names,
                                 path);
}

/* How much room this filesystem has. */
static int mount_stats(void *context, struct posix_filesystem_space *space) {
    (void)context;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        (int64_t)sizeof(info))
        return AETHER_NOT_SUPPORTED;
    uint64_t available =
        info.available_pages * info.page_size / POSIX_NODE_BLOCK;
    uint64_t taken = atomic_load_explicit(&blocks_used, memory_order_relaxed);
    *space = (struct posix_filesystem_space){.block_size = POSIX_NODE_BLOCK,
                                             .blocks = available + taken,
                                             .free_blocks = available,
                                             .reserved_blocks = 0,
                                             .inodes = 0,
                                             .free_inodes = 0};
    return AETHER_OK;
}

static const struct posix_filesystem node_filesystem = {
    .name = "tmpfs",
    .read_only = false,
    .lookup = mount_lookup,
    .next = mount_next,
    .create = mount_create,
    .mknod = mount_mknod,
    .unlink = mount_unlink,
    .symlink = mount_symlink,
    .link = mount_link,
    .rename = mount_rename,
    .owns = mount_owns,
    .read = mount_read,
    .write = mount_write,
    .truncate = mount_truncate,
    .link_target = mount_link_target,
    .chmod = mount_chmod,
    .chown = mount_chown,
    .utimens = mount_utimens,
    .stats = mount_stats,
    .attach = mount_attach,
    .detach = mount_detach};

/* Nothing is asked of the system here, which is the point: what this filesystem
 * will cost is decided by the files that are put in it, not by whether it
 * exists. */
void posix_nodes_init(void) {
    atomic_store_explicit(&blocks_used, 0, memory_order_relaxed);
    next_identifier = 0;
    nodes = NULL;
    nodes_capacity = 0;
}

/* A mount of this filesystem at `path`, with a fresh empty directory as its
 * root. */
static struct posix_node_mount *mount_new(const char *path, uint32_t mode,
                                          struct posix_owner owner,
                                          bool devices) {
    struct posix_node *root = node_make(mode, owner, 0);
    if (root == NULL)
        return NULL;
    /* The room is taken once the root is made, because the name it will be
     * mounted under goes in the room's own fields -- and a name that will not
     * fit gives the room back, so a mount that was never made holds nothing. */
    size_t id = 0;
    struct posix_node_mount *mount = session_pool_acquire(&mount_pool, &id);
    if (mount == NULL) {
        node_put(root);
        return NULL;
    }
    /* The link the pool put in is the pool's, so it is put back over the copy
     * rather than being written over by it. */
    struct session_link link = mount->link;
    *mount =
        (struct posix_node_mount){.root = root->identifier, .devices = devices};
    mount->link = link;
    if (posix_vfs_name_add(&mount->names, path) != AETHER_OK) {
        node_put(root);
        session_pool_release(&mount_pool, mount);
        return NULL;
    }
    return mount;
}

/* The mount whose root is `path`, or an empty directory made to be one. */
int posix_nodes_mount(const char *path, const struct posix_mount_origin *origin,
                      uint32_t mode, struct posix_owner owner) {
    struct posix_node_mount *mount =
        mount_new(path, 0040000U | mode, owner, false);
    if (mount == NULL)
        return AETHER_LIMIT;
    int result =
        posix_vfs_mount(mount->names.paths[0], &node_filesystem, mount, origin);
    if (result != AETHER_OK) {
        /* A mount that was not made keeps nothing: the root goes back, and the
         * room it was made in with it. */
        node_release_by_number(mount->root);
        session_pool_release(&mount_pool, mount);
        return result;
    }
    return AETHER_OK;
}

/* Put one device node under a mount's root named `name`. */
static int device_node(struct posix_node_mount *mount,
                       const struct posix_device *device, const char *name) {
    struct posix_node *directory = node_for(mount->root);
    if (directory == NULL)
        return AETHER_NOT_FOUND;
    const char *cursor = name;
    for (;;) {
        const char *slash = cursor;
        while (*slash != 0 && *slash != '/')
            ++slash;
        if (*slash == 0)
            break;
        size_t length = (size_t)(slash - cursor);
        if (length == 0 || length >= AETHER_POSIX_NAME_MAX)
            return AETHER_INVALID;
        char piece[AETHER_POSIX_NAME_MAX];
        memcpy(piece, cursor, length);
        piece[length] = 0;
        struct posix_name *entry = name_of(directory, piece);
        struct posix_node *next = entry == NULL ? NULL : node_for(entry->child);
        if (next == NULL) {
            next = node_make(0040755, (struct posix_owner){0, 0},
                             directory->identifier);
            if (next == NULL)
                return AETHER_LIMIT;
            if (name_add(directory, next, piece) == NULL) {
                node_put(next);
                return AETHER_LIMIT;
            }
            /* The name holds it now, and the holding this loop was given goes.
             */
            node_put(next);
        }
        directory = next;
        cursor = slash + 1;
    }
    struct posix_node *node = node_make(
        device->mode, (struct posix_owner){0, 0}, directory->identifier);
    if (node == NULL)
        return AETHER_LIMIT;
    node->device = device->device;
    node->size = device->size;
    if (name_add(directory, node, cursor) == NULL) {
        node_put(node);
        return AETHER_LIMIT;
    }
    /* The name holds it now, and the holding this call was given goes. */
    node_put(node);
    return AETHER_OK;
}

/* Take a device's node back out of a devtmpfs, which is `device_node` walked
 * the other way: the same components in the same order, with the last name
 * dropped rather than made. */
static void device_unnode(struct posix_node_mount *mount, const char *name) {
    struct posix_node *directory = node_for(mount->root);
    if (directory == NULL)
        return;
    const char *cursor = name;
    for (;;) {
        const char *slash = cursor;
        while (*slash != 0 && *slash != '/')
            ++slash;
        if (*slash == 0)
            break;
        size_t length = (size_t)(slash - cursor);
        if (length == 0 || length >= AETHER_POSIX_NAME_MAX)
            return;
        char piece[AETHER_POSIX_NAME_MAX];
        memcpy(piece, cursor, length);
        piece[length] = 0;
        struct posix_name *entry = name_of(directory, piece);
        struct posix_node *next = entry == NULL ? NULL : node_for(entry->child);
        if (next == NULL)
            return;
        directory = next;
        cursor = slash + 1;
    }
    struct posix_name *leaf = name_of(directory, cursor);
    if (leaf != NULL)
        name_drop(directory, leaf);
}

/* Whether two device names are the same name. */
static bool same_device_name(const char *known, const char *wanted) {
    size_t position = 0;
    while (known[position] != 0 && known[position] == wanted[position])
        ++position;
    return known[position] == wanted[position];
}

/* One device has gone, and its node goes with it. */
void posix_nodes_devtmpfs_unpublish(const char *name) {
    /* Both tables are held for the length of this, which is sound because the
     * order is always this one: publish takes the published list and then walks
     * the mounts, and nothing takes the published list while holding a mount.
     */
    ulock_lock(&published_pool.lock);
    for (struct session_link *link = published_pool.live; link != NULL;
         link = link->next) {
        struct posix_device *device = (struct posix_device *)link;
        if (!same_device_name(device->name, name))
            continue;
        ulock_lock(&mount_pool.lock);
        for (struct session_link *mount_link = mount_pool.live;
             mount_link != NULL; mount_link = mount_link->next) {
            struct posix_node_mount *mount =
                (struct posix_node_mount *)mount_link;
            if (mount->devices)
                device_unnode(mount, device->name);
        }
        ulock_unlock(&mount_pool.lock);
        session_pool_release_locked(&published_pool, device);
        break;
    }
    ulock_unlock(&published_pool.lock);
}

int posix_nodes_devtmpfs(const char *path,
                         const struct posix_mount_origin *origin) {
    struct posix_node_mount *mount =
        mount_new(path, 0040755, (struct posix_owner){0, 0}, true);
    if (mount == NULL)
        return AETHER_LIMIT;
    int result = AETHER_OK;
    /* The new mount is not in the table yet, so nothing else can reach it; the
     * devices are the table's, so they are read with the table held. */
    ulock_lock(&published_pool.lock);
    for (struct session_link *link = published_pool.live;
         link != NULL && result == AETHER_OK; link = link->next) {
        struct posix_device *device = (struct posix_device *)link;
        result = device_node(mount, device, device->name);
    }
    ulock_unlock(&published_pool.lock);
    if (result == AETHER_OK)
        result = posix_vfs_mount(mount->names.paths[0], &node_filesystem, mount,
                                 origin);
    if (result != AETHER_OK) {
        /* A mount that was not made keeps nothing: the devices that were put
         * under its root go with the root, which is the one node here that no
         * name leads to, and the room it was made in goes too. */
        node_release_by_number(mount->root);
        session_pool_release(&mount_pool, mount);
        return result;
    }
    return AETHER_OK;
}

int posix_nodes_devtmpfs_publish(const struct posix_device *device) {
    ulock_lock(&published_pool.lock);
    for (struct session_link *link = published_pool.live; link != NULL;
         link = link->next) {
        const char *known = ((const struct posix_device *)link)->name;
        if (same_device_name(known, device->name)) {
            ulock_unlock(&published_pool.lock);
            return AETHER_EXISTS;
        }
    }
    size_t id = 0;
    struct posix_device *entry =
        session_pool_acquire_locked(&published_pool, &id);
    if (entry == NULL) {
        ulock_unlock(&published_pool.lock);
        return AETHER_LIMIT;
    }
    /* The link the pool put in is the pool's, so it is put back over the copy
     * rather than being written over by it. */
    struct session_link link = entry->link;
    *entry = *device;
    entry->link = link;
    entry->name[AETHER_POSIX_NAME_MAX - 1] = 0;
    /* Every devtmpfs shows the same devices, so one mounted before this device
     * was found takes it as well. */
    int result = AETHER_OK;
    ulock_lock(&mount_pool.lock);
    struct session_link *mount_link;
    for (mount_link = mount_pool.live; mount_link != NULL;
         mount_link = mount_link->next) {
        struct posix_node_mount *mount = (struct posix_node_mount *)mount_link;
        if (!mount->devices)
            continue;
        result = device_node(mount, entry, entry->name);
        if (result != AETHER_OK)
            break;
    }
    if (result != AETHER_OK) {
        /* Roll back only mounts where this call created the node. */
        for (struct session_link *built = mount_pool.live; built != mount_link;
             built = built->next) {
            struct posix_node_mount *mount = (struct posix_node_mount *)built;
            if (mount->devices)
                device_unnode(mount, entry->name);
        }
        session_pool_release_locked(&published_pool, entry);
    }
    ulock_unlock(&mount_pool.lock);
    /* The device exists and every devtmpfs can see it, which is the moment it
     * is announced. */
    if (result == AETHER_OK)
        posix_uevent_publish(entry);
    ulock_unlock(&published_pool.lock);
    return result;
}

void posix_nodes_devices_each(void (*report)(const struct posix_device *device,
                                             void *context),
                              void *context) {
    /* The published list's lock is held across the callback, which is only
     * sound for a callback that does not come back here -- and neither of the
     * two does: both are in uevent.c and both build a record and hand it to a
     * socket, which is another pool's lock and never this one's. */
    ulock_lock(&published_pool.lock);
    for (struct session_link *link = published_pool.live; link != NULL;
         link = link->next)
        report((const struct posix_device *)link, context);
    ulock_unlock(&published_pool.lock);
}

size_t posix_nodes_devices(uint64_t major, struct posix_device_identity *output,
                           size_t capacity) {
    size_t count = 0;
    ulock_lock(&published_pool.lock);
    for (struct session_link *link = published_pool.live; link != NULL;
         link = link->next) {
        const struct posix_device *device = (const struct posix_device *)link;
        if (AETHER_DEVICE_MAJOR(device->device) != major)
            continue;
        /* The count runs on past the room there is, so that the answer is how
         * many devices there are and not how many of them fitted. */
        if (count < capacity) {
            struct posix_device_identity *identity = &output[count];
            size_t position = 0;
            while (device->name[position] != 0 &&
                   position + 1 < AETHER_POSIX_NAME_MAX) {
                identity->name[position] = device->name[position];
                ++position;
            }
            identity->name[position] = 0;
            identity->device = device->device;
        }
        ++count;
    }
    ulock_unlock(&published_pool.lock);
    return count;
}

bool posix_nodes_owns(uint64_t identifier) {
    return node_for(identifier) != NULL;
}

int posix_nodes_refresh(uint64_t identifier,
                        struct aether_archive_entry *entry) {
    struct posix_node *node = node_for(identifier);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    node_entry(node, entry);
    return AETHER_OK;
}

bool posix_nodes_hold(uint64_t identifier) {
    /* Found and held as one step, because a node found and then held is a node
     * that may have been given back in between -- and the holding would be on a
     * node that is already somebody else's memory. */
    ulock_lock(&nodes_lock);
    struct posix_node *node = node_lookup(identifier);
    if (node != NULL)
        atomic_fetch_add_explicit(&node->references, 1, memory_order_relaxed);
    ulock_unlock(&nodes_lock);
    return node != NULL;
}

void posix_nodes_release(uint64_t identifier) {
    node_release_by_number(identifier);
}

int posix_nodes_memory(uint64_t identifier, aether_handle_t *memory,
                       uint64_t *size, uint64_t *capacity) {
    struct posix_node *node = node_for(identifier);
    if (node == NULL || (node->mode & 0170000U) != 0100000U)
        return AETHER_NOT_SUPPORTED;
    if (node->memory == 0)
        return AETHER_INVALID;
    *memory = node->memory;
    *size = node->size;
    *capacity = node->capacity;
    return AETHER_OK;
}

int posix_nodes_path(uint64_t identifier, char *path, size_t capacity) {
    const char *parts[32];
    size_t depth = 0;
    struct posix_node *node = node_for(identifier);
    if (node == NULL)
        return AETHER_NOT_FOUND;
    while (node->parent != 0) {
        if (depth == sizeof(parts) / sizeof(parts[0]))
            return AETHER_POSIX_NAME_TOO_LONG;
        struct posix_node *holder = node_for(node->parent);
        if (holder == NULL)
            return AETHER_NOT_FOUND;
        const struct posix_name *found = NULL;
        for (const struct posix_name *name = holder->entries; name != NULL;
             name = name->next)
            if (name->child == node->identifier) {
                found = name;
                break;
            }
        if (found == NULL)
            return AETHER_NOT_FOUND;
        parts[depth++] = found->text;
        node = holder;
    }
    /* The top of the chain is the root of one of the mounts, which is the one
     * that names this node -- a node belongs to the mount it was made in, and
     * only that mount knows what it is called. */
    /* The name is copied out of the mount rather than pointed at, because the
     * mount is the table's and the table's lock is given back as this walk
     * ends: what is left of the loop is a name this call owns. */
    char root[POSIX_MOUNT_PATH_MAX];
    bool rooted = false;
    ulock_lock(&mount_pool.lock);
    for (struct session_link *link = mount_pool.live; link != NULL;
         link = link->next) {
        const struct posix_node_mount *mount =
            (const struct posix_node_mount *)link;
        if (mount->root == node->identifier) {
            memcpy(root, mount->names.paths[0], sizeof(root));
            root[sizeof(root) - 1] = 0;
            rooted = true;
        }
    }
    ulock_unlock(&mount_pool.lock);
    if (!rooted)
        return AETHER_NOT_FOUND;
    size_t used = strlen(root);
    if (used >= capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(path, root, used + 1);
    for (size_t index = depth; index > 0; --index) {
        size_t length = strlen(parts[index - 1]);
        size_t separator = used == 1 ? 0 : 1;
        if (used + separator + length >= capacity)
            return AETHER_POSIX_NAME_TOO_LONG;
        if (separator != 0)
            path[used++] = '/';
        memcpy(path + used, parts[index - 1], length + 1);
        used += length;
    }
    return AETHER_OK;
}

bool posix_nodes_self_served(uint64_t device) {
    return device == AETHER_DEVICE_NULL || device == AETHER_DEVICE_ZERO ||
           device == AETHER_DEVICE_RANDOM || device == AETHER_DEVICE_URANDOM ||
           device == AETHER_DEVICE_KMSG || device == AETHER_DEVICE_CONSOLE;
}

/* The entropy devices are answered from the kernel's byte source rather than
 * from a pool kept here. */
static int random_bytes(uint8_t *bytes, size_t length) {
    while (length != 0) {
        size_t chunk =
            length < AETHER_INFO_RANDOM_MAX ? length : AETHER_INFO_RANDOM_MAX;
        int64_t result;
        do {
            result =
                aether_get_kernel_info(AETHER_INFO_RANDOM, 0, bytes, chunk);
            if (result == AETHER_BUSY)
                aether_yield();
        } while (result == AETHER_BUSY);
        /* Not a partial success: a buffer that is part entropy and part
         * whatever was in it cannot be told apart from a good one by its
         * reader, so the read fails instead of reporting a length it did not
         * honestly fill. */
        if (result != (int64_t)chunk)
            return AETHER_INVALID;
        bytes += chunk;
        length -= chunk;
    }
    return AETHER_OK;
}

/* How much of a line a write to the log may carry. */
#define KMSG_LINE_MAX 1024U

/* The level a syslog priority names, among the five this system's log keeps. */
static unsigned int kmsg_level(unsigned int priority) {
    switch (priority & 7U) {
    case 0:
    case 1:
    case 2:
    case 3:
        return AETHER_LOG_ERROR;
    case 4:
        return AETHER_LOG_WARN;
    case 7:
        return AETHER_LOG_DEBUG;
    default:
        return AETHER_LOG_INFO;
    }
}

/* One record of the machine's log, read at the position a descriptor keeps on
 * this device. */
static int kmsg_read(uint64_t *position, uint8_t *bytes, size_t length,
                     size_t *actual) {
    int64_t result =
        aether_get_kernel_info(AETHER_INFO_KMSG, *position, bytes, length);
    if (result < 0)
        return (int)result;
    *actual = (size_t)result;
    if (result == 0)
        return AETHER_OK;
    size_t at = 0;
    uint64_t sequence = 0;
    while (at < *actual && bytes[at] != ',')
        ++at;
    ++at;
    while (at < *actual && bytes[at] >= '0' && bytes[at] <= '9') {
        sequence = sequence * 10 + (uint64_t)(bytes[at] - '0');
        ++at;
    }
    *position = sequence + 1;
    return AETHER_OK;
}

/* A line added to the log. */
static int kmsg_write(const uint8_t *bytes, size_t length, size_t *actual) {
    size_t at = 0;
    unsigned int level = AETHER_LOG_INFO;
    if (length > 2 && bytes[0] == '<') {
        size_t scan = 1;
        unsigned int priority = 0;
        while (scan < length && bytes[scan] >= '0' && bytes[scan] <= '9' &&
               priority <= 99) {
            priority = priority * 10 + (unsigned int)(bytes[scan] - '0');
            ++scan;
        }
        if (scan > 1 && scan < length && bytes[scan] == '>') {
            level = kmsg_level(priority);
            at = scan + 1;
        }
    }
    size_t taken = length - at;
    if (taken > KMSG_LINE_MAX)
        taken = KMSG_LINE_MAX;
    int result = aether_log_print((enum aether_log_level)level,
                                  (const char *)bytes + at, taken);
    if (result != AETHER_OK)
        return result;
    *actual = length;
    return AETHER_OK;
}

int posix_nodes_device_read(uint64_t device, uint64_t *position, uint8_t *bytes,
                            size_t length, size_t *actual) {
    if (device == AETHER_DEVICE_KMSG)
        return kmsg_read(position, bytes, length, actual);
    if (device == AETHER_DEVICE_NULL) {
        *actual = 0;
        return AETHER_OK;
    }
    if (device == AETHER_DEVICE_ZERO) {
        memset(bytes, 0, length);
        *actual = length;
        return AETHER_OK;
    }
    if (device == AETHER_DEVICE_RANDOM || device == AETHER_DEVICE_URANDOM) {
        *actual = 0;
        int result = random_bytes(bytes, length);
        if (result != AETHER_OK)
            return result;
        *actual = length;
        return AETHER_OK;
    }
    return AETHER_POSIX_NO_DEVICE;
}

int posix_nodes_device_write(uint64_t device, const uint8_t *bytes,
                             size_t length, size_t *actual) {
    if (device == AETHER_DEVICE_KMSG)
        return kmsg_write(bytes, length, actual);
    /* What a program prints on its console is news about the program, not about
     * a failure: it goes into the log at the level that says so, which is what
     * keeps a check from reading its own output as a diagnostic. */
    if (device == AETHER_DEVICE_CONSOLE) {
        for (size_t at = 0; at < length;) {
            size_t taken = length - at;
            if (taken > KMSG_LINE_MAX)
                taken = KMSG_LINE_MAX;
            int result = aether_log_print(AETHER_LOG_INFO,
                                          (const char *)bytes + at, taken);
            if (result != AETHER_OK)
                return result;
            at += taken;
        }
        *actual = length;
        return AETHER_OK;
    }
    (void)bytes;
    if (!posix_nodes_self_served(device))
        return AETHER_POSIX_NO_DEVICE;
    *actual = length;
    return AETHER_OK;
}
