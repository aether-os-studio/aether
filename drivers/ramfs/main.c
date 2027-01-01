#include "tree.h"
#include <aether/device-server.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct range_lock {
    struct range_lock *next;
    struct device_peer *owner;
    uint64_t inode, start, end;
    bool shared;
};

static struct range_lock *locks;
static aether_handle_t bus;

static void disconnect(struct device_peer *peer) {
    for (struct range_lock **link = &locks; *link;) {
        struct range_lock *lock = *link;
        if (lock->owner != peer) {
            link = &lock->next;
            continue;
        }
        *link = lock->next;
        ufree(lock);
    }
}

static int range_command(struct device_peer *peer, const struct device_rpc *rpc,
                         const struct node *node) {
    uint64_t start = rpc->arg[1], length = rpc->arg[2], end;
    bool shared = rpc->arg[3] != 0;
    if ((node->info.mode & TREE_KIND) != TREE_REGULAR ||
        __builtin_add_overflow(start, length, &end))
        return AETHER_INVALID;
    if (length == 0)
        return AETHER_OK;
    if (rpc->method == TREE_UNLOCK) {
        for (struct range_lock **link = &locks; *link; link = &(*link)->next) {
            struct range_lock *lock = *link;
            if (lock->owner == peer && lock->inode == node->info.id &&
                lock->start == start && lock->end == end) {
                *link = lock->next;
                ufree(lock);
                return AETHER_OK;
            }
        }
        return AETHER_NOT_FOUND;
    }
    if (!shared && !(peer->features & TREE_MUTATE))
        return AETHER_DENIED;
    for (struct range_lock *lock = locks; lock; lock = lock->next) {
        if (lock->inode == node->info.id && lock->start < end &&
            start < lock->end && !(shared && lock->shared))
            return AETHER_BUSY;
    }
    struct range_lock *lock = umalloc(sizeof(*lock));
    if (!lock)
        return AETHER_NO_MEMORY;
    *lock = (struct range_lock){.next = locks,
                                .owner = peer,
                                .inode = node->info.id,
                                .start = start,
                                .end = end,
                                .shared = shared};
    locks = lock;
    return AETHER_OK;
}

static int attach(struct device_peer *peer, uint32_t key,
                  enum device_direction direction, size_t capacity) {
    (void)peer;
    (void)capacity;
    if ((key == TREE_NAMES && direction == DEVICE_TO_DRIVER) ||
        (key == TREE_ENTRIES && direction == DEVICE_FROM_DRIVER))
        return AETHER_OK;
    return AETHER_DENIED;
}

static int transfer(struct device_lane *lane, char *text, size_t bytes) {
    for (size_t at = 0; at < bytes;) {
        void *span;
        size_t size;
        int status = device_span(lane, &span, &size);
        if (status)
            return status;
        if (size > bytes - at)
            size = bytes - at;
        if (lane->producer)
            memcpy(span, text + at, size);
        else
            memcpy(text + at, span, size);
        (void)device_advance(lane, size);
        at += size;
    }
    return AETHER_OK;
}

static int path_command(struct device_peer *peer, struct device_rpc *rpc,
                        struct node **node) {
    struct device_lane *lane = device_lane_find(peer->lanes, TREE_NAMES);
    if (!lane || !rpc->arg[0] || rpc->arg[0] > lane->capacity)
        return AETHER_INVALID;
    size_t bytes = (size_t)rpc->arg[0];
    /* Take one snapshot before traversing. The producer still has a mapping. */
    char *path = umalloc(bytes + 1);
    if (!path)
        return AETHER_NO_MEMORY;
    int status = transfer(lane, path, bytes);
    path[bytes] = 0;
    size_t length = status ? 0 : strlen(path);
    bool pair = rpc->method == TREE_MOUNT || rpc->method == TREE_SYMLINK;
    const char *extra = path + length + (length < bytes);
    if (!status && (pair ? length >= bytes || !length || length + 1 >= bytes ||
                               strlen(extra) != bytes - length - 1
                         : length != bytes))
        status = AETHER_INVALID;
    if (!status && rpc->method != TREE_LOOKUP &&
        !(peer->features & TREE_MUTATE))
        status = AETHER_DENIED;
    if (!status) {
        switch (rpc->method) {
        case TREE_MOUNT:
            status = mount_volume(bus, path, extra);
            break;
        case TREE_UNMOUNT:
            status = unmount_volume(path);
            break;
        case TREE_SYMLINK:
            status = make_symlink(path, extra);
            break;
        default:
            status = change_path(rpc->method, path, rpc->arg[1], node);
            break;
        }
    }
    ufree(path);
    return status;
}

