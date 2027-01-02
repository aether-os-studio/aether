#include <aether/tree.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

int tree_connect(struct device_session *tree, aether_handle_t bus,
                 const char *name, uint64_t required) {
    return device_connect(tree, bus, name, TREE_PROTOCOL, required,
                          TREE_MUTATE | TREE_WRITEBACK | TREE_ADVISORY_LOCKS);
}

static int ensure(struct device_session *s, uint32_t key, size_t length,
                  struct device_lane **out) {
    *out = device_lane_find(s->lanes, key);
    if (*out && length <= (*out)->capacity)
        return AETHER_OK;
    if (*out) {
        int status = device_detach(s, key);
        if (status)
            return status;
    }
    return device_attach(
        s, key, key == TREE_NAMES ? DEVICE_TO_DRIVER : DEVICE_FROM_DRIVER,
        length, out);
}

static void decode(const struct device_rpc *rpc, struct tree_info *info) {
    *info = (struct tree_info){.id = rpc->arg[0],
                               .size = rpc->arg[1],
                               .mode = (uint32_t)rpc->arg[2],
                               .modified = rpc->arg[3],
                               .owner = {.uid = (uint32_t)(rpc->arg[2] >> 32),
                                         .gid = (uint32_t)rpc->arg[4]}};
}

static int send(struct device_lane *lane, const void *data, size_t length) {
    for (size_t at = 0; at < length;) {
        void *span;
        size_t size;
        int status = device_span(lane, &span, &size);
        if (status)
            return status;
        if (size > length - at)
            size = length - at;
        memcpy(span, (const uint8_t *)data + at, size);
        status = device_advance(lane, size);
        if (status)
            return status;
        at += size;
    }
    return AETHER_OK;
}

static int path_data(struct device_session *tree, uint32_t method,
                     const char *path, size_t length, uint64_t arg,
                     uint64_t directory, uint64_t extra,
                     struct tree_info *info) {
    struct device_lane *lane;
    if (!length)
        return AETHER_NOT_FOUND;
    int status = ensure(tree, TREE_NAMES, length, &lane);
    if (status)
        return status;
    status = send(lane, path, length);
    if (status)
        goto reset;
    struct device_rpc rpc = {.method = method,
                             .arg = {length, arg, directory, extra}};
    status = device_control(tree, &rpc);
    if (status == AETHER_TIMED_OUT || status == AETHER_BUSY ||
        status == AETHER_NOT_SUPPORTED)
        goto reset;
    if (!status && info)
        decode(&rpc, info);
    return status;
reset:
    (void)device_detach(tree, TREE_NAMES);
    return status;
}

static int path_call(struct device_session *tree, uint32_t method,
                     const char *path, uint64_t arg, struct tree_info *info) {
    return path_data(tree, method, path, strlen(path), arg, 0, 0, info);
}

static int path_pair(struct device_session *tree, uint32_t method,
                     uint64_t directory, const char *path, const char *extra) {
    size_t first = strlen(path) + 1, second = strlen(extra);
    if (second > SIZE_MAX - first)
        return AETHER_LIMIT;
    char *data = umalloc(first + second);
    if (!data)
        return AETHER_NO_MEMORY;
    memcpy(data, path, first);
    memcpy(data + first, extra, second);
    int status =
        path_data(tree, method, data, first + second, 0, directory, 0, NULL);
    ufree(data);
    return status;
}

int tree_mount(struct device_session *tree, const char *path,
               const char *source) {
    return path_pair(tree, TREE_MOUNT, 0, path, source);
}

int tree_unmount(struct device_session *tree, const char *path) {
    return path_call(tree, TREE_UNMOUNT, path, 0, NULL);
}

int tree_symlink(struct device_session *tree, const char *target,
                 const char *path) {
    return path_pair(tree, TREE_SYMLINK, 0, path, target);
}

int tree_symlink_at(struct device_session *tree, uint64_t directory,
                    const char *target, const char *path) {
    return path_pair(tree, TREE_SYMLINK_AT, directory, path, target);
}

static int receive(struct device_lane *lane, void *data, size_t length) {
    size_t offset = 0;
    while (offset < length) {
        void *span;
        size_t count;
        int status = device_span(lane, &span, &count);
        if (status)
            return status;
        if (count > length - offset)
            count = length - offset;
        memcpy((char *)data + offset, span, count);
        status = device_advance(lane, count);
        if (status)
            return status;
        offset += count;
    }
    return AETHER_OK;
}

