#include "program.h"
#include <aether/exec.h>
#include <aether/posix.h>
#include <aether/process.h>
#include <aether/string.h>
#include <aether/syscall.h>

#define PROGRAM_LIMIT 64U
#define REQUEST_TIMEOUT UINT64_C(5000000000)
#define ENVIRONMENT_LIMIT 32U
#define CONFIGURATION_TEXT_LIMIT 256U

static struct aether_posix_client client;
static aether_handle_t request_memory;
static uintptr_t request_address;
static uint32_t programs[PROGRAM_LIMIT];
/* Whether programs[index] was started as a `session` rather than a `program`.
 */
static bool programs_session[PROGRAM_LIMIT];
static size_t program_count;
/* The first program the configuration started, or zero while there has been
 * none. See init_program_bootstrap_pid. */
static uint32_t bootstrap_pid;
/* Its wait status, once it has been reaped. */
static uint64_t bootstrap_status;
static bool streams_ready;
static char environment[ENVIRONMENT_LIMIT][CONFIGURATION_TEXT_LIMIT];
static uint32_t environment_count;

static int request(struct aether_posix_control *control, size_t length,
                   struct aether_completion *details) {
    uint32_t operation = control->operation;
    uint64_t cookie = ++client.next_cookie;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + REQUEST_TIMEOUT;
    int result;
    do {
        result = aether_posix_submit(
            &client, control, length == 0 ? 0 : request_memory, length,
            length == 0 ? 0 : AETHER_RIGHT_READ | AETHER_RIGHT_MAP, cookie);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    if (result != AETHER_OK)
        return result;
    for (;;) {
        aether_handle_t capability = 0;
        uint64_t returned = 0;
        struct aether_completion completion;
        result = aether_posix_receive_message(&client, control, &capability,
                                              &returned, &completion);
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        if (result == AETHER_OK) {
            if (returned != cookie || control->operation != operation ||
                control->flags != 0 || control->status > 0 ||
                (capability != 0 && (operation != AETHER_POSIX_OPEN ||
                                     control->status != AETHER_OK)))
                return AETHER_INVALID;
            if (details != NULL)
                *details = completion;
            return control->status;
        }
        if (result != AETHER_BUSY)
            return result;
        result = aether_channel_status(client.session);
        if (result != AETHER_OK)
            return result;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return AETHER_TIMED_OUT;
        result = aether_queue_wait(client.queue, (void *)client.queue_address,
                                   deadline);
        if (result != AETHER_OK && result != AETHER_BUSY)
            return result;
    }
}

static int open_stream(const char *path, uint32_t access, uint32_t expected) {
    size_t length = strnlen(path, AETHER_POSIX_PATH_MAX);
    if (length == AETHER_POSIX_PATH_MAX)
        return AETHER_LIMIT;
    memcpy((void *)request_address, path, length + 1);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_OPEN,
        .arguments = {access, 0, AETHER_POSIX_OPEN_NOCTTY}};
    struct aether_completion details;
    int result = request(&control, length + 1, &details);
    if (result != AETHER_OK)
        return result;
    if (control.arguments[0] != expected ||
        (control.arguments[3] & 0170000U) != 0020000U ||
        details.flags != AETHER_COMPLETION_CHANNEL || details.offset != 0 ||
        details.length != 0)
        return AETHER_WRONG_TYPE;
    return AETHER_OK;
}

static int connect(const struct aether_bootstrap *bootstrap,
                   aether_handle_t bus, size_t page) {
    if (client.session != 0)
        return AETHER_OK;
    if (page == 0 || (page & (page - 1)) != 0)
        return AETHER_INVALID;
    struct aether_bootstrap connection = *bootstrap;
    connection.endpoint = bus;
    int result = aether_posix_open(&client, &connection);
    if (result != AETHER_OK)
        return result;
    size_t size = (AETHER_EXEC_MAX_BYTES + page - 1) & ~(page - 1);
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    request_memory = (uint64_t)memory;
    int64_t window = aether_map_any(0, request_memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    request_address = (uintptr_t)window;
    return AETHER_OK;
}

int init_standard_streams(const struct aether_bootstrap *bootstrap,
                          aether_handle_t bus, const char *path, size_t page) {
    if (streams_ready)
        return AETHER_EXISTS;
    int result = connect(bootstrap, bus, page);
    if (result != AETHER_OK)
        return result;
    result = open_stream(path, AETHER_POSIX_READ, 0);
    if (result == AETHER_OK)
        result = open_stream(path, AETHER_POSIX_WRITE, 1);
    if (result == AETHER_OK) {
        struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                               .operation = AETHER_POSIX_FD_DUP,
                                               .arguments = {1, 2, 1, 0}};
        result = request(&control, 0, NULL);
        if (result == AETHER_OK && control.arguments[0] != 2)
            result = AETHER_INVALID;
    }
    streams_ready = result == AETHER_OK;
    return result;
}

