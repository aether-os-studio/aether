#include "exec.h"
#include "files.h"
#include "loader.h"
#include "pollwatch.h"
#include "control.h"
#include "signal.h"
#include "group.h"
#include "terminal.h"
#include <aether/exec.h>
#include <aether/process.h>
#include <aether/ambus.h>
#include <aether/string.h>
#include <aether/syscall.h>

static const struct aether_bootstrap *boot;
static uint32_t page_size;

void posix_execution_init(const struct aether_bootstrap *bootstrap,
                          uint32_t page) {
    boot = bootstrap;
    page_size = page;
}

static void discard(struct posix_execution *execution) {
    if (execution->thread != 0) {
        (void)aether_stop_program(execution->thread, 0);
        (void)aether_destroy_handle(execution->thread);
    }
    if (execution->mapping != 0) {
        const struct aether_queue_header *header = (void *)execution->mapping;
        (void)aether_unmap(0, execution->mapping, header->mapping_size);
    }
    if (execution->queue != 0) {
        (void)aether_queue_unwatch(posix_watcher, execution->queue);
        (void)aether_destroy_handle(execution->queue);
    }
    if (execution->channel != 0)
        (void)aether_destroy_handle(execution->channel);
    *execution = (struct posix_execution){0};
}

void posix_exec_discard(struct posix_process *process) {
    discard(&process->replacement);
}

/* A process holds two of these at once while an exec is in flight -- the one it
 * is running on and the one its replacement will run on -- and each is reached
 * only through the field that records where it landed, so they are mapped
 * wherever the kernel finds room rather than at two reserved slots. */
/* `slot` is the process's place in the pool, which is the number the server
 * already knows it by, and it is what the readiness word for its queue is
 * indexed by: a watcher's words are its own to arrange, and the arrangement
 * that costs nothing to look up is the one the table is already in. */
static int create_endpoint(struct posix_execution *execution, size_t slot) {
    int64_t handle = aether_queue_create(32);
    if (handle < 0)
        return (int)handle;
    execution->queue = (uint64_t)handle;
    /* Told about this queue once, for as long as it exists: what the server
     * wants is to know which program has something, and a watch that stays on
     * says that without being asked again. */
    int watch = aether_queue_watch(posix_watcher, execution->queue, slot);
    if (watch != AETHER_OK) {
        discard(execution);
        return watch;
    }
    int64_t address = aether_queue_map(execution->queue, 0, 0);
    int result = address < 0 ? (int)address : AETHER_OK;
    if (result == AETHER_OK) {
        execution->mapping = (uintptr_t)address;
        handle = aether_channel_create(execution->queue);
        result = handle < 0 ? (int)handle : AETHER_OK;
        if (result == AETHER_OK)
            execution->channel = (uint64_t)handle;
    }
    if (result != AETHER_OK)
        discard(execution);
    return result;
}

int posix_setup_queue(struct posix_process *process) {
    struct posix_execution execution = {0};
    int result = create_endpoint(&execution, process->link.id);
    if (result == AETHER_OK) {
        process->queue = execution.queue;
        process->channel = execution.channel;
        process->queue_mapping = execution.mapping;
    }
    return result;
}

static int snapshot(aether_handle_t memory,
                    const struct aether_completion *completion, bool legacy,
                    struct aether_exec_arguments *arguments,
                    uint8_t request_data[AETHER_EXEC_MAX_BYTES]) {
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length < 2 ||
        completion->length > (legacy ? 256U : AETHER_EXEC_MAX_BYTES))
        return AETHER_INVALID;
    uint64_t size =
        (completion->length + page_size - 1U) & ~((uint64_t)page_size - 1U);
    int64_t window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (window < 0)
        return (int)window;
    memcpy(request_data, (void *)(uintptr_t)window, (size_t)completion->length);
    int result = aether_unmap(0, (uint64_t)window, size);
    if (result != AETHER_OK)
        return result;
    if (!legacy)
        return aether_exec_decode(arguments, request_data,
                                  (size_t)completion->length);
    size_t length = 0;
    while (length < completion->length && request_data[length] != 0)
        ++length;
    if (length == 0 || length + 1 != completion->length)
        return AETHER_INVALID;
    *arguments =
        (struct aether_exec_arguments){.path = (const char *)request_data};
    return AETHER_OK;
}

