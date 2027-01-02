#include "port.h"
#include <aether/ambus.h>
#include <aether/exec.h>
#include <aether/process.h>
#include <port-ipc.h>
#include <signal.h>
#include <limits.h>
#include <stdio.h>
#include <sys/wait.h>
#include <sched.h>

struct child {
    struct child *next;
    aether_handle_t handle;
    pid_t pid;
};

static struct child *children;
static struct aether_bootstrap fork_bootstrap;
uint64_t port_reaped_ns;

/* Exec retains the ability to wait on the same programs. The kernel handles
 * are duplicated into the destination space, then resolved by program id. */
size_t port_child_count(void) {
    size_t count = 0;
    for (struct child *child = children; child; child = child->next)
        ++count;
    return count;
}

int port_save_children(aether_handle_t destination, aether_handle_t *out) {
    for (struct child *child = children; child; child = child->next) {
        int64_t handle = aether_duplicate_handle(
            child->handle, destination,
            AETHER_RIGHT_INSPECT | AETHER_RIGHT_MANAGE | AETHER_RIGHT_GROUP |
                AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER);
        if (handle < 0)
            return (int)handle;
        *out++ = (aether_handle_t)handle;
    }
    return AETHER_OK;
}

int port_restore_children(aether_handle_t startup, size_t offset,
                          size_t count) {
    for (size_t i = 0; i < count; ++i) {
        aether_handle_t handle;
        struct aether_program_info info;
        if (aether_memory_read(startup, offset, &handle, sizeof(handle)) ||
            !handle || aether_program_info(handle, &info) ||
            info.identifier > INT_MAX)
            return -1;
        struct child *child = malloc(sizeof(*child));
        if (!child)
            return -1;
        *child = (struct child){
            .next = children, .pid = (pid_t)info.identifier, .handle = handle};
        children = child;
        offset += sizeof(handle);
    }
    return 0;
}

pid_t getpid(void) { return port_pid; }
pid_t getppid(void) { return port_parent; }
pid_t getpgrp(void) { return port_group; }

pid_t fork(void) {
    struct child *child = malloc(sizeof(*child));
    if (!child)
        return port_error(ENOMEM);
    struct aether_thread_clone_result clone = {0};
    aether_handle_t caller = port_thread_handle(), self = caller;
    if (caller == AETHER_CURRENT_THREAD) {
        struct aether_thread_info info;
        int status = aether_thread_info(self, &info);
        if (status) {
            free(child);
            return port_status(status);
        }
        int64_t handle = aether_program_thread(self, info.identifier);
        if (handle < 0) {
            free(child);
            return port_status((int)handle);
        }
        self = (aether_handle_t)handle;
    }
    int status = aether_thread_clone(self, &clone);
    if (self != caller && status != AETHER_THREAD_CLONED)
        (void)aether_destroy_handle(self);
    if (status == AETHER_THREAD_CLONED) {
        /* The calling thread is the only thread in the child program. */
        fork_bootstrap = *aether_entry_bootstrap();
        if (fork_bootstrap.self != self)
            (void)aether_destroy_handle(fork_bootstrap.self);
        fork_bootstrap.self = self;
        aether_entry_bootstrap_value = &fork_bootstrap;
        port_fork_child();
        port_signal_fork();
        port_reaped_ns = 0;
        while (children) {
            struct child *inherited = children;
            children = children->next;
            (void)aether_destroy_handle(inherited->handle);
            free(inherited);
        }
        free(child);
        struct aether_program_info info;
        if (aether_program_info(aether_entry_bootstrap()->self, &info))
            _exit(127);
        port_parent = port_pid;
        port_pid = (pid_t)info.identifier;
        return 0;
    }
    if (!status) {
        (void)aether_destroy_handle(clone.address_space);
        (void)aether_destroy_handle(clone.handle_space);
        struct aether_program_info info;
        status = aether_program_info(clone.thread, &info);
        if (!status && info.identifier > INT_MAX)
            status = AETHER_LIMIT;
        if (!status)
            status = aether_unblock_thread(clone.thread);
        if (!status) {
            *child = (struct child){.next = children,
                                    .handle = clone.thread,
                                    .pid = (pid_t)info.identifier};
            children = child;
            return child->pid;
        }
        (void)aether_stop_thread(clone.thread, status);
        (void)aether_destroy_handle(clone.thread);
    }
    free(child);
    return port_status(status);
}

static bool selected(const struct child *child, pid_t pid) {
    return pid == -1 || pid == 0 || pid == -port_group || pid == child->pid;
}

int port_wait_children(pid_t pid) {
    size_t count = 0;
    for (struct child *child = children; child; child = child->next)
        count += selected(child, pid);
    if (!count)
        return port_error(ECHILD);
    aether_handle_t local;
    aether_handle_t *anchors =
        count == 1 ? &local : calloc(count, sizeof(*anchors));
    if (!anchors)
        return port_error(ENOMEM);
    size_t index = 0;
    for (struct child *child = children; child; child = child->next)
        if (selected(child, pid))
            anchors[index++] = child->handle;
    int result =
        port_terminal_wait(anchors, count, port_deadline(AETHER_WAIT_FOREVER));
    if (anchors != &local)
        free(anchors);
    if (port_timer_check())
        return -1;
    return port_status(result);
}

