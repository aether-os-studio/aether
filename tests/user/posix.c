#include <aether/posix.h>
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/exec.h>
#include <aether/process.h>
#include <aether/console.h>
#include <aether/terminal.h>

#define SCRATCH_ADDRESS UINT64_C(0x50000000)

static struct aether_posix_client client;

static int fail(unsigned int line) {
    char message[] = "posix: check failed at line 0000";
    for (unsigned int index = 0; index < 4; ++index) {
        message[sizeof(message) - 2 - index] = '0' + line % 10;
        line /= 10;
    }
    (void)aether_log_print(AETHER_LOG_ERROR, message, sizeof(message) - 1);
    return AETHER_FAULT;
}

static int exchange(struct aether_posix_control *control,
                    aether_handle_t capability, uint64_t length,
                    uint32_t rights, aether_handle_t *received) {
    uint64_t cookie = ++client.next_cookie;
    int result = aether_posix_submit(&client, control, capability, length,
                                     rights, cookie);
    if (result != AETHER_OK)
        return result;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
        (control->operation == AETHER_POSIX_WAIT &&
                 (control->arguments[1] & AETHER_POSIX_WNOHANG) == 0
             ? UINT64_C(90000000000)
             : UINT64_C(5000000000));
    for (;;) {
        uint64_t returned;
        result = aether_posix_receive(&client, control, received, &returned);
        if (result == AETHER_OK)
            return returned == cookie ? control->status : AETHER_INVALID;
        if (result != AETHER_BUSY)
            return result;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline) {
            const char failure[] = "posix: request timed out";
            (void)aether_log_print(AETHER_LOG_ERROR, failure,
                                   sizeof(failure) - 1);
            return result;
        }
        (void)aether_queue_wait(client.queue, (void *)client.queue_address,
                                deadline);
    }
}

static int command(uint32_t operation, uint64_t first, uint64_t second,
                   uint64_t third, uint64_t fourth,
                   struct aether_posix_control *response) {
    *response = (struct aether_posix_control){
        .version = AETHER_POSIX_VERSION,
        .operation = operation,
        .arguments = {first, second, third, fourth}};
    aether_handle_t received = 0;
    int result = exchange(response, 0, 0, 0, &received);
    if (received != 0) {
        (void)aether_destroy_handle(received);
        return AETHER_INVALID;
    }
    return result;
}

static int snapshot(uint32_t descriptor, struct aether_posix_snapshot *state) {
    return aether_posix_snapshot((void *)client.view_address, descriptor,
                                 state);
}

static int same(const char *left, const char *right) {
    while (*left != 0 && *left == *right) {
        ++left;
        ++right;
    }
    return *left == *right;
}

static void foreign_requests(uint64_t argument) {
    const aether_handle_t *channels = (void *)argument;
    int result = aether_console_request(channels[0], AETHER_CONSOLE_CLOSE, 0, 0,
                                        0, 0, 99);
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_UMASK,
                                           .arguments = {077}};
    struct aether_message message = {.cookie = 99,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    if (result == AETHER_OK)
        result = aether_channel_send(channels[1], &message);
    aether_thread_exit(result);
}