/* The largest `#!` line there is room to read, and the most scripts that may
 * name one another before the chain is a loop. */
#define SHEBANG_LINE_MAX 255U
#define SHEBANG_DEPTH_MAX 4U

/* One `#!` line, read. */
struct shebang {
    char interpreter[SHEBANG_LINE_MAX + 1];
    char argument[SHEBANG_LINE_MAX + 1];
    uint8_t line[SHEBANG_LINE_MAX];
    bool has_argument;
};

/* One slot per script that may name another: a level's two strings have to
 * outlive the reading of the level below it, because the vectors an exec is
 * launched with name all of them at once. */

/* The vectors one exec is launched with: the arguments, then the environment
 * after them, which is the order `aether_initial_stack` reads the array in. */

/* Whether `bytes` is a `#!` line, and what it says if it is. */
static int shebang_read(const uint8_t *bytes, size_t size,
                        struct shebang *shebang) {
    if (size < 2 || bytes[0] != '#' || bytes[1] != '!')
        return AETHER_NOT_FOUND;
    size_t at = 2;
    while (at < size && (bytes[at] == ' ' || bytes[at] == '\t'))
        ++at;
    size_t name = at;
    while (at < size && bytes[at] != ' ' && bytes[at] != '\t' &&
           bytes[at] != '\n')
        ++at;
    size_t name_length = at - name;
    if (name_length == 0 || name_length > SHEBANG_LINE_MAX)
        return AETHER_INVALID;
    memcpy(shebang->interpreter, bytes + name, name_length);
    shebang->interpreter[name_length] = 0;
    while (at < size && (bytes[at] == ' ' || bytes[at] == '\t'))
        ++at;
    size_t end = at;
    while (end < size && bytes[end] != '\n')
        ++end;
    /* The trailing spaces and tabs of the line are not part of the argument:
     * a line written with a space before the newline is the same line. */
    while (end > at && (bytes[end - 1] == ' ' || bytes[end - 1] == '\t'))
        --end;
    size_t argument_length = end - at;
    if (argument_length > SHEBANG_LINE_MAX)
        return AETHER_INVALID;
    if (argument_length != 0) {
        memcpy(shebang->argument, bytes + at, argument_length);
        shebang->argument[argument_length] = 0;
    } else {
        shebang->argument[0] = 0;
    }
    shebang->has_argument = argument_length != 0;
    return AETHER_OK;
}

