#include <aether/fs.h>
#include <aether/string.h>

_Static_assert(sizeof(struct aether_fs_control) == AETHER_IPC_CONTROL_SIZE,
               "filesystem control ABI");
_Static_assert(sizeof(struct aether_fs_stat) == 64, "filesystem stat ABI");
_Static_assert(sizeof(struct aether_fs_dirent) == 280, "filesystem dirent ABI");

int aether_fs_connect(aether_handle_t endpoint, aether_handle_t reply,
                      uint64_t cookie) {
    struct aether_fs_control control = {.version = AETHER_FS_VERSION,
                                        .operation = AETHER_FS_CONNECT};
    struct aether_message message = {.capability = reply,
                                     .cookie = cookie,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(endpoint, &message);
}

/* The one place a request is built, whatever it carries. */
static int send_request(aether_handle_t session, uint32_t operation,
                        uint64_t inode, uint64_t offset, aether_handle_t memory,
                        uint32_t length, uint64_t mode, uint64_t uid,
                        uint64_t gid, uint64_t cookie) {
    if (length > AETHER_FS_MAX_TRANSFER || (memory == 0) != (length == 0))
        return AETHER_INVALID;
    struct aether_fs_control control = {.version = AETHER_FS_VERSION,
                                        .operation = operation,
                                        .inode = inode,
                                        .offset = offset,
                                        .length = length,
                                        .mode = mode,
                                        .uid = uid,
                                        .gid = gid};
    struct aether_message message = {
        .memory = memory,
        .cookie = cookie,
        .length = length,
        .control_length = sizeof(control),
        .rights = memory == 0 ? 0
                              : AETHER_RIGHT_READ | AETHER_RIGHT_WRITE |
                                    AETHER_RIGHT_MAP};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(session, &message);
}

int aether_fs_request(aether_handle_t session, uint32_t operation,
                      uint64_t inode, uint64_t offset, aether_handle_t memory,
                      uint32_t length, uint64_t cookie) {
    return send_request(session, operation, inode, offset, memory, length, 0, 0,
                        0, cookie);
}

int aether_fs_identity(aether_handle_t session, uint32_t operation,
                       uint64_t inode, aether_handle_t memory, uint32_t length,
                       uint64_t mode, uint64_t uid, uint64_t gid,
                       uint64_t cookie) {
    /* A creation names a name inside a directory and never an offset into
     * anything: the parent is the whole of where it goes. */
    return send_request(session, operation, inode, 0, memory, length, mode, uid,
                        gid, cookie);
}

int aether_fs_chown(aether_handle_t session, uint64_t inode, uint64_t uid,
                    uint64_t gid, uint64_t cookie) {
    /* No offset, no length and no mode: an ownership is two numbers and there
     * is nothing else about it. */
    return aether_fs_identity(session, AETHER_FS_CHOWN, inode, 0, 0, 0, uid,
                              gid, cookie);
}

int aether_fs_decode(const struct aether_completion *completion,
                     struct aether_fs_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    /* The version is the whole of what is checked here. */
    if (control->version != AETHER_FS_VERSION)
        return AETHER_NOT_SUPPORTED;
    return AETHER_OK;
}