int tree_mount_next(struct device_session *tree, uint64_t *cursor, char **path,
                    char **source) {
    struct device_lane *lane;
    struct device_rpc rpc;
    size_t size = AETHER_PAGE_SIZE;
    for (;;) {
        int status = ensure(tree, TREE_ENTRIES, size, &lane);
        if (status)
            return status;
        rpc = (struct device_rpc){.method = TREE_MOUNT_NEXT, .arg = {*cursor}};
        status = device_control(tree, &rpc);
        if (status && status != AETHER_NO_SPACE)
            return status;
        if (!rpc.arg[0] || !rpc.arg[1] || rpc.arg[0] > SIZE_MAX ||
            rpc.arg[1] > SIZE_MAX - rpc.arg[0] || rpc.arg[2] <= *cursor)
            return AETHER_INVALID;
        size = (size_t)(rpc.arg[0] + rpc.arg[1]);
        if (!status)
            break;
        if (size <= lane->capacity)
            return AETHER_INVALID;
    }
    char *data = umalloc(size);
    int status = data ? receive(lane, data, size) : AETHER_NO_MEMORY;
    if (!status && (data[rpc.arg[0] - 1] || data[size - 1]))
        status = AETHER_INVALID;
    if (status) {
        ufree(data);
        (void)device_detach(tree, TREE_ENTRIES);
        return status;
    }
    *cursor = rpc.arg[2];
    *path = data;
    *source = data + rpc.arg[0];
    return AETHER_OK;
}

int tree_query_space(struct device_session *tree, uint64_t inode,
                     struct aether_fs_space *space) {
    struct device_lane *lane = NULL;
    int status = ensure(tree, TREE_ENTRIES, sizeof(*space), &lane);
    if (!status)
        status = device_control(
            tree, &(struct device_rpc){.method = TREE_SPACE, .arg = {inode}});
    if (!status)
        status = receive(lane, space, sizeof(*space));
    if (status && lane)
        (void)device_detach(tree, TREE_ENTRIES);
    return status;
}

int tree_query_volume(struct device_session *tree, uint64_t inode,
                      uint64_t *volume, bool *writable) {
    struct device_rpc rpc = {.method = TREE_VOLUME, .arg = {inode}};
    int status = device_control(tree, &rpc);
    if (!status) {
        if (volume)
            *volume = rpc.arg[0];
        if (writable)
            *writable = rpc.arg[1] != 0;
    }
    return status;
}

int tree_lookup(struct device_session *tree, const char *path, bool follow,
                struct tree_info *info) {
    return path_call(tree, TREE_LOOKUP, path, follow, info);
}

int tree_lookup_at(struct device_session *tree, uint64_t directory,
                   const char *path, bool follow, struct tree_info *info) {
    if (!directory || *path == '/')
        return tree_lookup(tree, path, follow, info);
    return path_data(tree, TREE_LOOKUP_AT, path, strlen(path), follow,
                     directory, 0, info);
}

int tree_create(struct device_session *tree, const char *path, uint32_t mode,
                struct tree_info *info) {
    return path_call(tree, TREE_CREATE, path, mode, info);
}

int tree_create_at(struct device_session *tree, uint64_t directory,
                   const char *path, uint32_t mode, struct tree_info *info) {
    return path_data(tree, TREE_CREATE_AT, path, strlen(path), mode, directory,
                     0, info);
}

int tree_remove(struct device_session *tree, const char *path, bool directory) {
    return path_call(tree, TREE_REMOVE, path, directory, NULL);
}

int tree_remove_at(struct device_session *tree, uint64_t directory,
                   const char *path, bool is_directory) {
    return path_data(tree, TREE_REMOVE_AT, path, strlen(path), is_directory,
                     directory, 0, NULL);
}

int tree_move(struct device_session *tree, uint64_t id, const char *path) {
    return path_call(tree, TREE_MOVE, path, id, NULL);
}

int tree_move_at(struct device_session *tree, uint64_t id, uint64_t directory,
                 const char *path) {
    return tree_move_at_flags(tree, id, directory, path, 0);
}

int tree_move_at_flags(struct device_session *tree, uint64_t id,
                       uint64_t directory, const char *path, uint32_t flags) {
    return path_data(tree, TREE_MOVE_AT, path, strlen(path), id, directory,
                     flags, NULL);
}

int tree_resize(struct device_session *tree, uint64_t id, uint64_t length) {
    struct device_rpc rpc = {.method = TREE_RESIZE, .arg = {id, length}};
    return device_control(tree, &rpc);
}

int tree_set_mode(struct device_session *tree, uint64_t id,
                  uint32_t permissions) {
    struct device_rpc rpc = {.method = TREE_SET_MODE, .arg = {id, permissions}};
    return device_control(tree, &rpc);
}

int tree_set_owner(struct device_session *tree, uint64_t id,
                   struct aether_identity owner) {
    return device_control(
        tree, &(struct device_rpc){.method = TREE_SET_OWNER,
                                   .arg = {id, owner.uid, owner.gid}});
}

int tree_access(struct device_session *tree, uint64_t id, uint32_t access) {
    return device_control(
        tree, &(struct device_rpc){.method = TREE_ACCESS, .arg = {id, access}});
}