static int64_t prepare(const struct aether_exec_arguments *arguments,
                       aether_handle_t channel, struct posix_process *process,
                       struct posix_setid *asked, char *executable) {
    struct shebang shebangs[SHEBANG_DEPTH_MAX];
    const char *exec_vectors[AETHER_EXEC_MAX_VECTORS];
    const char *path = arguments->path;
    struct aether_archive_entry executable_entry;
    uint32_t count = arguments->argument_count;
    uint32_t total = count + arguments->environment_count;
    for (uint32_t index = 0; index < total; ++index)
        exec_vectors[index] = arguments->strings[index];
    /* And the `#!` unwrapping, which is one loop rather than a step and a
     * special case: a line may name a program that is itself a script, and that
     * script's line may name another. */
    uint32_t depth = 0;
    for (; depth < SHEBANG_DEPTH_MAX; ++depth) {
        struct shebang *shebang = &shebangs[depth];
        size_t length = 0;
        int result =
            posix_loader_resolve(process, path, &executable_entry, executable);
        if (result != AETHER_OK)
            return result;
        result = posix_loader_head(&executable_entry, shebang->line,
                                   sizeof(shebang->line), &length);
        if (result != AETHER_OK)
            return result;
        result = shebang_read(shebang->line, length, shebang);
        if (result == AETHER_NOT_FOUND)
            break;
        if (result != AETHER_OK)
            return result;
        /* What the line puts in front is the interpreter, the one argument it
         * may carry, and the path the script was reached by. */
        uint32_t added = shebang->has_argument ? 3U : 2U;
        uint32_t dropped = count == 0 ? 0U : 1U;
        if (total - dropped + added > AETHER_EXEC_MAX_VECTORS)
            return AETHER_LIMIT;
        for (uint32_t index = dropped; index < total; ++index)
            exec_vectors[index - dropped] = exec_vectors[index];
        total -= dropped;
        count -= dropped;
        for (uint32_t index = total; index > 0; --index)
            exec_vectors[index - 1 + added] = exec_vectors[index - 1];
        uint32_t at = 0;
        exec_vectors[at++] = shebang->interpreter;
        if (shebang->has_argument)
            exec_vectors[at++] = shebang->argument;
        /* And the path, which is what a script's `$0` is: a script is handed
         * the way it was reached and not the way its line spells the
         * interpreter, which is why the two are different strings and why the
         * caller's `argv[0]` is the one that had to go. */
        exec_vectors[at++] = path;
        total += added;
        count += added;
        path = shebang->interpreter;
    }
    /* Out of turns with a line still naming another script: the chain is as
     * long as it is allowed to be and has not ended. */
    if (depth == SHEBANG_DEPTH_MAX)
        return AETHER_LIMIT;
    /* Only a directly executed binary can change credentials. */
    struct posix_identity identity = posix_credential_save(process);
    *asked = (struct posix_setid){0};
    if (depth == 0 && !identity.capabilities.no_new_privs)
        *asked = posix_loader_setid(&executable_entry, executable);
    const struct aether_spawn_options options = {
        .endpoint = boot->endpoint,
        .endpoint_rights = AMBUS_CHANNEL_RIGHTS,
        .posix = channel,
        .abi = arguments->abi,
        .stack_size = arguments->stack_size,
        .argument_count = count,
        .environment_count = arguments->environment_count,
        .argv = exec_vectors,
        .envp = exec_vectors + count,
        .uid = identity.uid,
        .euid = asked->user ? asked->uid : identity.euid,
        .gid = identity.gid,
        .egid = asked->group ? asked->gid : identity.egid};
    struct posix_loader loader;
    struct aether_image_source source;
    int result =
        posix_loader_source(process, &executable_entry, &loader, &source);
    if (result != AETHER_OK)
        return result;
    int64_t thread = aether_process_prepare_source(&source, path, &options);
    posix_loader_release(&loader);
    return thread;
}

static int spawn_attributes(struct posix_process *process, uint64_t flags,
                            uint64_t terminal) {
    if ((flags & AETHER_POSIX_SPAWN_SETSID) != 0) {
        int64_t result = posix_setsid(process);
        if (result < 0)
            return (int)result;
    }
    if ((flags & AETHER_POSIX_SPAWN_CTTY) != 0) {
        struct aether_posix_control control = {
            .arguments = {terminal, AETHER_POSIX_TERMINAL_ACQUIRE}};
        return posix_terminal_request(process, &control);
    }
    return AETHER_OK;
}

