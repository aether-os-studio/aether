#include "command.h"
#include <aether/ambus.h>
#include <aether/tty.h>

int command(int argc, const char *const *argv) {
    uint64_t uid, gid;
    if (argc < 4 || !number(argv[1], &uid) || !number(argv[2], &gid) ||
        uid >= AETHER_ID_UNCHANGED || gid >= AETHER_ID_UNCHANGED)
        return error("usage: runas UID GID COMMAND [ARG...]", AETHER_INVALID);
    struct aether_program_info caller;
    int status = aether_program_info(AETHER_CURRENT_THREAD, &caller);
    if (status || caller.identity.uid)
        return error("credentials", status ? status : AETHER_DENIED);
    char *path = absolute(argv[3]);
    if (!path)
        return error(argv[3], AETHER_INVALID);
    status = root();
    if (status) {
        ufree(path);
        return error("fs/root", status);
    }
    struct tree_images images;
    struct aether_image_source source = tree_images_open(&images, &tree);
    const char *environment[] = {"PATH=/bin:/usr/bin", "HOME=/tmp", "PWD=/tmp",
                                 "TERM=vt100"};
    struct aether_spawn_options options = {
        .identity = {(uint32_t)uid, (uint32_t)gid},
        .reserved = AETHER_SPAWN_IDENTITY,
        .endpoint = boot->endpoint,
        .endpoint_rights = AMBUS_CHANNEL_RIGHTS,
        .argument_count = (uint32_t)(argc - 3),
        .argv = argv + 3,
        .environment_count = sizeof(environment) / sizeof(*environment),
        .envp = environment,
        .inherit = inherit_stdio,
        .context = "/tmp",
        .stack_size = 2U * 1024 * 1024};
    int64_t child = aether_process_prepare_source(&source, path, &options);
    ufree(path);
    if (child < 0)
        return error(argv[3], (int)child);

    aether_handle_t handle = (aether_handle_t)child;
    struct device_session tty = {0};
    struct device_rpc owner = {.method = TTY_SET_OWNER, .arg = {uid}};
    bool switched = false;
    if (input_on_console()) {
        status =
            device_connect(&tty, boot->endpoint, "tty/0", TTY_PROTOCOL, 0, 0);
        if (!status) {
            status = device_control(&tty, &owner);
            switched = !status;
        }
        if (status == AETHER_TIMED_OUT || status == AETHER_NOT_FOUND)
            status = AETHER_OK;
    }
    if (!status)
        status = aether_unblock_thread(handle);
    if (!status) {
        do {
            status =
                aether_wait_programs(&handle, 1, NULL, 0, AETHER_WAIT_FOREVER);
        } while (status == AETHER_INTERRUPTED);
    }
    struct aether_program_info result;
    if (!status)
        status = aether_program_info(handle, &result);
    if (switched) {
        int restored = device_control(&tty, &owner);
        if (!status)
            status = restored;
    }
    if (tty.channel)
        device_disconnect(&tty);
    (void)aether_destroy_handle(handle);
    if (status)
        return error(argv[3], status);
    return result.exit_reason != AETHER_EXIT_NORMAL || result.exit_code;
}
