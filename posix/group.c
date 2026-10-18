#include "group.h"
#include "signal.h"

bool posix_group_exists(uint32_t group, uint32_t session) {
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *member = posix_processes[index];
        if (member != NULL && member->pid != 0 && !member->reap_pending &&
            member->state != AETHER_POSIX_REAPED && member->pgid == group &&
            member->sid == session)
            return true;
    }
    return false;
}

bool posix_group_orphaned(uint32_t group) {
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *member = posix_processes[index];
        if (member == NULL || member->pid == 0 ||
            member->state != AETHER_POSIX_RUNNING || member->pgid != group)
            continue;
        struct posix_process *parent = posix_find(member->ppid);
        if (parent != NULL && parent->state == AETHER_POSIX_RUNNING &&
            parent->sid == member->sid && parent->pgid != member->pgid)
            return false;
    }
    return true;
}

void posix_groups_snapshot(struct posix_group_snapshot *snapshot) {
    snapshot->count = 0;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *member = posix_processes[index];
        if (member == NULL || member->pid == 0 ||
            member->state != AETHER_POSIX_RUNNING)
            continue;
        size_t slot = 0;
        while (slot < snapshot->count && snapshot->groups[slot] != member->pgid)
            ++slot;
        if (slot == snapshot->count) {
            snapshot->groups[slot] = member->pgid;
            snapshot->orphaned[slot] = posix_group_orphaned(member->pgid);
            ++snapshot->count;
        }
    }
}

void posix_groups_changed(const struct posix_group_snapshot *snapshot) {
    for (size_t slot = 0; slot < snapshot->count; ++slot) {
        uint32_t group = snapshot->groups[slot];
        if (snapshot->orphaned[slot] || !posix_group_orphaned(group))
            continue;
        bool stopped = false;
        for (size_t index = 0; index < posix_process_capacity; ++index) {
            struct posix_process *member = posix_processes[index];
            stopped = stopped || (member != NULL && member->pid != 0 &&
                                  member->pgid == group &&
                                  member->state == AETHER_POSIX_RUNNING &&
                                  member->stop_signal != 0);
        }
        if (stopped) {
            posix_signal_group(group, 1);
            posix_signal_group(group, 18);
        }
    }
}

int64_t posix_group_identity(struct posix_process *process, uint32_t pid,
                             bool session) {
    struct posix_process *target = pid == 0 ? process : posix_find(pid);
    if (target == NULL)
        return AETHER_POSIX_NO_PROCESS;
    return session ? target->sid : target->pgid;
}

/* Children read their parent's identity from their own shared view. */
static void publish_children(const struct posix_process *parent) {
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *child = posix_processes[index];
        if (child == NULL || child->pid == 0 || child->ppid != parent->pid ||
            child->state == AETHER_POSIX_REAPED)
            continue;
        child->parent_pgid = parent->pgid;
        child->parent_sid = parent->sid;
        posix_publish(child);
    }
}

int posix_setpgid(struct posix_process *process, uint32_t pid, uint32_t group) {
    if (pid == 0)
        pid = process->pid;
    if (group == 0)
        group = pid;
    struct posix_process *target = posix_find(pid);
    if (target == NULL || target->state != AETHER_POSIX_RUNNING ||
        (target != process && target->ppid != process->pid))
        return AETHER_POSIX_NO_PROCESS;
    if (target != process && target->execed)
        return AETHER_POSIX_CHILD_EXECED;
    if (target->sid != process->sid || target->sid == target->pid ||
        (group != target->pid && !posix_group_exists(group, process->sid)))
        return AETHER_POSIX_PERMISSION;
    struct posix_group_snapshot snapshot;
    posix_groups_snapshot(&snapshot);
    target->pgid = group;
    posix_publish(target);
    publish_children(target);
    posix_groups_changed(&snapshot);
    return AETHER_OK;
}

int64_t posix_setsid(struct posix_process *process) {
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *member = posix_processes[index];
        if (member != NULL && member->pid != 0 && !member->reap_pending &&
            member->state != AETHER_POSIX_REAPED &&
            member->pgid == process->pid)
            return AETHER_POSIX_PERMISSION;
    }
    struct posix_group_snapshot snapshot;
    posix_groups_snapshot(&snapshot);
    process->terminal = NULL;
    process->pty = NULL;
    process->sid = process->pid;
    process->pgid = process->pid;
    posix_publish(process);
    publish_children(process);
    posix_groups_changed(&snapshot);
    return process->sid;
}