int posix_spawn_image(struct posix_process *parent, aether_handle_t memory,
                      const struct aether_completion *completion,
                      const struct aether_posix_control *control,
                      uint32_t *pid) {
    uint64_t flags = control->arguments[0];
    uint64_t terminal = control->arguments[1];
    uint64_t session = AETHER_POSIX_SPAWN_SETSID | AETHER_POSIX_SPAWN_CTTY;
    if ((flags & ~(uint64_t)(session | AETHER_POSIX_SPAWN_INIT)) != 0 ||
        ((flags & AETHER_POSIX_SPAWN_CTTY) == 0 && terminal != 0) ||
        ((flags & AETHER_POSIX_SPAWN_CTTY) != 0 &&
         (flags & AETHER_POSIX_SPAWN_SETSID) == 0) ||
        /* PID 1 starts a session and may leave the terminal for a login. */
        ((flags & AETHER_POSIX_SPAWN_INIT) != 0 &&
         (flags & AETHER_POSIX_SPAWN_SETSID) == 0))
        return AETHER_INVALID;
    uint8_t request_data[AETHER_EXEC_MAX_BYTES];
    struct aether_exec_arguments arguments;
    int result =
        snapshot(memory, completion, control->operation == AETHER_POSIX_SPAWN,
                 &arguments, request_data);
    if (result != AETHER_OK)
        return result;
    /* The init is the one process that takes the reserved identity; everything
     * else, this boot's own scaffold included, is numbered after it. */
    struct posix_process *child = posix_create(
        parent, (flags & AETHER_POSIX_SPAWN_INIT) != 0 ? POSIX_INIT_PID : 0,
        &result);
    if (child == NULL)
        return result;
    posix_name_process(child, arguments.path);
    posix_signal_inherit(child, parent, false);
    posix_close_exec(child);
    result = posix_setup_queue(child);
    if (result == AETHER_OK) {
        struct posix_setid asked;
        int64_t thread = prepare(&arguments, child->channel, child, &asked,
                                 child->executable);
        result = thread < 0 ? (int)thread : AETHER_OK;
        if (result == AETHER_OK) {
            child->thread = (uint64_t)thread;
            if (parent->thread != 0)
                result = (int)aether_call6(
                    AETHER_SYS_SECCOMP, AETHER_SECCOMP_INHERIT, parent->thread,
                    child->thread, 0, 0, 0);
            if (result == AETHER_OK)
                result = spawn_attributes(child, flags, terminal);
            if (result == AETHER_OK) {
                child->execed = true;
                /* The child is the parent's a moment ago and is this file's
                 * now, and the switch belongs to the same moment the thread is
                 * let go of: a program that ran for a call before becoming what
                 * its file says it is would be a program whose first act was as
                 * somebody else. */
                posix_credential_setid(child, &asked);
                posix_publish(child);
                result = aether_unblock_thread(child->thread);
            }
        }
    }
    if (result != AETHER_OK) {
        posix_reap(child);
        return result;
    }
    *pid = child->pid;
    posix_activate(child);
    return AETHER_OK;
}

int posix_exec_begin(struct posix_process *process, aether_handle_t memory,
                     const struct aether_completion *completion) {
    if (process->thread == 0)
        return AETHER_NOT_SUPPORTED;
    if (process->replacement.pending)
        return AETHER_BUSY;
    struct aether_program_info group;
    int result = aether_program_info(process->thread, &group);
    if (result != AETHER_OK)
        return result;
    if (group.state == AETHER_PROGRAM_DEAD ||
        group.state == AETHER_PROGRAM_STOPPING)
        return AETHER_CLOSED;
    if (group.members != 1)
        return AETHER_BUSY;
    uint8_t request_data[AETHER_EXEC_MAX_BYTES];
    struct aether_exec_arguments arguments;
    result = snapshot(memory, completion, false, &arguments, request_data);
    if (result != AETHER_OK)
        return result;
    struct posix_execution *replacement = &process->replacement;
    result = create_endpoint(replacement, process->link.id);
    if (result != AETHER_OK)
        return result;
    int64_t thread = prepare(&arguments, replacement->channel, process,
                             &replacement->setid, replacement->executable);
    if (thread < 0) {
        discard(replacement);
        return (int)thread;
    }
    posix_name_process(process, arguments.path);
    replacement->thread = (uint64_t)thread;
    /* Exec replaces the image and its native thread, but retains the calling
     * thread's scheduling policy and priority. Apply them before it can run. */
    struct aether_thread_scheduler scheduling;
    result =
        (int)aether_call6(AETHER_SYS_THREAD_SCHEDULER_INFO, process->thread,
                          (uintptr_t)&scheduling, 0, 0, 0, 0);
    if (result == AETHER_OK)
        result =
            (int)aether_call6(AETHER_SYS_THREAD_SCHEDULER, replacement->thread,
                              scheduling.policy, scheduling.priority, 0, 0, 0);
    if (result != AETHER_OK) {
        discard(replacement);
        return result;
    }
    replacement->cookie = completion->cookie;
    replacement->deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(4000000000);
    result = aether_block_thread(process->thread);
    if (result != AETHER_OK && result != AETHER_BUSY) {
        discard(replacement);
        return result;
    }
    replacement->pending = true;
    return AETHER_OK;
}