static int check_foreign_connection(aether_handle_t console, size_t page) {
    int64_t handles = aether_handle_space_create();
    int64_t memory =
        aether_memory_create(4 * page, AETHER_PROT_READ | AETHER_PROT_WRITE);
    uintptr_t address = SCRATCH_ADDRESS + UINT64_C(0x20000);
    if (handles < 0 || memory < 0 ||
        aether_map_fixed(0, address, (uint64_t)memory, 0, 4 * page,
                         AETHER_PROT_READ | AETHER_PROT_WRITE) != AETHER_OK)
        return fail(__LINE__);
    int64_t copied =
        aether_duplicate_handle(console, (uint64_t)handles, AETHER_RIGHT_WRITE);
    if (copied < 0)
        return fail(__LINE__);
    aether_handle_t channels[2] = {(uint64_t)copied};
    copied = aether_duplicate_handle(client.session, (uint64_t)handles,
                                     AETHER_RIGHT_WRITE);
    if (copied < 0)
        return fail(__LINE__);
    channels[1] = (uint64_t)copied;
    struct aether_thread_options options = {
        .handle_space = (uint64_t)handles,
        .entry = (uintptr_t)foreign_requests,
        .stack = aether_thread_entry_stack(address + 4 * page),
        .argument = (uintptr_t)channels,
        .cpu = AETHER_CPU_ANY};
    int64_t thread = aether_thread_create(&options);
    struct aether_program_info own, foreign;
    if (thread < 0 || aether_program_info(0, &own) != AETHER_OK ||
        aether_program_info((uint64_t)thread, &foreign) != AETHER_OK ||
        own.identifier == foreign.identifier ||
        aether_unblock_thread((uint64_t)thread) != AETHER_OK)
        return fail(__LINE__);
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(1000000000);
    struct aether_thread_info info;
    do {
        if (aether_thread_info((uint64_t)thread, &info) != AETHER_OK)
            return fail(__LINE__);
        if (info.state == AETHER_THREAD_DEAD)
            break;
        (void)aether_yield();
    } while ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    if (info.state != AETHER_THREAD_DEAD ||
        info.exit_reason != AETHER_EXIT_NORMAL || info.exit_code != AETHER_OK)
        return fail(__LINE__);
    struct aether_posix_control control = {0};
    aether_handle_t received = 0;
    uint64_t cookie = 0;
    int result;
    for (;;) {
        result = aether_posix_receive(&client, &control, &received, &cookie);
        if (result != AETHER_BUSY)
            break;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            break;
        result = aether_queue_wait(client.queue, (void *)client.queue_address,
                                   deadline);
        if (result != AETHER_OK && result != AETHER_INTERRUPTED)
            break;
    }
    if (result != AETHER_OK || cookie != 99 || received != 0 ||
        control.operation != AETHER_POSIX_UMASK)
        return fail(__LINE__);
    (void)aether_destroy_handle((uint64_t)thread);
    (void)aether_destroy_handle((uint64_t)handles);
    (void)aether_unmap(0, address, 4 * page);
    (void)aether_destroy_handle((uint64_t)memory);
    return AETHER_OK;
}

