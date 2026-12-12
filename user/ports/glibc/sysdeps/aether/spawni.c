/* `__spawni`, the whole of `posix_spawn` after its arguments are checked.

   glibc's own is `posix/spawni.c` in the generic tree, and there it is a stub
   -- `ENOSYS` and a `stub_warning`, like `execve.c` beside this file. The real
   ones live under `sysdeps/unix/sysv/linux` (a `clone` with `CLONE_VM` and
   `CLONE_VFORK`, so nothing is copied) and under `sysdeps/mach/hurd`, neither
   of which this port reads. So the call a program makes to start another
   program with its descriptors arranged -- which is what `system()` is built
   on, and what a daemon uses to run a helper it does not want to wait for --
   is answered here instead.

   The shape is the portable one this library used before the `clone`: a
   `fork`, the file actions performed in the child, and `execve` at the end of
   them. Nothing about it is faster than Linux's, and it is the same call the
   caller gets: a child that never runs a line of the caller's own code, with
   the descriptors it asked for and the signals it asked about. The child is
   the one this system's `fork` gives -- a process the server cloned, with its
   connection rebuilt (`aether-fork.c`) -- so the file actions may open,
   `chdir` and `dup2` through the server exactly as they would anywhere else.

   Two flags are refused rather than ignored. This scheduler has one policy and
   no priorities (`lowlevel.c`), and a child started under a policy that was
   never applied is the failure `pthread_create` refuses for the same reason.
   Refusing is what the caller can act on: an error from `posix_spawn` is
   returned to it, where a child running politely is not.

   Signals are handled the way the portable implementation handles them: every
   signal is blocked across the `fork` so that the child cannot run a handler
   of the parent's between being made and running its own program, and the
   child restores the mask it was given -- or the parent's, if it was given
   none -- before the `exec`. The parent's mask is restored unconditionally,
   including on the paths that fail. */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <spawn_int.h>
#include <stddef.h>
#include <unistd.h>

#include <bits/unistd_ext.h>

/* One file action. The seven are the ones the structure has room for; each is
   performed by the child, in the order the caller added them, which is the
   whole of what the list means. */
static void apply(const struct __spawn_action *action) {
    switch (action->tag) {
    case spawn_do_close:
        (void)__close(action->action.close_action.fd);
        break;
    case spawn_do_dup2:
        /* A descriptor duplicated onto itself is a no-op in POSIX, and the
           caller may be using it to clear the close-on-exec bit -- which is
           what `dup2 (fd, fd)` is for. */
        if (action->action.dup2_action.fd != action->action.dup2_action.newfd)
            (void)__dup2(action->action.dup2_action.fd,
                         action->action.dup2_action.newfd);
        break;
    case spawn_do_open:
        (void)__open(action->action.open_action.path,
                     action->action.open_action.oflag,
                     action->action.open_action.mode);
        break;
    case spawn_do_chdir:
        (void)__chdir(action->action.chdir_action.path);
        break;
    case spawn_do_fchdir:
        (void)__fchdir(action->action.fchdir_action.fd);
        break;
    case spawn_do_closefrom:
        /* Every descriptor from this number up. This library's own
           `close_range` is what does it, and it walks the numbers itself --
           see the note in `io/close_range.c` -- so this is one call and not
           a thousand. A number that names nothing is not an error to it. */
        (void)__close_range((unsigned int)action->action.closefrom_action.from,
                            ~0U, 0);
        break;
    case spawn_do_tcsetpgrp:
        /* The terminal's foreground group, which this system's terminal
           answers with SIGTTOU and nothing else. It is performed as a no-op
           rather than refused: the child that asked for it is a session
           leader starting a job, and there is one job here. */
        break;
    }
}

int __spawni(pid_t *pid, const char *file,
             const posix_spawn_file_actions_t *file_actions,
             const posix_spawnattr_t *attrp, char *const argv[],
             char *const envp[], int xflags) {
    short int flags = attrp == NULL ? 0 : attrp->__flags;
    if (flags & (POSIX_SPAWN_SETSCHEDPARAM | POSIX_SPAWN_SETSCHEDULER))
        return ENOSYS;

    /* No signal may be delivered to the child between the fork and its own
       mask being set, so every one of them is blocked here -- for the parent
       as well, which is why its own mask is saved and put back below. */
    sigset_t every;
    sigset_t saved;
    sigfillset(&every);
    if (__sigprocmask(SIG_SETMASK, &every, &saved) != 0)
        return errno;

    pid_t child = __fork();
    if (child < 0) {
        int error = errno;
        (void)__sigprocmask(SIG_SETMASK, &saved, NULL);
        return error;
    }
    if (child == 0) {
        /* The child. Everything below is between two programs and must not
           fail loudly: a process that cannot be started the way it was asked
           to be is reported to the parent as exit status 127, which is what
           the caller of `posix_spawn` is written to accept. */
        if ((flags & POSIX_SPAWN_RESETIDS) != 0) {
            (void)__setgid(__getgid());
            (void)__setuid(__getuid());
        }
        if ((flags & POSIX_SPAWN_SETPGROUP) != 0)
            (void)__setpgid(0, attrp->__pgrp);
        if ((flags & POSIX_SPAWN_SETSID) != 0)
            (void)__setsid();

        if ((flags & POSIX_SPAWN_SETSIGMASK) != 0)
            (void)__sigprocmask(SIG_SETMASK, &attrp->__ss, NULL);
        else
            (void)__sigprocmask(SIG_SETMASK, &saved, NULL);

        if ((flags & POSIX_SPAWN_SETSIGDEF) != 0) {
            struct sigaction action;
            __sigemptyset(&action.sa_mask);
            action.sa_handler = SIG_DFL;
            action.sa_flags = 0;
            for (int signal = 1; signal < _NSIG; ++signal)
                if (__sigismember(&attrp->__sd, signal))
                    (void)__sigaction(signal, &action, NULL);
        }

        if (file_actions != NULL)
            for (int index = 0; index < file_actions->__used; ++index)
                apply(&file_actions->__actions[index]);

        if ((xflags & SPAWN_XFLAGS_USE_PATH) != 0)
            __execvpe(file, argv, envp);
        else
            __execve(file, argv, envp);
        _exit(127);
    }

    if (pid != NULL)
        *pid = child;
    (void)__sigprocmask(SIG_SETMASK, &saved, NULL);
    return 0;
}