int tree_write(struct device_session *tree, uint64_t id, uint64_t *offset,
               const void *data, size_t length, bool append) {
    if (!length)
        return AETHER_OK;
    struct device_lane *lane;
    int status = ensure(tree, TREE_NAMES, length, &lane);
    if (status)
        return status;
    status = send(lane, data, length);
    struct device_rpc rpc = {.method = TREE_WRITE_DATA,
                             .arg = {id, *offset, length, append}};
    if (!status)
        status = device_control(tree, &rpc);
    if (status)
        (void)device_detach(tree, TREE_NAMES);
    else
        *offset = rpc.arg[1];
    return status;
}

int tree_describe(struct device_session *tree, uint64_t id,
                  struct tree_info *info) {
    struct device_rpc rpc = {.method = TREE_DESCRIBE, .arg = {id}};
    int status = device_control(tree, &rpc);
    if (!status)
        decode(&rpc, info);
    return status;
}

static int64_t snapshot(struct device_session *tree, uint32_t method,
                        uint64_t id, struct tree_info *info) {
    struct device_rpc rpc = {.method = method, .arg = {id}};
    struct device_cap result;
    int status = device_invoke(tree, &rpc, NULL, &result);
    if (status)
        return status;
    if (!result.handle || rpc.arg[0] != id || rpc.arg[1] > result.length) {
        if (result.handle)
            (void)aether_destroy_handle(result.handle);
        return AETHER_INVALID;
    }
    decode(&rpc, info);
    return (int64_t)result.handle;
}

int64_t tree_snapshot(struct device_session *tree, uint64_t id,
                      struct tree_info *info) {
    return snapshot(tree, TREE_SNAPSHOT, id, info);
}

int64_t tree_executable(struct device_session *tree, uint64_t id,
                        struct tree_info *info) {
    return snapshot(tree, TREE_EXECUTABLE, id, info);
}

int64_t tree_map(struct device_session *tree, uint64_t id, bool writable) {
    struct device_rpc rpc = {.method = TREE_MAP, .arg = {id, writable}};
    struct device_cap result;
    int status = device_invoke(tree, &rpc, NULL, &result);
    if (status)
        return status;
    return result.handle ? (int64_t)result.handle : AETHER_INVALID;
}

int tree_child(struct device_session *tree, uint64_t parent, uint64_t *cursor,
               char **name, struct tree_info *info) {
    struct device_lane *lane;
    size_t need = AETHER_PAGE_SIZE;
    struct device_rpc rpc;
    for (;;) {
        int status = ensure(tree, TREE_ENTRIES, need, &lane);
        if (status)
            return status;
        rpc =
            (struct device_rpc){.method = TREE_CHILD, .arg = {parent, *cursor}};
        status = device_control(tree, &rpc);
        if (!status)
            break;
        if (status != AETHER_NO_SPACE || rpc.arg[4] <= lane->capacity ||
            rpc.arg[4] > SIZE_MAX)
            return status;
        need = (size_t)rpc.arg[4];
    }
    if (rpc.arg[4] <= sizeof(uint32_t) || rpc.arg[4] > lane->capacity)
        return AETHER_INVALID;
    uint32_t gid;
    size_t bytes = (size_t)rpc.arg[4] - sizeof(gid);
    char *entry = umalloc(bytes + 1);
    if (!entry) {
        (void)device_detach(tree, TREE_ENTRIES);
        return AETHER_NO_MEMORY;
    }
    int status = receive(lane, &gid, sizeof(gid));
    if (!status)
        status = receive(lane, entry, bytes);
    if (status) {
        ufree(entry);
        (void)device_detach(tree, TREE_ENTRIES);
        return status;
    }
    entry[bytes] = 0;
    *name = entry;
    *cursor = rpc.arg[5];
    decode(&rpc, info);
    info->owner.gid = gid;
    return AETHER_OK;
}

int tree_commit(struct device_session *tree, uint64_t id, uint64_t offset,
                size_t length) {
    if (!(tree->features & TREE_WRITEBACK) || !length)
        return AETHER_OK;
    struct device_rpc rpc = {.method = TREE_COMMIT,
                             .arg = {id, offset, length}};
    return device_control(tree, &rpc);
}

int tree_flush(struct device_session *tree) {
    if (!tree->channel)
        return AETHER_NOT_FOUND;
    if (!(tree->features & TREE_WRITEBACK))
        return AETHER_OK;
    return device_control(tree, &(struct device_rpc){.method = TREE_FLUSH});
}

int tree_lock(struct device_session *tree, uint64_t id, uint64_t offset,
              uint64_t length, bool shared) {
    if (!(tree->features & TREE_ADVISORY_LOCKS))
        return AETHER_NOT_SUPPORTED;
    struct device_rpc rpc = {.method = TREE_LOCK,
                             .arg = {id, offset, length, shared}};
    return device_control(tree, &rpc);
}

int tree_unlock(struct device_session *tree, uint64_t id, uint64_t offset,
                uint64_t length) {
    if (!(tree->features & TREE_ADVISORY_LOCKS))
        return AETHER_NOT_SUPPORTED;
    struct device_rpc rpc = {.method = TREE_UNLOCK,
                             .arg = {id, offset, length}};
    return device_control(tree, &rpc);
}
