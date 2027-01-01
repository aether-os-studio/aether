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
                               .modified = rpc->arg[3]};
}

static int path_call(struct device_session *tree, uint32_t method,
                     const char *path, uint64_t arg, struct tree_info *info) {
    struct device_lane *lane;
    size_t length = strlen(path);
    if (!length)
        return AETHER_NOT_FOUND;
    int status = ensure(tree, TREE_NAMES, length, &lane);
    if (status)
        return status;
    for (size_t at = 0; at < length;) {
        void *span;
        size_t size;
        status = device_span(lane, &span, &size);
        if (status)
            goto reset;
        if (size > length - at)
            size = length - at;
        memcpy(span, path + at, size);
        status = device_advance(lane, size);
        if (status)
            goto reset;
        at += size;
    }
    struct device_rpc rpc = {.method = method, .arg = {length, arg}};
    status = device_control(tree, &rpc);
    if (status == AETHER_TIMED_OUT || status == AETHER_BUSY)
        goto reset;
    if (!status && info)
        decode(&rpc, info);
    return status;
reset:
    (void)device_detach(tree, TREE_NAMES);
    return status;
}

int tree_lookup(struct device_session *tree, const char *path, bool follow,
                struct tree_info *info) {
    return path_call(tree, TREE_LOOKUP, path, follow, info);
}

int tree_create(struct device_session *tree, const char *path, uint32_t mode,
                struct tree_info *info) {
    return path_call(tree, TREE_CREATE, path, mode, info);
}

int tree_remove(struct device_session *tree, const char *path, bool directory) {
    return path_call(tree, TREE_REMOVE, path, directory, NULL);
}

int tree_move(struct device_session *tree, uint64_t id, const char *path) {
    return path_call(tree, TREE_MOVE, path, id, NULL);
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

int tree_describe(struct device_session *tree, uint64_t id,
                  struct tree_info *info) {
    struct device_rpc rpc = {.method = TREE_DESCRIBE, .arg = {id}};
    int status = device_control(tree, &rpc);
    if (!status)
        decode(&rpc, info);
    return status;
}

int64_t tree_snapshot(struct device_session *tree, uint64_t id,
                      struct tree_info *info) {
    struct device_rpc rpc = {.method = TREE_SNAPSHOT, .arg = {id}};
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
    if (!rpc.arg[4] || rpc.arg[4] > lane->capacity)
        return AETHER_INVALID;
    size_t bytes = (size_t)rpc.arg[4];
    char *entry = umalloc(bytes + 1);
    if (!entry) {
        (void)device_detach(tree, TREE_ENTRIES);
        return AETHER_NO_MEMORY;
    }
    for (size_t at = 0; at < bytes;) {
        void *span;
        size_t size;
        if (device_span(lane, &span, &size) || size > bytes - at) {
            ufree(entry);
            return AETHER_INVALID;
        }
        memcpy(entry + at, span, size);
        (void)device_advance(lane, size);
        at += size;
    }
    entry[bytes] = 0;
    *name = entry;
    *cursor = rpc.arg[5];
    decode(&rpc, info);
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
