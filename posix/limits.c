#include "limits.h"
#include "credential.h"
#include <aether/exec.h>
#include <aether/syscall.h>

/* A resource limit is two numbers: what the process is held to, and the most it
 * may be raised to. */

/* The most a resource can be raised to. This is also where a fresh process
 * starts, and it is the only place a resource's ceiling is written down. */
/* The descriptor table is currently kept in a compact per-process view with 128
 * entries, but Linux daemons set RLIMIT_NOFILE to 65536 during startup before
 * they have opened any descriptors. */
#define POSIX_RLIMIT_NOFILE_CEILING 65536U

static uint64_t ceiling(uint64_t resource) {
    switch (resource) {
    case AETHER_POSIX_RLIMIT_NOFILE:
        return POSIX_RLIMIT_NOFILE_CEILING;
    case AETHER_POSIX_RLIMIT_STACK:
        /* What a spawn request may ask for. */
        return AETHER_EXEC_MAX_STACK;
    default:
        return AETHER_POSIX_RLIMIT_INFINITY;
    }
}

static uint64_t initial_limit(uint64_t resource) {
    if (resource == AETHER_POSIX_RLIMIT_RTPRIO)
        return 0;
    if (resource == AETHER_POSIX_RLIMIT_NOFILE)
        return AETHER_POSIX_FD_LIMIT;
    return ceiling(resource);
}

void posix_rlimit_reset(struct posix_process *process) {
    for (uint32_t resource = 0; resource < AETHER_POSIX_RLIMIT_COUNT;
         ++resource) {
        uint64_t most = initial_limit(resource);
        process->rlimit_soft[resource] = most;
        process->rlimit_hard[resource] = most;
    }
}

/* A fork is a copy of a process, and a limit is part of what the process is:
 * the child begins with what the parent had, including limits the parent
 * lowered for itself. */
void posix_rlimit_inherit(struct posix_process *child,
                          const struct posix_process *parent) {
    for (uint32_t resource = 0; resource < AETHER_POSIX_RLIMIT_COUNT;
         ++resource) {
        child->rlimit_soft[resource] = parent->rlimit_soft[resource];
        child->rlimit_hard[resource] = parent->rlimit_hard[resource];
    }
}

static bool known(uint64_t resource) {
    return resource < AETHER_POSIX_RLIMIT_COUNT;
}

int posix_rlimit_get(struct posix_process *process,
                     struct aether_posix_control *control) {
    uint64_t resource = control->arguments[0];
    if (!known(resource))
        return AETHER_INVALID;
    control->arguments[0] = process->rlimit_soft[resource];
    control->arguments[1] = process->rlimit_hard[resource];
    return AETHER_OK;
}

int posix_rlimit_set(struct posix_process *process,
                     struct aether_posix_control *control) {
    uint64_t resource = control->arguments[0];
    if (!known(resource))
        return AETHER_INVALID;
    uint64_t soft = control->arguments[1];
    uint64_t hard = control->arguments[2];
    /* The two are a pair, and the pair has an order: the soft limit is what the
     * process is held to and the hard limit is what it may raise that to, so a
     * soft limit above its hard limit describes nothing. */
    if (soft > hard)
        return AETHER_INVALID;
    /* Lowering is always allowed, and raising back up to where the process
     * started is allowed too -- that is what a program does when it restores
     * what it saved. */
    uint64_t most = ceiling(resource);
    if (hard > most || (hard > process->rlimit_hard[resource] &&
                        !posix_capable(process, AETHER_POSIX_CAP_SYS_RESOURCE)))
        return AETHER_POSIX_PERMISSION;
    process->rlimit_soft[resource] = soft;
    process->rlimit_hard[resource] = hard;
    posix_publish(process);
    return AETHER_OK;
}

static uint32_t priority_id(const struct posix_process *process,
                            uint64_t which) {
    if (which == AETHER_POSIX_PRIO_PROCESS)
        return process->pid;
    if (which == AETHER_POSIX_PRIO_PGRP)
        return process->pgid;
    return process->uid;
}

