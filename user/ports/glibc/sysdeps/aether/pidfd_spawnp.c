/* `pidfd_spawnp`, which is `posix_spawnp` answering with a pidfd instead of
   a number. `posix_spawnp` itself is answered by this library (see
   `spawni.c` and the notes in `aether-fork.c`); what is missing is the
   descriptor, and a caller that wants one is a caller that will use it as
   `waitpid`'s or `pidfd_send_signal`'s argument, neither of which takes
   one. */

#include <errno.h>
#include <spawn.h>
#include <sys/types.h>

int pidfd_spawnp(pid_t *pid, const char *path,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp, char *const argv[],
                 char *const envp[]) {
    (void)pid;
    (void)path;
    (void)file_actions;
    (void)attrp;
    (void)argv;
    (void)envp;
    __set_errno(ENOSYS);
    return -1;
}