void posix_exec_progress(struct posix_process *process) {
    if (!process->replacement.pending || process->stop_signal != 0)
        return;
    struct aether_thread_info info;
    int result = aether_thread_info(process->thread, &info);
    if (result != AETHER_OK || info.state == AETHER_THREAD_DEAD ||
        info.state == AETHER_THREAD_STOPPING) {
        /* The thread the program was to be replaced in is gone, or cannot be
         * looked at, and `posix_exec_begin` parked it on the way in: leaving it
         * there would be a program waiting for ever for a call that this server
         * has decided not to answer, so the call is answered after all -- with
         * the failure, which is the truth -- and the thread is let go to run
         * the program it already has. */
        if (result == AETHER_OK)
            result = AETHER_CLOSED;
        uint64_t cookie = process->replacement.cookie;
        discard(&process->replacement);
        (void)aether_unblock_thread(process->thread);
        struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                               .operation = AETHER_POSIX_EXEC};
        posix_response(process, &control, result, cookie);
        return;
    }
    if (info.state != AETHER_THREAD_BLOCKED) {
        /* An `exec` is carried out in a thread that has stopped running, and
         * this one has not stopped. */
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) <
            process->replacement.deadline)
            return;
        uint64_t cookie = process->replacement.cookie;
        discard(&process->replacement);
        (void)aether_unblock_thread(process->thread);
        struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                               .operation = AETHER_POSIX_EXEC};
        posix_response(process, &control, AETHER_TIMED_OUT, cookie);
        return;
    }
    struct aether_program_info group;
    result = aether_program_info(process->thread, &group);
    if (result == AETHER_OK && group.state != AETHER_PROGRAM_RUNNING)
        result = AETHER_CLOSED;
    if (result == AETHER_OK && group.members != 1)
        result = AETHER_BUSY;
    if (result == AETHER_OK)
        result = (int)aether_call6(AETHER_SYS_SECCOMP, AETHER_SECCOMP_INHERIT,
                                   process->thread, process->replacement.thread,
                                   0, 0, 0);
    if (result != AETHER_OK) {
        uint64_t cookie = process->replacement.cookie;
        discard(&process->replacement);
        (void)aether_unblock_thread(process->thread);
        struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                               .operation = AETHER_POSIX_EXEC};
        posix_response(process, &control, result, cookie);
        return;
    }
    struct posix_execution replacement = process->replacement;
    struct posix_execution previous = {.thread = process->thread,
                                       .queue = process->queue,
                                       .channel = process->channel,
                                       .mapping = process->queue_mapping};
    aether_handle_t reply = process->reply;
    uint64_t sender_program = process->sender_program;
    struct aether_program_info replacement_info;
    result = aether_program_info(replacement.thread, &replacement_info);
    if (result != AETHER_OK)
        return;
    process->thread = replacement.thread;
    process->sender_program = replacement_info.identifier;
    posix_terminal_changed(process);
    process->queue = replacement.queue;
    process->channel = replacement.channel;
    process->queue_mapping = replacement.mapping;
    process->reply = 0;
    /* The identity switches here, which is the last moment before the new
     * program exists: the thread below is the one that will run it, and a
     * switch made after it was let go of would be a switch made *by* a program
     * that had already had its first few instructions as the old identity. */
    struct posix_identity identity = posix_credential_save(process);
    posix_credential_setid(process, &replacement.setid);
    posix_publish(process);
    process->replacement = (struct posix_execution){0};
    result = aether_unblock_thread(process->thread);
    if (result != AETHER_OK) {
        posix_credential_restore(process, &identity);
        posix_publish(process);
        process->thread = previous.thread;
        process->sender_program = sender_program;
        process->queue = previous.queue;
        process->channel = previous.channel;
        process->queue_mapping = previous.mapping;
        process->reply = reply;
        uint64_t cookie = replacement.cookie;
        discard(&replacement);
        (void)aether_unblock_thread(process->thread);
        struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                               .operation = AETHER_POSIX_EXEC};
        posix_response(process, &control, result, cookie);
        return;
    }
    memcpy(process->executable, replacement.executable,
           strlen(replacement.executable) + 1);
    posix_clone_discard(process);
    posix_poll_watch_close(process);
    posix_close_exec(process);
    process->execed = true;
    posix_signal_exec(process);
    posix_control_close(process);
    /* The program that made these requests is gone -- it was replaced by the
     * one that is about to run -- so nothing it asked for is a question anyone
     * is going to hear the answer to. */
    posix_request_abandon(process);
    discard(&previous);
    if (reply != 0)
        (void)aether_destroy_handle(reply);
}