int posix_priority(struct posix_process *process,
                   struct aether_posix_control *control) {
    uint64_t which = control->arguments[0];
    uint64_t who = control->arguments[1];
    if (which > AETHER_POSIX_PRIO_USER || who > UINT32_MAX)
        return AETHER_INVALID;
    if (who == 0)
        who = priority_id(process, which);
    bool setting = control->operation == AETHER_POSIX_SETPRIORITY;
    bool privileged =
        setting && posix_capable(process, AETHER_POSIX_CAP_SYS_NICE);
    bool found = false;
    for (size_t index = 0; index < posix_process_scan_limit(); ++index) {
        const struct posix_process *target = posix_processes[index];
        if (target == NULL || target->pid == 0 || target->reap_pending ||
            target->state == AETHER_POSIX_REAPED)
            continue;
        if (priority_id(target, which) != who) {
            if (which != AETHER_POSIX_PRIO_PROCESS)
                continue;
            int64_t thread = aether_program_thread(target->thread, who);
            if (thread < 0)
                continue;
            (void)aether_destroy_handle((aether_handle_t)thread);
        }
        found = true;
        if (!setting)
            break;
        if (!privileged && process->euid != target->uid &&
            process->euid != target->euid)
            return AETHER_POSIX_PERMISSION;
    }
    if (!found)
        return AETHER_POSIX_NO_PROCESS;
    /* The scheduler uses a single default nice value. */
    if (setting && control->arguments[2] != 0)
        return AETHER_POSIX_NOT_SUPPORTED;
    control->arguments[0] = 0;
    return AETHER_OK;
}

/* Resolve a POSIX process ID to its main thread, or a kernel TID to a member
 * of that process. Keep the process pool pinned while checking credentials. */
int posix_scheduler(struct posix_process *process,
                    struct aether_posix_control *control, uint64_t sender) {
    uint64_t *args = control->arguments;
    if (args[0] > AETHER_POSIX_SCHED_SETPARAM || args[1] > INT32_MAX ||
        args[2] > UINT32_MAX || args[3] > UINT32_MAX)
        return AETHER_INVALID;
    uint64_t operation = args[0];
    uint64_t identifier = args[1] == 0 ? sender : args[1];
    bool setting = operation != AETHER_POSIX_SCHED_GET;
    uint32_t policy = (uint32_t)args[2];
    uint32_t priority = (uint32_t)args[3];
    if (setting && priority > AETHER_SCHED_PRIORITY_MAX)
        return AETHER_INVALID;
    if (operation == AETHER_POSIX_SCHED_SET &&
        (policy > AETHER_SCHED_RR ||
         (policy == AETHER_SCHED_OTHER ? priority != 0 : priority == 0)))
        return AETHER_INVALID;
    ulock_lock(&posix_process_pool.lock);
    struct posix_process *target = NULL;
    aether_handle_t handle = 0;
    bool owned = false;
    /* Prefer the caller's own TIDs: libc threads use kernel identifiers. */
    int64_t found = aether_program_thread(process->thread, identifier);
    if (found >= 0) {
        target = process;
        handle = (aether_handle_t)found;
        owned = true;
    }
    for (size_t index = 0; target == NULL && index < posix_process_scan_limit();
         ++index) {
        struct posix_process *candidate = posix_processes[index];
        if (candidate == NULL || candidate->pid == 0 ||
            candidate->reap_pending || candidate->state == AETHER_POSIX_REAPED)
            continue;
        if (candidate->pid == identifier) {
            target = candidate;
            handle = candidate->thread;
            break;
        }
        found = aether_program_thread(candidate->thread, identifier);
        if (found >= 0) {
            target = candidate;
            handle = (aether_handle_t)found;
            owned = true;
        }
    }
    int result = AETHER_POSIX_NO_PROCESS;
    if (target != NULL) {
        struct aether_thread_scheduler current;
        result = (int)aether_call6(AETHER_SYS_THREAD_SCHEDULER_INFO, handle,
                                   (uintptr_t)&current, 0, 0, 0, 0);
        if (result == AETHER_OK && setting) {
            if (operation == AETHER_POSIX_SCHED_SETPARAM)
                policy = current.policy;
            bool privileged = posix_capable(process, AETHER_POSIX_CAP_SYS_NICE);
            uint64_t limit = process->rlimit_soft[AETHER_POSIX_RLIMIT_RTPRIO];
            if (!privileged && process->euid != target->uid &&
                process->euid != target->euid)
                result = AETHER_POSIX_PERMISSION;
            else if (!privileged && policy != AETHER_SCHED_OTHER &&
                     ((limit == 0 && policy != current.policy) ||
                      (priority > current.priority && priority > limit)))
                result = AETHER_POSIX_PERMISSION;
            else
                result = (int)aether_call6(AETHER_SYS_THREAD_SCHEDULER, handle,
                                           policy, priority, 0, 0, 0);
        }
        if (result == AETHER_OK && !setting) {
            args[0] = current.policy;
            args[1] = current.priority;
        }
    }
    if (owned)
        (void)aether_destroy_handle(handle);
    ulock_unlock(&posix_process_pool.lock);
    return result;
}