static int command(struct device_peer *peer, struct device_rpc *rpc,
                   const struct device_cap *offer, struct device_cap *result) {
    if (offer->handle)
        return AETHER_INVALID;
    struct node *node = NULL;
    int status = AETHER_OK;
    switch (rpc->method) {
    case TREE_FLUSH:
        if (!(peer->features & TREE_WRITEBACK))
            return AETHER_DENIED;
        return flush_tree();
    case TREE_MOUNT_NEXT: {
        char *path = NULL;
        const char *name;
        uint64_t id;
        struct device_lane *lane = device_lane_find(peer->lanes, TREE_ENTRIES);
        if (!lane)
            return AETHER_INVALID;
        status = describe_mount(rpc->arg[0], &path, &name, &id);
        if (status)
            return status;
        size_t first = strlen(path) + 1, second = strlen(name) + 1;
        rpc->arg[0] = first;
        rpc->arg[1] = second;
        rpc->arg[2] = id;
        if (first > lane->capacity || second > lane->capacity - first)
            status = AETHER_NO_SPACE;
        else {
            status = transfer(lane, path, first);
            if (!status)
                status = transfer(lane, (char *)name, second);
        }
        ufree(path);
        return status;
    }
    case TREE_SPACE: {
        node = by_id(rpc->arg[0]);
        if (!node)
            return AETHER_NOT_FOUND;
        struct device_lane *lane = device_lane_find(peer->lanes, TREE_ENTRIES);
        struct aether_fs_space space;
        if (!lane || lane->capacity < sizeof(space))
            return AETHER_INVALID;
        status = tree_space(node, &space);
        return status ? status : transfer(lane, (char *)&space, sizeof(space));
    }
    case TREE_MOUNT:
    case TREE_UNMOUNT:
    case TREE_SYMLINK:
    case TREE_LOOKUP:
    case TREE_CREATE:
    case TREE_REMOVE:
    case TREE_MOVE:
        status = path_command(peer, rpc, &node);
        break;
    case TREE_SNAPSHOT:
    case TREE_MAP:
    case TREE_COMMIT:
    case TREE_RESIZE:
    case TREE_SET_MODE:
    case TREE_DESCRIBE:
    case TREE_CHILD:
    case TREE_LOCK:
    case TREE_UNLOCK:
        node = by_id(rpc->arg[0]);
        if (!node)
            return AETHER_NOT_FOUND;
        if (rpc->method == TREE_LOCK || rpc->method == TREE_UNLOCK) {
            if (!(peer->features & TREE_ADVISORY_LOCKS))
                return AETHER_NOT_SUPPORTED;
            return range_command(peer, rpc, node);
        }
        if (rpc->method == TREE_COMMIT) {
            if (!(peer->features & TREE_WRITEBACK) ||
                !(peer->features & TREE_MUTATE))
                return AETHER_DENIED;
            return volume_commit(node, rpc->arg[1], rpc->arg[2]);
        }
        if (rpc->method == TREE_SNAPSHOT) {
            status = snapshot_node(node, result);
            break;
        }
        if (rpc->method == TREE_MAP) {
            if (rpc->arg[1] && !(peer->features & TREE_MUTATE))
                return AETHER_DENIED;
            return map_node(node, rpc->arg[1] != 0, result);
        }
        if (rpc->method == TREE_SET_MODE) {
            if (node->source || !volume_writable(node) ||
                !(peer->features & TREE_MUTATE))
                return AETHER_DENIED;
            if (rpc->arg[1] > 07777U)
                return AETHER_INVALID;
            if (node->inode && (status = volume_chmod(node, rpc->arg[1])))
                return status;
            node->info.mode =
                (node->info.mode & TREE_KIND) | (uint32_t)rpc->arg[1];
            return AETHER_OK;
        }
        if (rpc->method == TREE_RESIZE)
            return peer->features & TREE_MUTATE ? resize_node(node, rpc->arg[1])
                                                : AETHER_DENIED;
        if (rpc->method == TREE_CHILD) {
            if ((node->info.mode & TREE_KIND) != TREE_DIRECTORY)
                return AETHER_WRONG_TYPE;
            struct device_lane *lane =
                device_lane_find(peer->lanes, TREE_ENTRIES);
            if (!lane)
                return AETHER_INVALID;
            status = volume_scan(node);
            if (status)
                return status;
            /* A removed or renamed entry cannot invalidate a scan. Links
             * are inserted in descending cookie order. */
            node = node->children;
            while (node && rpc->arg[1] && node->cookie >= rpc->arg[1])
                node = node->next;
            if (!node)
                return AETHER_NOT_FOUND;
            size_t length = strlen(node->name);
            rpc->arg[4] = length;
            rpc->arg[5] = node->cookie;
            if (length > lane->capacity)
                return AETHER_NO_SPACE;
            status = transfer(lane, node->name, length);
            if (node->mounted)
                node = node->mounted;
        }
        break;
    default:
        return AETHER_NOT_SUPPORTED;
    }
    if (!status && node) {
        rpc->arg[0] = node->info.id;
        rpc->arg[1] = node->info.size;
        rpc->arg[2] = node->info.mode;
        rpc->arg[3] = node->info.modified;
    }
    return status;
}

int aether_main(const struct aether_bootstrap *boot) {
    bus = boot->endpoint;
    struct device_ops ops = {.protocol = TREE_PROTOCOL,
                             .features = TREE_MUTATE | TREE_ADVISORY_LOCKS |
                                         TREE_WRITEBACK,
                             .disconnect = disconnect,
                             .attach = attach,
                             .control = command};
    int status = mount_root(boot);
    if (status)
        return status;
    struct device_server server;
    status = device_server_open(&server, boot->endpoint, "fs/root", &ops);
    while (!status) {
        status = device_server_poll(&server);
        reclaim_nodes();
        if (!status)
            status = device_server_wait(
                &server, (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                             UINT64_C(500000000));
    }
    return status;
}