static int exit_status(const struct aether_program_info *info) {
    if (info->exit_reason == AETHER_EXIT_NORMAL)
        return ((int)info->exit_code & 255) << 8;
    if (info->exit_reason == AETHER_EXIT_TERMINATED && info->exit_code > 128 &&
        info->exit_code < 128 + NSIG)
        return (int)info->exit_code - 128;
    return info->exit_reason == AETHER_EXIT_FAULT ? SIGSEGV : SIGTERM;
}

pid_t waitpid(pid_t pid, int *status, int flags) {
    if (flags & ~(WNOHANG | WUNTRACED))
        return port_error(EINVAL);
    for (;;) {
        bool found = false;
        for (struct child **link = &children; *link; link = &(*link)->next) {
            struct child *child = *link;
            if (!selected(child, pid))
                continue;
            found = true;
            struct aether_program_info info;
            int result = aether_program_info(child->handle, &info);
            if (result)
                return port_status(result);
            if (info.state != AETHER_PROGRAM_DEAD)
                continue;
            struct aether_thread_info thread;
            if (!aether_thread_info(child->handle, &thread))
                port_reaped_ns += thread.runtime_ns;
            pid_t id = child->pid;
            if (status)
                *status = exit_status(&info);
            (void)aether_destroy_handle(child->handle);
            *link = child->next;
            free(child);
            return id;
        }
        if (!found)
            return port_error(ECHILD);
        if (flags & WNOHANG)
            return 0;
        if (port_wait_children(pid))
            return -1;
    }
}

pid_t wait(int *status) { return waitpid(-1, status, 0); }

int system(const char *command) {
    if (!command)
        return access("/bin/sh", X_OK) == 0;
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (!pid) {
        char *const argv[] = {"sh", "-c", (char *)command, NULL};
        execv("/bin/sh", argv);
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return status;
}

int kill(pid_t pid, int sig) {
    if (sig < 0 || sig >= NSIG)
        return port_error(EINVAL);
    if (pid == getpid())
        return sig ? raise(sig) : 0;
    for (struct child *child = children; child; child = child->next)
        if (child->pid == pid) {
            struct aether_program_info info;
            if (aether_program_info(child->handle, &info) ||
                info.state == AETHER_PROGRAM_DEAD)
                return port_error(ESRCH);
            if (!sig)
                return 0;
            if (sig == SIGKILL || sig == SIGTERM || sig == SIGINT)
                return port_status(
                    aether_stop_program(child->handle, 128 + sig));
            return port_error(ENOTSUP);
        }
    return port_error(ESRCH);
}

static size_t vector_count(char *const *v) {
    size_t n = 0;
    if (v)
        while (v[n])
            ++n;
    return n;
}

static int launch(const char *path, char *const *args, char *const *env,
                  aether_handle_t *child) {
    size_t argc = vector_count(args), envc = vector_count(env);
    if (argc > INT32_MAX || envc > UINT32_MAX)
        return port_error(E2BIG);
    char *absolute = port_path(path);
    if (!absolute)
        return -1;
    struct tree_images images;
    struct aether_image_source source = tree_images_open(&images, port_tree());
    struct aether_spawn_options options = {
        .argv = (const char *const *)args,
        .argument_count = (uint32_t)argc,
        .envp = (const char *const *)env,
        .environment_count = (uint32_t)envc,
        .endpoint = aether_entry_bootstrap()->endpoint,
        .endpoint_rights = AMBUS_CHANNEL_RIGHTS,
        .stack_size = 2U * 1024 * 1024,
        .inherit = port_inherit};
    int status;
    if (child) {
        options.inherit = NULL;
        int64_t handle =
            aether_process_prepare_source(&source, absolute, &options);
        status = handle < 0 ? (int)handle : AETHER_OK;
        if (!status) {
            *child = (aether_handle_t)handle;
            status = aether_unblock_thread(*child);
            if (status) {
                (void)aether_stop_thread(*child, status);
                (void)aether_destroy_handle(*child);
                *child = 0;
            }
        }
    } else {
        status = aether_process_replace_source(&source, absolute, &options);
    }
    free(absolute);
    return status == AETHER_NOT_SUPPORTED || status == AETHER_INVALID
               ? port_error(ENOEXEC)
               : port_status(status);
}

int port_spawn(const char *path, char *const *args, char *const *env,
               aether_handle_t *child) {
    if (!child)
        return port_error(EINVAL);
    *child = 0;
    return launch(path, args, env, child);
}

int execve(const char *path, char *const *args, char *const *env) {
    return launch(path, args, env, NULL);
}

int execv(const char *path, char *const *args) {
    return execve(path, args, environ);
}

int execvp(const char *file, char *const *args) {
    if (strchr(file, '/'))
        return execv(file, args);
    const char *path = getenv("PATH");
    char *dirs = strdup(path ? path : "/bin:/usr/bin");
    if (!dirs)
        return -1;
    char *p = dirs, *dir;
    int error = ENOENT;
    while ((dir = strsep(&p, ":"))) {
        char *name;
        if (asprintf(&name, "%s/%s", *dir ? dir : ".", file) < 0)
            break;
        execv(name, args);
        free(name);
        if (errno != ENOENT && errno != ENOTDIR)
            error = errno;
    }
    free(dirs);
    return port_error(error);
}