int init_program_environment(const char *assignment) {
    size_t length = strnlen(assignment, CONFIGURATION_TEXT_LIMIT);
    if (length == CONFIGURATION_TEXT_LIMIT)
        return AETHER_LIMIT;
    size_t name = 0;
    while (assignment[name] != 0 && assignment[name] != '=') {
        char character = assignment[name];
        if (character != '_' && !(character >= 'a' && character <= 'z') &&
            !(character >= 'A' && character <= 'Z') &&
            !(name != 0 && character >= '0' && character <= '9'))
            return AETHER_INVALID;
        ++name;
    }
    if (name == 0 || assignment[name] != '=')
        return AETHER_INVALID;
    uint32_t slot = 0;
    while (slot < environment_count) {
        size_t index = 0;
        while (index < name && environment[slot][index] == assignment[index])
            ++index;
        if (index == name && environment[slot][index] == '=')
            break;
        ++slot;
    }
    if (slot == ENVIRONMENT_LIMIT)
        return AETHER_LIMIT;
    memcpy(environment[slot], assignment, length + 1);
    if (slot == environment_count)
        ++environment_count;
    return AETHER_OK;
}

int init_program_start(const char *command, bool session) {
    if (client.session == 0)
        return AETHER_INVALID;
    if (program_count == PROGRAM_LIMIT)
        return AETHER_LIMIT;
    char text[CONFIGURATION_TEXT_LIMIT];
    size_t size = strnlen(command, sizeof(text));
    if (size == sizeof(text))
        return AETHER_LIMIT;
    memcpy(text, command, size + 1);
    const char *arguments[AETHER_EXEC_MAX_VECTORS];
    const char *variables[ENVIRONMENT_LIMIT];
    uint32_t count = 0;
    char *cursor = text;
    while (*cursor != 0) {
        while (*cursor == ' ' || *cursor == '\t')
            ++cursor;
        if (*cursor == 0)
            break;
        if (count == AETHER_EXEC_MAX_VECTORS - environment_count)
            return AETHER_LIMIT;
        arguments[count++] = cursor;
        while (*cursor != 0 && *cursor != ' ' && *cursor != '\t')
            ++cursor;
        if (*cursor != 0)
            *cursor++ = 0;
    }
    if (count == 0)
        return AETHER_INVALID;
    for (uint32_t index = 0; index < environment_count; ++index)
        variables[index] = environment[index];
    const struct aether_spawn_options options = {.abi = AETHER_EXEC_SYSV,
                                                 .argument_count = count,
                                                 .argv = arguments,
                                                 .environment_count =
                                                     environment_count,
                                                 .envp = variables};
    int64_t length = aether_exec_pack(
        (void *)request_address, AETHER_EXEC_MAX_BYTES, arguments[0], &options);
    if (length < 0)
        return (int)length;
    /* The `session` directive is the POSIX init: the program the boot is handed to, which decides what the root is and execs the machine's real init out of it. */
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SPAWN_IMAGE,
        .arguments = {session ? AETHER_POSIX_SPAWN_SETSID |
                                    AETHER_POSIX_SPAWN_CTTY |
                                    AETHER_POSIX_SPAWN_INIT
                              : 0,
                      0}};
    int result = request(&control, (size_t)length, NULL);
    if (result != AETHER_OK)
        return result;
    if (control.arguments[0] == 0 || control.arguments[0] > UINT32_MAX)
        return AETHER_INVALID;
    programs_session[program_count] = session;
    programs[program_count++] = (uint32_t)control.arguments[0];
    if (bootstrap_pid == 0)
        bootstrap_pid = (uint32_t)control.arguments[0];
    return AETHER_OK;
}

uint32_t init_program_bootstrap_pid(void) { return bootstrap_pid; }

uint64_t init_program_bootstrap_status(void) { return bootstrap_status; }

bool init_programs_pending(void) { return program_count != 0; }

int init_program_poll(bool *failed, bool *session_failed, uint32_t *reaped) {
    *failed = false;
    *session_failed = false;
    *reaped = 0;
    if (client.session == 0 || program_count == 0)
        return AETHER_OK;
    for (size_t budget = 0; budget < PROGRAM_LIMIT; ++budget) {
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_WAIT,
            .arguments = {UINT64_MAX, AETHER_POSIX_WNOHANG}};
        int result = request(&control, 0, NULL);
        if (result == AETHER_NOT_FOUND)
            return program_count == 0 ? AETHER_OK : AETHER_INVALID;
        if (result != AETHER_OK)
            return result;
        uint64_t pid = control.arguments[0];
        if (pid == 0)
            return AETHER_OK;
        *reaped = (uint32_t)pid;
        for (size_t index = 0; index < program_count; ++index) {
            if (programs[index] == pid) {
                bool was_session = programs_session[index];
                --program_count;
                programs[index] = programs[program_count];
                programs_session[index] = programs_session[program_count];
                if (control.arguments[1] != 0) {
                    if (was_session)
                        *session_failed = true;
                    else
                        *failed = true;
                }
                break;
            }
        }
        /* The first POSIX program is the boot's reason for existing; once it is gone the caller stops the machine, so there is no point reaping whatever else has finished in the same pass. */
        if (bootstrap_pid != 0 && pid == bootstrap_pid) {
            bootstrap_status = control.arguments[1];
            return AETHER_OK;
        }
    }
    return AETHER_OK;
}