static int clone_begin(struct posix_process *process, uint64_t entry,
                       uint64_t stack,
                       const struct aether_posix_clone_args *clone,
                       uint32_t operation, uint64_t cookie) {
    if (process->thread == 0)
        return AETHER_NOT_SUPPORTED;
    if (process->cloning || process->replacement.pending)
        return AETHER_BUSY;
    if (entry == 0 || stack == 0)
        return AETHER_INVALID;
    const uint64_t supported =
        AETHER_POSIX_CLONE_FS | AETHER_POSIX_CLONE_PIDFD |
        AETHER_POSIX_CLONE_VFORK | AETHER_POSIX_CLONE_PARENT_SETTID |
        AETHER_POSIX_CLONE_CHILD_SETTID | AETHER_POSIX_CLONE_CLEAR_SIGHAND;
    if (clone == NULL || (clone->flags & ~supported) != 0)
        return AETHER_INVALID;
    /* Other exit signals require Linux's __WCLONE wait selection. */
    if (clone->exit_signal != AETHER_POSIX_CLONE_SIGCHLD ||
        clone->set_tid_size != 0)
        return AETHER_NOT_SUPPORTED;
    if ((clone->stack == 0) != (clone->stack_size == 0) ||
        clone->stack_size > UINT64_MAX - clone->stack)
        return AETHER_INVALID;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(4000000000);
    int result = aether_block_thread(process->thread);
    if (result != AETHER_OK && result != AETHER_BUSY)
        return result;
    process->cloning = true;
    process->clone_entry = entry;
    process->clone_stack = stack;
    process->clone_cookie = cookie;
    process->clone_deadline = deadline;
    process->clone_operation = operation;
    process->clone_args = *clone;
    process->clone_pidfd = -1;
    return AETHER_OK;
}

int posix_clone_legacy_begin(struct posix_process *process, uint64_t entry,
                             uint64_t stack, uint64_t cookie) {
    const struct aether_posix_clone_args clone = {
        .exit_signal = AETHER_POSIX_CLONE_SIGCHLD,
    };
    return clone_begin(process, entry, stack, &clone, AETHER_POSIX_FORK,
                       cookie);
}

int posix_clone_begin(struct posix_process *process, uint64_t entry,
                      uint64_t stack, aether_handle_t memory,
                      const struct aether_completion *completion,
                      uint64_t cookie) {
    if (memory == 0 || completion == NULL ||
        completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 ||
        completion->length < AETHER_POSIX_CLONE_ARGS_MIN_SIZE ||
        completion->length > AETHER_POSIX_CLONE_ARGS_MAX_SIZE)
        return AETHER_INVALID;
    uint64_t size =
        (completion->length + page_size - 1U) & ~((uint64_t)page_size - 1U);
    int64_t mapped = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (mapped < 0)
        return (int)mapped;
    struct aether_posix_clone_args clone = {0};
    const uint8_t *bytes = (const void *)(uintptr_t)mapped;
    size_t length = (size_t)completion->length;
    size_t known = length < sizeof(clone) ? length : sizeof(clone);
    memcpy(&clone, bytes, known);
    bool extended = false;
    for (size_t index = sizeof(clone); index < length; ++index)
        extended |= bytes[index] != 0;
    (void)aether_unmap(0, (uint64_t)mapped, size);
    if (extended)
        return AETHER_INVALID;
    return clone_begin(process, entry, stack, &clone, AETHER_POSIX_CLONE,
                       cookie);
}

static void clone_response(struct posix_process *process, int result,
                           uint32_t pid) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation =
                                               process->clone_operation,
                                           .arguments = {pid}};
    if (process->clone_pidfd >= 0)
        control.arguments[1] = (uint64_t)process->clone_pidfd;
    process->clone_pidfd = -1;
    process->clone_child = 0;
    process->clone_ready = false;
    process->cloning = false;
    posix_response(process, &control, result, process->clone_cookie);
}

