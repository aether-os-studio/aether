#include "terminal.h"
#include "credential.h"
#include "group.h"
#include "pty.h"
#include "signal.h"

static int acquire(struct posix_process *process,
                   struct posix_terminal *terminal, bool force) {
    if (process->sid != process->pid || process->pty != NULL ||
        (process->terminal != NULL && process->terminal != terminal))
        return AETHER_POSIX_PERMISSION;
    if (terminal->session != 0 && terminal->session != process->sid) {
        if (!force || !posix_capable(process, AETHER_POSIX_CAP_SYS_ADMIN))
            return AETHER_POSIX_PERMISSION;
        if (terminal->epoch == UINT64_MAX)
            return AETHER_LIMIT;
        /* Privileged TIOCSCTTY(1) detaches the previous session. */
        for (size_t index = 0; index < posix_process_capacity; ++index) {
            struct posix_process *member = posix_processes[index];
            if (member != NULL && member->terminal == terminal) {
                member->terminal = NULL;
                posix_terminal_changed(member);
            }
        }
        terminal->session = 0;
        terminal->foreground = 0;
    }
    if (process->terminal == terminal)
        return AETHER_OK;
    if (terminal->session == 0) {
        if (terminal->epoch == UINT64_MAX)
            return AETHER_LIMIT;
        ++terminal->epoch;
        terminal->session = process->sid;
        terminal->foreground = process->pgid;
    }
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *member = posix_processes[index];
        if (member != NULL && member->pid != 0 && member->sid == process->sid &&
            member->state == AETHER_POSIX_RUNNING)
            member->terminal = terminal;
    }
    posix_terminal_publish(terminal);
    return AETHER_OK;
}

void posix_terminal_open(struct posix_process *process,
                         struct posix_terminal *terminal, bool noctty) {
    /* The descriptor's terminal was assigned after its initial publication. */
    posix_terminal_changed(process);
    if (!noctty && terminal != NULL && process->terminal == NULL &&
        process->sid == process->pid && terminal->session == 0)
        (void)acquire(process, terminal, false);
}

void posix_terminal_exit(struct posix_process *process) {
    /* A process has at most one controlling terminal and it may be either kind,
     * so both are given up here: a program that exits while holding a pair owes
     * the shell behind it the same hangup it owes a console. */
    posix_pty_exit(process);
    struct posix_terminal *terminal = process->terminal;
    process->terminal = NULL;
    posix_terminal_changed(process);
    if (terminal == NULL || process->sid != process->pid)
        return;
    uint32_t foreground = terminal->foreground;
    terminal->session = 0;
    terminal->foreground = 0;
    if (terminal->epoch != UINT64_MAX)
        ++terminal->epoch;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *member = posix_processes[index];
        if (member != NULL && member->terminal == terminal)
            member->terminal = NULL;
    }
    posix_terminal_publish(terminal);
    posix_signal_group(foreground, 1);
    posix_signal_group(foreground, 18);
}

int posix_terminal_request(struct posix_process *process,
                           struct aether_posix_control *control) {
    uint64_t *arguments = control->arguments;
    if (arguments[0] >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[arguments[0]].description == NULL)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[arguments[0]].description;
    /* The descriptor says which kind of terminal it is on, and the two kinds
     * answer the same five operations out of different places: a console's
     * foreground group is kept in the route the driver reads, and a pair's is
     * kept in the pair. */
    if (description->kind == POSIX_DESCRIPTION_PTY)
        return posix_pty_terminal_request(process, description, control);
    if (description->kind != POSIX_DESCRIPTION_TERMINAL ||
        arguments[1] == AETHER_POSIX_TERMINAL_OPEN_PEER)
        return AETHER_POSIX_NOT_TERMINAL;
    struct posix_terminal *terminal = description->terminal;
    uint64_t operation = arguments[1];
    if (operation < AETHER_POSIX_TERMINAL_GET_GROUP ||
        operation > AETHER_POSIX_TERMINAL_RELEASE ||
        (operation != AETHER_POSIX_TERMINAL_SET_GROUP && arguments[3] != 0) ||
        (operation != AETHER_POSIX_TERMINAL_SET_GROUP &&
         operation != AETHER_POSIX_TERMINAL_ACQUIRE && arguments[2] != 0))
        return AETHER_INVALID;
    if (operation == AETHER_POSIX_TERMINAL_ACQUIRE)
        return arguments[2] <= 1 ? acquire(process, terminal, arguments[2] != 0)
                                 : AETHER_INVALID;
    if (process->terminal != terminal || terminal->session != process->sid)
        return AETHER_POSIX_NOT_TERMINAL;
    if (operation == AETHER_POSIX_TERMINAL_RELEASE) {
        posix_terminal_exit(process);
        return AETHER_OK;
    }
    if (operation == AETHER_POSIX_TERMINAL_GET_GROUP) {
        arguments[0] = terminal->foreground;
        return AETHER_OK;
    }
    if (operation == AETHER_POSIX_TERMINAL_GET_SESSION) {
        arguments[0] = terminal->session;
        return AETHER_OK;
    }
    if (arguments[2] == 0 || arguments[2] > INT32_MAX)
        return AETHER_INVALID;
    if (!posix_group_exists((uint32_t)arguments[2], process->sid))
        return AETHER_POSIX_PERMISSION;
    if (process->pgid != terminal->foreground) {
        bool suppressed;
        int result =
            posix_signal_suppressed(process, arguments[3], 22, &suppressed);
        if (result != AETHER_OK)
            return result;
        if (!suppressed) {
            if (posix_group_orphaned(process->pgid))
                return AETHER_POSIX_IO_ERROR;
            posix_signal_group(process->pgid, 22);
            return AETHER_INTERRUPTED;
        }
    }
    terminal->foreground = (uint32_t)arguments[2];
    posix_terminal_publish(terminal);
    return AETHER_OK;
}