static int check_console_authority(const struct aether_bootstrap *bootstrap) {
    int64_t endpoint =
        ambus_resolve(bootstrap->endpoint, "console/0", UINT64_C(1000000000));
    int64_t queue = aether_queue_create(8);
    if (endpoint < 0 || queue < 0)
        return fail(__LINE__);
    int64_t queue_address = aether_queue_map((uint64_t)queue, 0, 0);
    if (queue_address < 0)
        return fail(__LINE__);
    const struct aether_queue_header *mapping =
        (const struct aether_queue_header *)(uintptr_t)queue_address;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return fail(__LINE__);
    int64_t reply = aether_channel_create((uint64_t)queue);
    int64_t memory = aether_memory_create(info.page_size,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    uintptr_t address = SCRATCH_ADDRESS + UINT64_C(0x10000);
    if (reply < 0 || memory < 0 ||
        aether_map_fixed(0, address, (uint64_t)memory, 0, info.page_size,
                         AETHER_PROT_READ | AETHER_PROT_WRITE) != AETHER_OK)
        return fail(__LINE__);
    struct aether_terminal_route *route = (void *)address;
    *route = (struct aether_terminal_route){
        .version = AETHER_TERMINAL_ROUTE_VERSION, .size = sizeof(*route)};
    aether_handle_t session = 0;
    uint32_t descriptor = UINT32_MAX;
    for (unsigned int stage = 0; stage < 5; ++stage) {
        if (stage == 1) {
            static const char path[] = "/dev/console";
            memcpy((void *)address, path, sizeof(path));
            struct aether_posix_control opened = {
                .version = AETHER_POSIX_VERSION,
                .operation = AETHER_POSIX_OPEN,
                .arguments = {AETHER_POSIX_READ, 0, AETHER_POSIX_OPEN_NOCTTY}};
            aether_handle_t received = 0;
            if (exchange(&opened, (uint64_t)memory, sizeof(path),
                         AETHER_RIGHT_READ | AETHER_RIGHT_MAP,
                         &received) != AETHER_OK ||
                received == 0 || opened.arguments[0] >= AETHER_POSIX_FD_LIMIT)
                return fail(__LINE__);
            descriptor = (uint32_t)opened.arguments[0];
            (void)aether_destroy_handle(received);
            *route = (struct aether_terminal_route){
                .version = AETHER_TERMINAL_ROUTE_VERSION,
                .size = sizeof(*route)};
        }
        if (stage == 3) {
            struct aether_posix_control closed;
            if (command(AETHER_POSIX_FD_CLOSE, descriptor, 0, 0, 0, &closed) !=
                AETHER_OK)
                return fail(__LINE__);
        }
        if (stage == 4) {
            struct aether_posix_control installed = {
                .version = AETHER_POSIX_VERSION,
                .operation = AETHER_POSIX_FD_INSTALL,
                .arguments = {0, AETHER_POSIX_READ, UINT64_MAX - 1, 0}};
            aether_handle_t received = 0;
            if (exchange(&installed, (uint64_t)endpoint, 0,
                         AMBUS_CHANNEL_RIGHTS, &received) != AETHER_OK ||
                received != 0)
                return fail(__LINE__);
            descriptor = (uint32_t)installed.arguments[0];
        }
        uint32_t operation = stage == 2   ? AETHER_CONSOLE_BIND_TERMINAL
                             : stage == 4 ? AETHER_CONSOLE_READ
                                          : AETHER_CONSOLE_CONNECT;
        int result =
            operation == AETHER_CONSOLE_CONNECT
                ? aether_console_connect((uint64_t)endpoint, (uint64_t)reply,
                                         AETHER_CONSOLE_READABLE, stage + 1)
                : aether_console_request(session, operation, (uint64_t)memory,
                                         0, sizeof(*route), 0, stage + 1);
        if (result != AETHER_OK)
            return fail(__LINE__);
        uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                            UINT64_C(1000000000);
        struct aether_completion completion;
        aether_handle_t received;
        while ((result = aether_queue_receive((uint64_t)queue, mapping,
                                              &completion, &received)) ==
               AETHER_BUSY) {
            if (aether_queue_wait((uint64_t)queue, mapping, deadline) !=
                AETHER_OK)
                return fail(__LINE__);
        }
        struct aether_console_control control;
        if (result != AETHER_OK || completion.cookie != stage + 1 ||
            aether_console_decode(&completion, &control) != AETHER_OK ||
            control.operation != operation ||
            control.status != (stage == 1 ? AETHER_OK : AETHER_DENIED) ||
            (stage == 1 ? received == 0 : received != 0))
            return fail(__LINE__);
        if (stage == 1) {
            session = received;
            if (check_foreign_connection(session, info.page_size) != AETHER_OK)
                return fail(__LINE__);
        }
    }
    struct aether_posix_control closed;
    if (command(AETHER_POSIX_FD_CLOSE, descriptor, 0, 0, 0, &closed) !=
        AETHER_OK)
        return fail(__LINE__);
    (void)aether_channel_close((uint64_t)reply);
    (void)aether_destroy_handle(session);
    (void)aether_destroy_handle((uint64_t)reply);
    (void)aether_destroy_handle((uint64_t)endpoint);
    (void)aether_unmap(0, SCRATCH_ADDRESS, mapping->mapping_size);
    (void)aether_destroy_handle((uint64_t)queue);
    (void)aether_unmap(0, address, info.page_size);
    (void)aether_destroy_handle((uint64_t)memory);
    return AETHER_OK;
}

static int image_request(uint32_t operation, const char *path,
                         const char *phase, uint32_t abi, uint64_t flags,
                         uint64_t terminal,
                         struct aether_posix_control *control) {
    int64_t memory = aether_memory_create(AETHER_EXEC_MAX_BYTES,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int result = aether_map_fixed(0, SCRATCH_ADDRESS, (uint64_t)memory, 0,
                                  AETHER_EXEC_MAX_BYTES,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (result != AETHER_OK) {
        (void)aether_destroy_handle((uint64_t)memory);
        return result;
    }
    const char *arguments[] = {"custom-name", phase, "last"};
    const char *environment[] = {"CHECK=keep"};
    const struct aether_spawn_options options = {
        .abi = abi,
        .argument_count = abi == AETHER_EXEC_NATIVE ? 2 : 3,
        .environment_count = 1,
        .argv = arguments,
        .envp = environment};
    int64_t size = aether_exec_pack((void *)SCRATCH_ADDRESS,
                                    AETHER_EXEC_MAX_BYTES, path, &options);
    result = size < 0 ? (int)size : AETHER_OK;
    if (result == AETHER_OK) {
        *control =
            (struct aether_posix_control){.version = AETHER_POSIX_VERSION,
                                          .operation = operation,
                                          .arguments = {flags, terminal}};
        aether_handle_t received = 0;
        result = exchange(control, (uint64_t)memory, (uint64_t)size,
                          AETHER_RIGHT_READ | AETHER_RIGHT_MAP, &received);
        if (received != 0) {
            (void)aether_destroy_handle(received);
            result = AETHER_INVALID;
        }
    }
    (void)aether_unmap(0, SCRATCH_ADDRESS, AETHER_EXEC_MAX_BYTES);
    (void)aether_destroy_handle((uint64_t)memory);
    return result;
}

#define PARALLEL_PROCESSES 12U
#define PARALLEL_STATUS 46U

static int parallel_child(void) {
    struct aether_posix_control control;
    struct aether_posix_snapshot state;
    if (snapshot(0, &state) != AETHER_OK)
        return fail(__LINE__);
    uint32_t mask = state.pid & 0777U;
    if (command(AETHER_POSIX_UMASK, mask, 0, 0, 0, &control) != AETHER_OK)
        return fail(__LINE__);
    for (unsigned int index = 0; index < 128; ++index) {
        if (index % 4 == 0)
            (void)aether_wait_queues(
                NULL, 0,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    UINT64_C(100000));
        if (command(AETHER_POSIX_UMASK, mask, 0, 0, 0, &control) != AETHER_OK ||
            control.arguments[0] != mask)
            return fail(__LINE__);
    }
    const char *script =
        (state.pid & 1U) != 0 ? "/tests/shebang.sh" : "/tests/shebang-bare.sh";
    uint64_t status = (state.pid & 1U) != 0 ? 44U : 45U;
    if (image_request(AETHER_POSIX_SPAWN_IMAGE, script, "after",
                      AETHER_EXEC_NATIVE, 0, 0, &control) != AETHER_OK ||
        command(AETHER_POSIX_WAIT, control.arguments[0], 0, 0, 0, &control) !=
            AETHER_OK ||
        control.arguments[1] != (status << 8))
        return fail(__LINE__);
    (void)image_request(AETHER_POSIX_EXEC, "/tests/posix.elf", "parallel-exec",
                        AETHER_EXEC_NATIVE, 0, 0, &control);
    return fail(__LINE__);
}

static int check_parallel_processes(void) {
    for (unsigned int round = 0; round < 3; ++round) {
        uint64_t children[PARALLEL_PROCESSES];
        struct aether_posix_control control;
        for (unsigned int index = 0; index < PARALLEL_PROCESSES; ++index) {
            if (image_request(AETHER_POSIX_SPAWN_IMAGE, "/tests/posix.elf",
                              "parallel", AETHER_EXEC_NATIVE, 0, 0,
                              &control) != AETHER_OK)
                return fail(__LINE__);
            children[index] = control.arguments[0];
        }
        for (unsigned int index = 0; index < PARALLEL_PROCESSES; ++index)
            if (command(AETHER_POSIX_WAIT, children[index], 0, 0, 0,
                        &control) != AETHER_OK ||
                control.arguments[0] != children[index] ||
                control.arguments[1] != ((uint64_t)PARALLEL_STATUS << 8))
                return fail(__LINE__);
    }
    const char passed[] =
        "posix: 12 concurrent processes, spawn/exec and worker reuse passed";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* A fork made by a program the server did not start. */

#define FORK_CHILD_STATUS 77
#define FORK_STACK_SIZE 65536U

/* A stack of the child's own. */
static uint8_t fork_stack[FORK_STACK_SIZE] __attribute__((aligned(16)));

static _Noreturn void fork_child(aether_handle_t endpoint) {
    const struct aether_bootstrap *bootstrap = aether_entry_bootstrap();
    struct aether_posix_client child;
    int result = AETHER_FAULT;
    if (bootstrap != NULL) {
        /* The endpoint the server duplicated for this side of the fork, in
         * place of the one the parent reached the server through: connecting
         * with it is what `BIND` means, and it is how the child's channel comes
         * to be the one the server already made for it. */
        struct aether_bootstrap inherited = *bootstrap;
        inherited.posix = endpoint;
        result = aether_posix_open(&child, &inherited);
    }
    if (result != AETHER_OK)
        aether_program_exit(127);
    struct aether_posix_control ready = {.version = AETHER_POSIX_VERSION,
                                         .operation = AETHER_POSIX_CLONE_READY,
                                         .arguments = {AETHER_OK}};
    struct aether_message message = {.cookie = ++child.next_cookie,
                                     .control_length = sizeof(ready)};
    memcpy(message.control, &ready, sizeof(ready));
    if (aether_channel_send(child.session, &message) != AETHER_OK)
        aether_program_exit(127);
    aether_posix_dispose(&child);
    aether_program_exit(FORK_CHILD_STATUS);
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->management != 0)
        return fail(__LINE__);
    int result = aether_posix_open(&client, bootstrap);
    if (result != AETHER_OK)
        return result;
    struct aether_bootstrap fresh = *bootstrap;
    fresh.posix = 0;
    struct aether_posix_client duplicate;
    result = aether_posix_open(&duplicate, &fresh);
    if (result != AETHER_EXISTS)
        return fail(__LINE__);
    struct aether_posix_snapshot state;
    struct aether_posix_control control;
    if (bootstrap->posix != 0) {
        const char *const *arguments = (void *)bootstrap->argv;
        const char *const *environment = (void *)bootstrap->envp;
        /* A program started through a `#!` line. */
        if (bootstrap->argument_count == 4 &&
            bootstrap->environment_count == 1 &&
            same(arguments[0], "/tests/posix.elf") &&
            same(arguments[1], "scripted") &&
            same(arguments[2], "/tests/shebang.sh") &&
            same(arguments[3], "after") && arguments[4] == NULL &&
            same(environment[0], "CHECK=keep"))
            return 44;
        if (bootstrap->argument_count == 3 &&
            bootstrap->environment_count == 1 &&
            same(arguments[0], "/tests/posix.elf") &&
            same(arguments[1], "/tests/shebang-bare.sh") &&
            same(arguments[2], "after") && arguments[3] == NULL &&
            same(environment[0], "CHECK=keep"))
            return 45;
        if (bootstrap->argument_count != 2 ||
            bootstrap->environment_count != 1 ||
            !same(arguments[0], "custom-name") ||
            !same(environment[0], "CHECK=keep") || arguments[2] != NULL ||
            environment[1] != NULL)
            return fail(__LINE__);
        if (same(arguments[1], "parallel"))
            return parallel_child();
        if (same(arguments[1], "parallel-exec"))
            return (int)PARALLEL_STATUS;
        if (same(arguments[1], "after")) {
            if (snapshot(0, &state) != AETHER_OK || state.object != 0 ||
                snapshot(7, &state) != AETHER_OK || state.object == 0 ||
                state.offset != 18)
                return fail(__LINE__);
            (void)image_request(AETHER_POSIX_EXEC, "/tests/startup.elf",
                                "startup", AETHER_EXEC_SYSV, 0, 0, &control);
            return fail(__LINE__);
        }
        if (same(arguments[1], "session"))
            return snapshot(0, &state) == AETHER_OK && state.sid == state.pid &&
                           state.pgid == state.pid && state.ppid != 0 &&
                           command(AETHER_POSIX_GETSID, state.ppid, 0, 0, 0,
                                   &control) == AETHER_OK &&
                           control.arguments[0] != state.sid
                       ? 43
                       : AETHER_FAULT;
        if (!same(arguments[1], "before"))
            return fail(__LINE__);
        if (snapshot(0, &state) != AETHER_OK || state.pid == state.ppid ||
            state.ppid == 0 || state.object == 0 || state.offset != 11)
            return fail(__LINE__);
        if (snapshot(5, &state) != AETHER_OK || state.object != 0)
            return fail(__LINE__);
        if (snapshot(7, &state) != AETHER_OK || state.object == 0)
            return fail(__LINE__);
        result = command(AETHER_POSIX_FD_SEEK, 0, 7, 1, 0, &control);
        if (result != AETHER_OK || control.arguments[0] != 18)
            return fail(__LINE__);
        result = command(AETHER_POSIX_FD_SETFD, 0, AETHER_POSIX_FD_CLOEXEC, 0,
                         0, &control);
        if (result != AETHER_OK)
            return result;
        result = image_request(AETHER_POSIX_EXEC, "/does-not-exist", "after",
                               AETHER_EXEC_NATIVE, 0, 0, &control);
        if (result != AETHER_NOT_FOUND || snapshot(0, &state) != AETHER_OK ||
            state.object == 0 ||
            state.descriptor_flags != AETHER_POSIX_FD_CLOEXEC)
            return fail(__LINE__);
        (void)image_request(AETHER_POSIX_EXEC, "/tests/posix.elf", "after",
                            AETHER_EXEC_NATIVE, 0, 0, &control);
        return fail(__LINE__);
    }
    if (check_console_authority(bootstrap) != AETHER_OK)
        return fail(__LINE__);
    int64_t device =
        ambus_resolve(bootstrap->endpoint, "console/0", UINT64_C(5000000000));
    if (device < 0)
        return (int)device;
    control = (struct aether_posix_control){
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_INSTALL,
        .arguments = {0, AETHER_POSIX_READ, 2, 0}};
    aether_handle_t received;
    result = exchange(&control, (uint64_t)device, 0, AMBUS_CHANNEL_RIGHTS,
                      &received);
    (void)aether_destroy_handle((uint64_t)device);
    if (result != AETHER_OK || received != 0 || control.arguments[0] != 0)
        return fail(__LINE__);
    result = command(AETHER_POSIX_FD_DUP, 0, 5, 1, AETHER_POSIX_FD_CLOEXEC,
                     &control);
    if (result != AETHER_OK || control.arguments[0] != 5)
        return fail(__LINE__);
    result = command(AETHER_POSIX_FD_DUP, 0, 7, 1, 0, &control);
    if (result != AETHER_OK)
        return result;
    result = command(AETHER_POSIX_FD_SEEK, 0, 11, 0, 0, &control);
    if (result != AETHER_OK)
        return result;
    if (snapshot(0, &state) != AETHER_OK)
        return fail(__LINE__);
    uint32_t session = state.sid, group = state.pgid;
    const struct {
        uint64_t flags, terminal;
        int error;
    } rejected[] = {{AETHER_POSIX_SPAWN_CTTY, 0, AETHER_INVALID},
                    {AETHER_POSIX_SPAWN_SETSID | AETHER_POSIX_SPAWN_CTTY, 5,
                     AETHER_BAD_HANDLE},
                    {AETHER_POSIX_SPAWN_SETSID | AETHER_POSIX_SPAWN_CTTY, 0,
                     AETHER_POSIX_NOT_TERMINAL}};
    for (size_t index = 0; index < sizeof(rejected) / sizeof(rejected[0]);
         ++index) {
        result =
            image_request(AETHER_POSIX_SPAWN_IMAGE, "/tests/posix.elf",
                          "session", AETHER_EXEC_NATIVE, rejected[index].flags,
                          rejected[index].terminal, &control);
        if (result != rejected[index].error ||
            command(AETHER_POSIX_WAIT, UINT64_MAX, AETHER_POSIX_WNOHANG, 0, 0,
                    &control) != AETHER_NOT_FOUND ||
            snapshot(0, &state) != AETHER_OK || state.sid != session ||
            state.pgid != group || state.offset != 11)
            return fail(__LINE__);
    }
    result = image_request(AETHER_POSIX_SPAWN_IMAGE, "/tests/posix.elf",
                           "session", AETHER_EXEC_NATIVE,
                           AETHER_POSIX_SPAWN_SETSID, 0, &control);
    if (result != AETHER_OK || control.arguments[0] == 0 ||
        command(AETHER_POSIX_WAIT, control.arguments[0], 0, 0, 0, &control) !=
            AETHER_OK ||
        control.arguments[1] != (43U << 8))
        return fail(__LINE__);
    result = image_request(AETHER_POSIX_SPAWN_IMAGE, "/tests/posix.elf",
                           "before", AETHER_EXEC_NATIVE, 0, 0, &control);
    if (result != AETHER_OK || control.arguments[0] == 0)
        return fail(__LINE__);
    uint64_t child = control.arguments[0];
    result = command(AETHER_POSIX_WAIT, child, 0, 0, 0, &control);
    if (result != AETHER_OK || control.arguments[0] != child ||
        control.arguments[1] != (42U << 8)) {
        char failure[] = "posix: startup wait status=0x0000000000000000";
        for (unsigned int index = 0; index < 16; ++index)
            failure[sizeof(failure) - 2 - index] =
                "0123456789abcdef"[(control.arguments[1] >> (4 * index)) & 15];
        (void)aether_log_print(AETHER_LOG_ERROR, failure, sizeof(failure) - 1);
        return fail(__LINE__);
    }
    if (snapshot(0, &state) != AETHER_OK || state.offset != 18 ||
        state.descriptor_flags != 0)
        return fail(__LINE__);
    uint64_t object = state.object;
    if (snapshot(5, &state) != AETHER_OK || state.object != object ||
        state.offset != 18 || state.descriptor_flags != AETHER_POSIX_FD_CLOEXEC)
        return fail(__LINE__);
    result = command(AETHER_POSIX_FD_SETFL, 7, AETHER_POSIX_NONBLOCK, 0, 0,
                     &control);
    if (result != AETHER_OK || snapshot(5, &state) != AETHER_OK ||
        state.status_flags != (AETHER_POSIX_READ | AETHER_POSIX_NONBLOCK))
        return fail(__LINE__);
    result = command(AETHER_POSIX_FD_CLOSE, 0, 0, 0, 0, &control);
    if (result != AETHER_OK || snapshot(0, &state) != AETHER_OK ||
        state.object != 0)
        return fail(__LINE__);
    result =
        command(AETHER_POSIX_WAIT, child, AETHER_POSIX_WNOHANG, 0, 0, &control);
    if (result != AETHER_NOT_FOUND)
        return fail(__LINE__);
    /* A `#!` line, which is the last thing `execve` does that is not loading an
     * image: a file that is not a program is handed to the program its first
     * line names. */
    result = image_request(AETHER_POSIX_SPAWN_IMAGE, "/tests/shebang.sh",
                           "after", AETHER_EXEC_NATIVE, 0, 0, &control);
    if (result != AETHER_OK || control.arguments[0] == 0)
        return fail(__LINE__);
    uint64_t scripted = control.arguments[0];
    if (command(AETHER_POSIX_WAIT, scripted, 0, 0, 0, &control) != AETHER_OK ||
        control.arguments[0] != scripted || control.arguments[1] != (44U << 8))
        return fail(__LINE__);
    result = image_request(AETHER_POSIX_SPAWN_IMAGE, "/tests/shebang-bare.sh",
                           "after", AETHER_EXEC_NATIVE, 0, 0, &control);
    if (result != AETHER_OK || control.arguments[0] == 0)
        return fail(__LINE__);
    uint64_t bare = control.arguments[0];
    if (command(AETHER_POSIX_WAIT, bare, 0, 0, 0, &control) != AETHER_OK ||
        control.arguments[0] != bare || control.arguments[1] != (45U << 8))
        return fail(__LINE__);
    result =
        image_request(AETHER_POSIX_SPAWN_IMAGE, "/tests/shebang-missing.sh",
                      "after", AETHER_EXEC_NATIVE, 0, 0, &control);
    if (result != AETHER_NOT_FOUND ||
        command(AETHER_POSIX_WAIT, UINT64_MAX, AETHER_POSIX_WNOHANG, 0, 0,
                &control) != AETHER_NOT_FOUND)
        return fail(__LINE__);
    /* Exercise the same structured clone request as libc's fork. */
    int64_t clone_memory = aether_memory_create(
        AETHER_PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (clone_memory < 0)
        return fail(__LINE__);
    int64_t clone_mapping =
        aether_map_any(0, (uint64_t)clone_memory, 0, AETHER_PAGE_SIZE,
                       AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (clone_mapping < 0) {
        (void)aether_destroy_handle((uint64_t)clone_memory);
        return fail(__LINE__);
    }
    struct aether_posix_clone_args clone_args = {
        .exit_signal = AETHER_POSIX_CLONE_SIGCHLD};
    memcpy((void *)(uintptr_t)clone_mapping, &clone_args, sizeof(clone_args));
    struct aether_posix_control forking = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_CLONE,
        .arguments = {(uintptr_t)fork_child,
                      aether_thread_entry_stack((uintptr_t)fork_stack +
                                                sizeof(fork_stack))}};
    aether_handle_t forked_memory = 0;
    result = exchange(&forking, (uint64_t)clone_memory, sizeof(clone_args),
                      AETHER_RIGHT_READ | AETHER_RIGHT_MAP, &forked_memory);
    (void)aether_unmap(0, (uint64_t)clone_mapping, AETHER_PAGE_SIZE);
    (void)aether_destroy_handle((uint64_t)clone_memory);
    if (result != AETHER_OK)
        return fail(__LINE__);
    if (forked_memory != 0) {
        const char failure[] = "posix: structured clone carried a handle";
        (void)aether_log_print(AETHER_LOG_ERROR, failure, sizeof(failure) - 1);
        return fail(__LINE__);
    }
    if (forking.arguments[0] == 0) {
        const char failure[] = "posix: structured clone returned no pid";
        (void)aether_log_print(AETHER_LOG_ERROR, failure, sizeof(failure) - 1);
        return fail(__LINE__);
    }
    uint64_t forked = forking.arguments[0];
    /* Waiting for it is half the claim: a fork that answers but leaves a
     * process that never runs is not a fork, and the only thing that says the
     * clone did run is the status it left behind. */
    result = command(AETHER_POSIX_WAIT, forked, 0, 0, 0, &control);
    if (result != AETHER_OK || control.arguments[0] != forked ||
        control.arguments[1] != ((uint64_t)FORK_CHILD_STATUS << 8) ||
        command(AETHER_POSIX_WAIT, forked, AETHER_POSIX_WNOHANG, 0, 0,
                &control) != AETHER_NOT_FOUND)
        return fail(__LINE__);
    if (command(AETHER_POSIX_PIPE, AETHER_POSIX_NONBLOCK, 0, 0, 0, &control) !=
        AETHER_OK)
        return fail(__LINE__);
    uint32_t pipe_fds[2] = {(uint32_t)control.arguments[0],
                            (uint32_t)control.arguments[1]};
    for (unsigned int index = 0; index < 2; ++index) {
        if (snapshot(pipe_fds[index], &state) != AETHER_OK ||
            (state.status_flags & AETHER_POSIX_SHARED_RING) == 0 ||
            command(AETHER_POSIX_FD_CLOSE, pipe_fds[index], 0, 0, 0,
                    &control) != AETHER_OK)
            return fail(__LINE__);
    }
    if (check_parallel_processes() != AETHER_OK)
        return fail(__LINE__);
    aether_posix_close(&client);
    const char success[] =
        "posix: spawn/exec/wait/fork, argv/env and SysV startup passed";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return AETHER_OK;
}
