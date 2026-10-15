/* `execve`, which is this program replaced by another.

   glibc's own is `posix/execve.c`, and it is a stub: `ENOSYS` and a
   `stub_warning`, written for a system whose `exec` is somewhere else. On
   Linux that somewhere is a system call generated from `syscalls.list`, which
   this port does not read, so the stub is what a program here gets -- and a
   shell that cannot exec is a shell that cannot run anything it was asked to
   run. What it does instead is stop with `Function not implemented`, which is
   the message a script's first external command produces.

   The server has had the operation all along: `AETHER_POSIX_EXEC`, decoded by
   `posix/exec.c`, carried out on a parked thread and answered only by a
   failure. So the whole of this file is the request -- the same packet a spawn
   carries, packed by `aether_exec_pack` (`sys/libsys/exec.c`, copied into this
   library because the packet's layout is the runtime's), sent with the
   connection's scratch region as the memory it is read from. That region is
   `AETHER_POSIX_TRANSFER_MAX` bytes and a packet may be
   `AETHER_EXEC_MAX_BYTES`, which is half of it, so nothing is allocated for
   the call.

   **A successful `execve` does not return**, which is why every `return` below
   is on a path that failed: the server parks the calling thread when the
   request arrives, lays the new program's image over the process, and lets the
   thread go at the new entry point. The old program -- including this call,
   its stack and the reply it would have waited for -- is gone, and the request
   it made is abandoned by the server rather than answered. `posix/exec.c` says
   the same thing at the point where it does it.

   The ABI asked for is `AETHER_EXEC_SYSV`: the standard ELF entry, with the
   stack the kernel's own does -- which is what a program this library was
   built for expects, and what every distribution's binary does. `NATIVE` is
   the other convention this system has, where a program is handed a bootstrap
   value in a register rather than an auxiliary vector, and it is chosen by
   whoever starts a program (`user/init/program.c`), not by the program calling
   `execve` -- which cannot choose for the file it names anyway. */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

#include "aether-libc.h"
#include "aether-posix.h"

#include <aether/exec.h>
#include <aether/posix.h>
#include <aether/process.h>

int __execve(const char *path, char *const argv[], char *const envp[]) {
    if (path == NULL)
        return __aether_finish(EFAULT);
    if (path[0] == 0)
        return __aether_finish(ENOENT);
    /* A null vector is an empty one and not a mistake. Linux counts a null
       `argv` or `envp` as zero strings -- its own `count()` returns nothing
       for a null pointer -- so `execve(program, arguments, NULL)` starts a
       program with no environment, which is how a program that wants none
       says so. Refusing it here refused the `diskfs` and `switchroot` checks,
       which is where this was found. */

    /* The two vectors are counted before anything is written, because the
       packet holds them as counts and offsets: one that does not fit is
       `E2BIG` and nothing else about the call has happened. A vector longer
       than the packet is the other half of that, and the packer is what
       refuses it. */
    uint32_t argument_count = 0;
    while (argv != NULL && argv[argument_count] != NULL) {
        if (argument_count == AETHER_EXEC_MAX_VECTORS)
            return __aether_finish(E2BIG);
        ++argument_count;
    }
    uint32_t environment_count = 0;
    while (envp != NULL && envp[environment_count] != NULL) {
        if (environment_count == AETHER_EXEC_MAX_VECTORS - argument_count)
            return __aether_finish(E2BIG);
        ++environment_count;
    }

    void *room = NULL;
    size_t capacity = 0;
    int error = __aether_scratch(&room, &capacity);
    if (error != 0)
        return __aether_finish(error);
    const struct aether_spawn_options options = {
        .abi = AETHER_EXEC_SYSV,
        .argument_count = argument_count,
        .environment_count = environment_count,
        .argv = argv,
        .envp = envp};
    int64_t size = aether_exec_pack(room, capacity, path, &options);
    if (size < 0)
        return __aether_finish(__aether_errno((int)size));

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_EXEC};
    error = __aether_posix_request(&control, __aether_scratch_memory(),
                                   (uint64_t)size, NULL, NULL);
    /* Reached only when the program was not replaced, so the answer is always
       a failure -- and a request that came back successful would mean the
       server replaced the program without moving the thread off this code,
       which is a state no caller could act on. It is reported as the failed
       `exec` it would have to be. */
    return __aether_finish(error != 0 ? error : EIO);
}
weak_alias(__execve, execve)
