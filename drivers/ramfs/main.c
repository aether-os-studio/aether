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
    bool pair = rpc->method == TREE_MOUNT || rpc->method == TREE_SYMLINK ||
                rpc->method == TREE_SYMLINK_AT;
    const char *extra = path + length + (length < bytes);
    if (!status && (pair ? length >= bytes || !length || length + 1 >= bytes ||
                               strlen(extra) != bytes - length - 1
                         : length != bytes))
        status = AETHER_INVALID;
    if (!status && rpc->method != TREE_LOOKUP &&
        rpc->method != TREE_LOOKUP_AT &&
        (!(peer->features & TREE_MUTATE) ||
         (peer->identity.uid &&
          (rpc->method == TREE_MOUNT || rpc->method == TREE_UNMOUNT))))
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
            status = make_symlink(path, extra, peer->identity);
            break;
        case TREE_SYMLINK_AT:
            status = make_symlink_at(path, extra, rpc->arg[2], peer->identity);
            break;
        case TREE_LOOKUP_AT:
        case TREE_CREATE_AT:
        case TREE_REMOVE_AT:
        case TREE_MOVE_AT:
            status = change_path_at(rpc->method, path, rpc->arg[1], rpc->arg[2],
                                    rpc->arg[3], peer->identity, node);
            break;
        default:
            status = change_path(rpc->method, path, rpc->arg[1], peer->identity,
                                 node);
            break;
        }
    }
    ufree(path);
    return status;
}

static bool permitted(struct device_peer *peer, struct node *node,
                      uint32_t access) {
    return tree_permitted(&node->info, peer->identity, access) &&
           (!(access & TREE_WRITE) ||
            ((peer->features & TREE_MUTATE) && volume_writable(node) &&
             (!node->source ||
              (node->info.mode & TREE_KIND) == TREE_DIRECTORY)));
}

static int write_data(struct device_peer *peer, struct node *node,
                      struct device_rpc *rpc) {
    if (!permitted(peer, node, TREE_WRITE))
        return AETHER_DENIED;
    if ((node->info.mode & TREE_KIND) != TREE_REGULAR)
        return AETHER_WRONG_TYPE;
    struct device_lane *lane = device_lane_find(peer->lanes, TREE_NAMES);
    uint64_t length = rpc->arg[2];
    uint64_t at = rpc->arg[3] ? node->info.size : rpc->arg[1], end;
    if (!lane || !length || length > lane->capacity ||
        __builtin_add_overflow(at, length, &end))
        return AETHER_INVALID;
    char *data = umalloc((size_t)length);
    if (!data)
        return AETHER_NO_MEMORY;
    int status = transfer(lane, data, (size_t)length);
    if (!status && end > node->info.size)
        status = resize_node(node, end);
    struct device_cap mapped = {0};
    if (!status)
        status = map_node(node, true, &mapped);
    if (!status)
        status = aether_memory_write(mapped.handle, at, data, (size_t)length);
    if (!status)
        status = volume_commit(node, at, length);
    if (mapped.handle)
        (void)aether_destroy_handle(mapped.handle);
    ufree(data);
    rpc->arg[1] = end;
    return status;
}