/* What to answer a fork whose child died before it said anything: the code
 * its thread was stopped with when that is one, and a fault when it is not --
 * a child stopped for want of a page to break a shared one into says
 * `AETHER_NO_MEMORY`, which is what the parent's `fork` then answers. */
static int clone_death(const struct aether_thread_info *info) {
    if (info != NULL && info->exit_reason == AETHER_EXIT_FAULT &&
        info->exit_code < 0)
        return (int)info->exit_code;
    return AETHER_FAULT;
}

static bool clone_discard(struct posix_process *process, bool failed) {
    if (!process->cloning)
        return false;
    ulock_lock(&posix_process_pool.lock);
    bool pending = !process->clone_ready;
    if (failed && !pending) {
        ulock_unlock(&posix_process_pool.lock);
        return false;
    }
    struct posix_process *child = posix_find(process->clone_child);
    process->clone_child = 0;
    process->clone_ready = false;
    process->cloning = false;
    if (child != NULL && !child->tearing_down &&
        child->clone_origin == process->pid) {
        child->clone_origin = 0;
        ++child->working;
    } else {
        child = NULL;
    }
    ulock_unlock(&posix_process_pool.lock);
    if (pending && process->clone_pidfd >= 0)
        (void)posix_close_fd(process, (uint32_t)process->clone_pidfd);
    process->clone_pidfd = -1;
    if (child != NULL) {
        posix_reap(child);
        posix_finish(child);
    }
    return true;
}

void posix_clone_discard(struct posix_process *process) {
    (void)clone_discard(process, false);
}

int posix_clone_ready(struct posix_process *process, int64_t status) {
    /* A child that could not prepare itself says what it could not be
     * prepared by, and the parent's fork is answered with that code rather
     * than with a fault standing in for every one of them. */
    if (status > 0)
        return AETHER_INVALID;
    ulock_lock(&posix_process_pool.lock);
    struct posix_process *parent = posix_find(process->clone_origin);
    if (parent == NULL || parent->tearing_down || !parent->cloning ||
        parent->clone_child != process->pid ||
        parent->state != AETHER_POSIX_RUNNING ||
        process->state != AETHER_POSIX_RUNNING) {
        ulock_unlock(&posix_process_pool.lock);
        return AETHER_CLOSED;
    }
    if (status != AETHER_OK) {
        process->clone_error = (int)status;
        ulock_unlock(&posix_process_pool.lock);
        return AETHER_OK;
    }
    if (process->reply == 0) {
        ulock_unlock(&posix_process_pool.lock);
        return AETHER_INVALID;
    }
    process->clone_origin = 0;
    parent->clone_ready = true;
    ulock_unlock(&posix_process_pool.lock);
    return AETHER_OK;
}

