#include <aether/fs.h>

_Static_assert(sizeof(struct aether_fs_stat) == 64, "file metadata ABI");
_Static_assert(sizeof(struct aether_fs_dirent) == 280, "directory entry ABI");

int fs_connect(struct fs_session *session, aether_handle_t bus,
               const char *name, uint64_t required, size_t capacity) {
    *session = (struct fs_session){0};
    int status = device_connect(&session->device, bus, name, AETHER_FS_PROTOCOL,
                                required, AETHER_FS_MUTATE);
    if (!status) {
        status = device_attach(&session->device, AETHER_FS_DATA, DEVICE_WINDOW,
                               capacity, &session->window);
        if (status)
            device_disconnect(&session->device);
    }
    return status;
}

int fs_control(struct fs_session *session, const struct fs_command *command,
               uint32_t *completed) {
    if (!device_window(session->window, command->start, command->length))
        return AETHER_INVALID;
    struct device_rpc rpc = {
        .method = command->operation,
        .arg = {command->inode, command->position, command->start,
                command->length, command->mode,
                (uint64_t)command->gid << 32 | command->uid}};
    int status = device_control(&session->device, &rpc);
    if (!status && rpc.arg[0] > command->length)
        return AETHER_INVALID;
    if (completed)
        *completed = status ? 0 : (uint32_t)rpc.arg[0];
    return status;
}