static int set_owner(struct device_peer *peer, struct node *node,
                     const struct device_rpc *rpc) {
    if (rpc->arg[1] > UINT32_MAX || rpc->arg[2] > UINT32_MAX)
        return AETHER_INVALID;
    struct aether_identity owner = {
        .uid = rpc->arg[1] == AETHER_ID_UNCHANGED ? node->info.owner.uid
                                                  : (uint32_t)rpc->arg[1],
        .gid = rpc->arg[2] == AETHER_ID_UNCHANGED ? node->info.owner.gid
                                                  : (uint32_t)rpc->arg[2]};
    if (peer->identity.uid && (peer->identity.uid != node->info.owner.uid ||
                               owner.uid != node->info.owner.uid ||
                               (owner.gid != node->info.owner.gid &&
                                owner.gid != peer->identity.gid)))
        return AETHER_DENIED;
    int status = node->inode ? volume_chown(node, owner) : AETHER_OK;
    if (!status)
        node->info.owner = owner;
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
        if (!tree_traverse(node, peer->identity))
            return AETHER_DENIED;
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
    case TREE_SYMLINK_AT:
    case TREE_LOOKUP:
    case TREE_LOOKUP_AT:
    case TREE_CREATE_AT:
    case TREE_REMOVE_AT:
    case TREE_MOVE_AT:
    case TREE_CREATE:
    case TREE_REMOVE:
    case TREE_MOVE:
        status = path_command(peer, rpc, &node);
        break;
    case TREE_SNAPSHOT:
    case TREE_EXECUTABLE:
    case TREE_MAP:
    case TREE_COMMIT:
    case TREE_RESIZE:
    case TREE_SET_MODE:
    case TREE_SET_OWNER:
    case TREE_ACCESS:
    case TREE_WRITE_DATA:
    case TREE_VOLUME:
    case TREE_DESCRIBE:
    case TREE_CHILD:
    case TREE_LOCK:
    case TREE_UNLOCK:
        node = by_id(rpc->arg[0]);
        if (!node)
            return AETHER_NOT_FOUND;
        if (!tree_traverse(node, peer->identity))
            return AETHER_DENIED;
        if (rpc->method == TREE_VOLUME) {
            rpc->arg[0] = volume_id(node);
            rpc->arg[1] = volume_writable(node);
            return AETHER_OK;
        }
        if (rpc->method == TREE_WRITE_DATA)
            return write_data(peer, node, rpc);
        if (rpc->method == TREE_ACCESS) {
            if (rpc->arg[1] > 7U)
                return AETHER_INVALID;
            return permitted(peer, node, (uint32_t)rpc->arg[1]) ? AETHER_OK
                                                                : AETHER_DENIED;
        }
        if (rpc->method == TREE_LOCK || rpc->method == TREE_UNLOCK) {
            if (!(peer->features & TREE_ADVISORY_LOCKS))
                return AETHER_NOT_SUPPORTED;
            return rpc->method == TREE_UNLOCK ||
                           permitted(peer, node,
                                     rpc->arg[3] ? TREE_READ : TREE_WRITE)
                       ? range_command(peer, rpc, node)
                       : AETHER_DENIED;
        }
        if (rpc->method == TREE_COMMIT) {
            if (!(peer->features & TREE_WRITEBACK) ||
                !permitted(peer, node, TREE_WRITE))
                return AETHER_DENIED;
            return volume_commit(node, rpc->arg[1], rpc->arg[2]);
        }
        if (rpc->method == TREE_SNAPSHOT || rpc->method == TREE_EXECUTABLE) {
            uint32_t access =
                rpc->method == TREE_EXECUTABLE ? TREE_EXECUTE : TREE_READ;
            if (!permitted(peer, node, access))
                return AETHER_DENIED;
            status = snapshot_node(node, result);
            break;
        }
        if (rpc->method == TREE_MAP) {
            if (!permitted(peer, node,
                           rpc->arg[1] ? TREE_READ | TREE_WRITE : TREE_READ))
                return AETHER_DENIED;
            return map_node(node, rpc->arg[1] != 0, result);
        }
        if (rpc->method == TREE_SET_MODE || rpc->method == TREE_SET_OWNER) {
            if (node->source || !volume_writable(node) ||
                !(peer->features & TREE_MUTATE))
                return AETHER_DENIED;
            if (rpc->method == TREE_SET_OWNER)
                return set_owner(peer, node, rpc);
            if (peer->identity.uid &&
                peer->identity.uid != node->info.owner.uid)
                return AETHER_DENIED;
            if (rpc->arg[1] > 07777U)
                return AETHER_INVALID;
            uint32_t mode = (uint32_t)rpc->arg[1] & ~04000U;
            if (peer->identity.uid &&
                peer->identity.gid != node->info.owner.gid)
                mode &= ~02000U;
            if (node->inode && (status = volume_chmod(node, mode)))
                return status;
            node->info.mode = (node->info.mode & TREE_KIND) | mode;
            return AETHER_OK;
        }
        if (rpc->method == TREE_RESIZE)
            return permitted(peer, node, TREE_WRITE)
                       ? resize_node(node, rpc->arg[1])
                       : AETHER_DENIED;
        if (rpc->method == TREE_CHILD) {
            if ((node->info.mode & TREE_KIND) != TREE_DIRECTORY)
                return AETHER_WRONG_TYPE;
            if (!permitted(peer, node, TREE_READ | TREE_EXECUTE))
                return AETHER_DENIED;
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
            const char *name = node->name;
            rpc->arg[5] = node->cookie;
            if (node->mounted)
                node = node->mounted;
            rpc->arg[4] = length + sizeof(node->info.owner.gid);
            if (rpc->arg[4] > lane->capacity)
                return AETHER_NO_SPACE;
            status = transfer(lane, (char *)&node->info.owner.gid,
                              sizeof(node->info.owner.gid));
            if (!status)
                status = transfer(lane, (char *)name, length);
        }
        break;
    default:
        return AETHER_NOT_SUPPORTED;
    }
    if (!status && node) {
        rpc->arg[0] = node->info.id;
        rpc->arg[1] = node->info.size;
        rpc->arg[2] = ((uint64_t)node->info.owner.uid << 32) | node->info.mode;
        rpc->arg[3] = node->info.modified;
        if (rpc->method != TREE_CHILD)
            rpc->arg[4] = node->info.owner.gid;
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