void posix_clone_progress(struct posix_process *process) {
    if (!process->cloning || process->stop_signal != 0)
        return;
    if (process->clone_ready) {
        if ((process->clone_args.flags & AETHER_POSIX_CLONE_VFORK) == 0) {
            clone_response(process, AETHER_OK, process->clone_child);
            return;
        }
        /* Only the clone caller waits. The parent's other requests can run
         * while the child executes its callback. */
        ulock_lock(&posix_process_pool.lock);
        struct posix_process *child = posix_find(process->clone_child);
        bool complete = child == NULL || child->execed ||
                        child->state != AETHER_POSIX_RUNNING;
        ulock_unlock(&posix_process_pool.lock);
        if (complete)
            clone_response(process, AETHER_OK, process->clone_child);
        return;
    }
    struct aether_thread_info info;
    if (process->clone_child != 0) {
        ulock_lock(&posix_process_pool.lock);
        struct posix_process *child = posix_find(process->clone_child);
        int result = child == NULL ? AETHER_CLOSED : child->clone_error;
        if (result == AETHER_OK) {
            int reported = aether_thread_info(child->thread, &info);
            if (reported != AETHER_OK)
                result = AETHER_FAULT;
            else if (info.state == AETHER_THREAD_DEAD ||
                     info.state == AETHER_THREAD_STOPPING)
                result = clone_death(&info);
        }
        ulock_unlock(&posix_process_pool.lock);
        if (result == AETHER_OK &&
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >=
                process->clone_deadline)
            result = AETHER_TIMED_OUT;
        if (result != AETHER_OK && clone_discard(process, true))
            clone_response(process, result, 0);
        return;
    }
    int result = aether_thread_info(process->thread, &info);
    if (result != AETHER_OK || info.state == AETHER_THREAD_DEAD ||
        info.state == AETHER_THREAD_STOPPING) {
        /* There is no thread here to clone, and `posix_clone_begin` parked the
         * one that asked: a fork that is abandoned here is a program blocked
         * for ever on a call this server has stopped working on. */
        if (result == AETHER_OK)
            result = AETHER_CLOSED;
        (void)aether_unblock_thread(process->thread);
        clone_response(process, result, 0);
        return;
    }
    if (info.state != AETHER_THREAD_BLOCKED) {
        /* A fork is taken from a thread that is not running, and this one is
         * still running. */
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) <
            process->clone_deadline)
            return;
        (void)aether_unblock_thread(process->thread);
        clone_response(process, AETHER_TIMED_OUT, 0);
        return;
    }
    /* A snapshot is taken of a thread that is not waiting on anything, and the
     * thread can have entered a wait of its own between the ask above and the
     * park -- it was still running when it was asked. */
    if (aether_block_thread(process->thread) != AETHER_OK) {
        /* The thread will not stop for the snapshot below, and the same
         * deadline bounds how long that is worth waiting for: a thread that
         * never stops is a program blocked on a fork that will not happen. */
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) <
            process->clone_deadline)
            return;
        (void)aether_unblock_thread(process->thread);
        clone_response(process, AETHER_TIMED_OUT, 0);
        return;
    }
    if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >=
        process->clone_deadline) {
        (void)aether_unblock_thread(process->thread);
        clone_response(process, AETHER_TIMED_OUT, 0);
        return;
    }
    struct posix_process *child = posix_create(process, 0, &result);
    if (child != NULL) {
        if ((process->clone_args.flags & AETHER_POSIX_CLONE_FS) != 0)
            posix_fs_share(child, process);
        posix_signal_inherit(child, process,
                             (process->clone_args.flags &
                              AETHER_POSIX_CLONE_CLEAR_SIGHAND) == 0);
    }
    struct aether_thread_clone_result clone = {0};
    if (child != NULL)
        result = posix_setup_queue(child);
    if (result == AETHER_OK)
        result = aether_thread_clone(process->thread, &clone);
    if (result == AETHER_OK) {
        child->thread = clone.thread;
        int64_t endpoint = aether_duplicate_handle(
            child->channel, clone.handle_space, AMBUS_CHANNEL_RIGHTS);
        result = endpoint < 0 ? (int)endpoint
                              : aether_thread_redirect(
                                    clone.thread, process->clone_entry,
                                    process->clone_stack, (uint64_t)endpoint);
    }
    if (clone.address_space != 0)
        (void)aether_destroy_handle(clone.address_space);
    if (clone.handle_space != 0)
        (void)aether_destroy_handle(clone.handle_space);
    if (result == AETHER_OK && (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >=
                                   process->clone_deadline)
        result = AETHER_TIMED_OUT;
    int resumed = aether_unblock_thread(process->thread);
    if (resumed != AETHER_OK && result == AETHER_OK)
        result = resumed;
    /* Install after inheriting the descriptor table and before the child
     * can run and exit. The pidfd belongs to the parent alone. */
    if (result == AETHER_OK &&
        (process->clone_args.flags & AETHER_POSIX_CLONE_PIDFD) != 0) {
        int fd = posix_install_pidfd(process, child->pid, AETHER_POSIX_READ,
                                     AETHER_POSIX_FD_CLOEXEC);
        if (fd < 0)
            result = fd;
        else
            process->clone_pidfd = fd;
    }
    if (result == AETHER_OK)
        result = aether_unblock_thread(child->thread);
    if (result == AETHER_OK) {
        process->clone_child = child->pid;
        child->clone_origin = process->pid;
        posix_activate(child);
        return;
    }
    if (child != NULL)
        posix_reap(child);
    posix_clone_discard(process);
    clone_response(process, result, 0);
}
