/* `syscall`, which everywhere else is one instruction and here is a lookup.

   The port publishes the kernel's numbers (`bits/syscall.h`) because a program
   compiled elsewhere names them: systemd's `missing_syscall.h` writes its own
   fallback for every call the C library lacks, guarded by `#error "__NR_x not
   defined"`, and the numbers it wants are the kernel's own. What that file
   does not answer is the call. `syscall (SYS_getpid)` is a number and no
   symbol, so a binary from a distribution -- which nothing here can patch --
   reaches the C library's generic `misc/syscall.c` and is told `ENOSYS` by it,
   for every number there has ever been. That is not a refusal a program can
   act on; it is a program that cannot run.

   So the call is a translation, and this file is the table. The numbers are
   the kernel's and what each one *means* here is one of this directory's own
   entry points: `SYS_getpid` is `getpid`, `SYS_openat` is `openat`. The
   arguments travel in the order Linux gives them, because that is the order
   the caller passed them in -- a program that calls `syscall (SYS_read, fd,
   buffer, size)` has already committed to Linux's shape for that number, and
   reading them in any other order would be reading someone else's call.

   A number with no entry point here is still `ENOSYS`, and that is the honest
   answer: this is the port's set of calls and not the kernel's, and a program
   asking for something the system does not have is better told so than handed
   a plausible-looking zero. What is deliberately absent is worth naming, since
   each is a call a distribution's program may make: futex priority inheritance
   and requeue operations, `pidfd_getfd` (a descriptor is the server's to hand
   out and not something to reach into another process for) and the `io_uring_*`
   and `bpf` families, which have no object in this system to be about. `clone`
   and process-form `clone3` are routed to the server's structured clone
   request; namespace and thread forms remain refused until their objects exist.
   The pidfd family itself is here: a pidfd is a descriptor that watches a
   process, which this system has -- see `pidfd_open` above. */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/sendfile.h>
#include <sys/capability.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <linux/seccomp.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/random.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <grp.h>
#include <time.h>
#include <termios.h>
#include <unistd.h>
#include <aether/syscall.h>

#include "clone3.h"
#include "aether-posix.h"
#include "aether-libc.h"
#include "signal-session.h"
#include "aether-linux-syscall.h"
#include <aether-machine.h>

extern int pidfd_open(pid_t pid, unsigned int flags);
extern int pidfd_send_signal(int pidfd, int signal, siginfo_t *info,
                             unsigned int flags);

enum {
    AETHER_FUTEX_WAIT = 0,
    AETHER_FUTEX_WAKE = 1,
    AETHER_FUTEX_WAIT_BITSET = 9,
    AETHER_FUTEX_WAKE_BITSET = 10,
    AETHER_FUTEX_CMD_MASK = 127,
    AETHER_FUTEX_PRIVATE_FLAG = 128,
    AETHER_FUTEX_CLOCK_REALTIME = 256,
};

#define AETHER_FUTEX_BITSET_MATCH_ANY UINT32_MAX

static long int raw_futex(uint32_t *word, int operation, uint32_t value,
                          const struct timespec *timeout, uint32_t bitset) {
    int command = operation & AETHER_FUTEX_CMD_MASK;
    if ((operation & ~(AETHER_FUTEX_CMD_MASK | AETHER_FUTEX_PRIVATE_FLAG |
                       AETHER_FUTEX_CLOCK_REALTIME)) != 0 ||
        ((operation & AETHER_FUTEX_CLOCK_REALTIME) != 0 &&
         command != AETHER_FUTEX_WAIT_BITSET))
        return __aether_finish(EINVAL);
    if (command == AETHER_FUTEX_WAIT_BITSET ||
        command == AETHER_FUTEX_WAKE_BITSET) {
        if (bitset == 0)
            return __aether_finish(EINVAL);
        if (bitset != AETHER_FUTEX_BITSET_MATCH_ANY)
            return __aether_finish(ENOSYS);
    }
    if (command == AETHER_FUTEX_WAKE || command == AETHER_FUTEX_WAKE_BITSET) {
        if ((int32_t)value < 0)
            return __aether_finish(EINVAL);
        int64_t result = aether_futex_wake(word, value);
        return result < 0 ? __aether_finish(__aether_errno((int)result))
                          : result;
    }
    if (command != AETHER_FUTEX_WAIT && command != AETHER_FUTEX_WAIT_BITSET)
        return __aether_finish(ENOSYS);
    uint64_t deadline = AETHER_WAIT_FOREVER;
    if (timeout != NULL) {
        if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 ||
            timeout->tv_nsec >= 1000000000 ||
            (uint64_t)timeout->tv_sec >
                (UINT64_MAX - (uint64_t)timeout->tv_nsec) / 1000000000)
            return __aether_finish(EINVAL);
        uint64_t nanoseconds =
            (uint64_t)timeout->tv_sec * 1000000000 + (uint64_t)timeout->tv_nsec;
        if (command == AETHER_FUTEX_WAIT) {
            int64_t clock = aether_clock(AETHER_CLOCK_MONOTONIC);
            if (clock < 0)
                return __aether_finish(__aether_errno((int)clock));
            uint64_t now = (uint64_t)clock;
            deadline =
                nanoseconds > UINT64_MAX - now ? UINT64_MAX : now + nanoseconds;
        } else if ((operation & AETHER_FUTEX_CLOCK_REALTIME) != 0) {
            int64_t wall = aether_clock(AETHER_CLOCK_REALTIME);
            if (wall < 0)
                return __aether_finish(__aether_errno((int)wall));
            int64_t monotonic = aether_clock(AETHER_CLOCK_MONOTONIC);
            if (monotonic < 0)
                return __aether_finish(__aether_errno((int)monotonic));
            uint64_t now = (uint64_t)monotonic;
            uint64_t remaining =
                nanoseconds > (uint64_t)wall ? nanoseconds - (uint64_t)wall : 0;
            deadline =
                remaining > UINT64_MAX - now ? UINT64_MAX : now + remaining;
        } else {
            deadline = nanoseconds;
        }
    }
    int result = aether_futex_wait(word, value, deadline);
    return result == AETHER_OK
               ? 0
               : __aether_finish(
                     result == AETHER_BUSY ? EAGAIN : __aether_errno(result));
}

long int syscall(long int number, ...) {
    va_list arguments;
    va_start(arguments, number);

    long int result;
#if __WORDSIZE == 64
    switch (number) {
    case SYS_futex: {
        uint32_t *word = va_arg(arguments, uint32_t *);
        int operation = (int)va_arg(arguments, long int);
        uint32_t value = (uint32_t)va_arg(arguments, long int);
        int command = operation & AETHER_FUTEX_CMD_MASK;
        const struct timespec *timeout = NULL;
        uint32_t bitset = AETHER_FUTEX_BITSET_MATCH_ANY;
        if (command == AETHER_FUTEX_WAIT ||
            command == AETHER_FUTEX_WAIT_BITSET ||
            command == AETHER_FUTEX_WAKE_BITSET)
            timeout = va_arg(arguments, const struct timespec *);
        if (command == AETHER_FUTEX_WAIT_BITSET ||
            command == AETHER_FUTEX_WAKE_BITSET) {
            (void)va_arg(arguments, void *);
            bitset = (uint32_t)va_arg(arguments, long int);
        }
        result = raw_futex(word, operation, value, timeout, bitset);
        break;
    }

    case SYS_getpid:
        result = (long int)getpid();
        break;

    case SYS_getppid:
        result = (long int)getppid();
        break;

    case SYS_gettid:
        result = (long int)__gettid();
        break;

    case SYS_getcpu: {
        unsigned int *cpu = va_arg(arguments, unsigned int *);
        unsigned int *node = va_arg(arguments, unsigned int *);
        result = getcpu(cpu, node);
        break;
    }

    case SYS_tgkill: {
        pid_t process = (pid_t)va_arg(arguments, long int);
        pid_t thread = (pid_t)va_arg(arguments, long int);
        int signal = (int)va_arg(arguments, long int);
        result = tgkill(process, thread, signal);
        break;
    }

    case SYS_reboot: {
        uint32_t magic1 = (uint32_t)va_arg(arguments, unsigned long);
        uint32_t magic2 = (uint32_t)va_arg(arguments, unsigned long);
        int command = (int)va_arg(arguments, unsigned long);
        if (magic1 != UINT32_C(0xfee1dead) ||
            (magic2 != UINT32_C(672274793) && magic2 != UINT32_C(85072278) &&
             magic2 != UINT32_C(369367448) && magic2 != UINT32_C(537993216))) {
            __set_errno(EINVAL);
            result = -1;
        } else
            result = reboot(command);
        break;
    }

    case SYS_getuid:
        result = (long int)getuid();
        break;

    case SYS_geteuid:
        result = (long int)geteuid();
        break;

    case SYS_getgid:
        result = (long int)getgid();
        break;

    case SYS_getegid:
        result = (long int)getegid();
        break;

    case SYS_setuid: {
        long uid = va_arg(arguments, long int);
        result = (long int)setuid(uid);
        break;
    }

    case SYS_setgid: {
        long gid = va_arg(arguments, long int);
        result = (long int)setgid(gid);
        break;
    }

    case SYS_setreuid: {
        uid_t real = (uid_t)va_arg(arguments, long int);
        uid_t effective = (uid_t)va_arg(arguments, long int);
        result = setreuid(real, effective);
        break;
    }

    case SYS_setregid: {
        gid_t real = (gid_t)va_arg(arguments, long int);
        gid_t effective = (gid_t)va_arg(arguments, long int);
        result = setregid(real, effective);
        break;
    }

    case SYS_getresuid: {
        uid_t *real = va_arg(arguments, uid_t *);
        uid_t *effective = va_arg(arguments, uid_t *);
        uid_t *saved = va_arg(arguments, uid_t *);
        result = getresuid(real, effective, saved);
        break;
    }

    case SYS_getresgid: {
        gid_t *real = va_arg(arguments, gid_t *);
        gid_t *effective = va_arg(arguments, gid_t *);
        gid_t *saved = va_arg(arguments, gid_t *);
        result = getresgid(real, effective, saved);
        break;
    }

    case SYS_setresuid: {
        uid_t real = (uid_t)va_arg(arguments, long int);
        uid_t effective = (uid_t)va_arg(arguments, long int);
        uid_t saved = (uid_t)va_arg(arguments, long int);
        result = setresuid(real, effective, saved);
        break;
    }

    case SYS_setresgid: {
        gid_t real = (gid_t)va_arg(arguments, long int);
        gid_t effective = (gid_t)va_arg(arguments, long int);
        gid_t saved = (gid_t)va_arg(arguments, long int);
        result = setresgid(real, effective, saved);
        break;
    }

#ifdef SYS_getpgrp
    case SYS_getpgrp:
        result = (long int)getpgrp();
        break;

#endif
    case SYS_getpgid: {
        int process = (int)va_arg(arguments, long int);
        result = (long int)getpgid(process);
        break;
    }

    case SYS_setpgid: {
        int process = (int)va_arg(arguments, long int);
        int group = (int)va_arg(arguments, long int);
        result = (long int)setpgid(process, group);
        break;
    }

    case SYS_setsid:
        result = (long int)setsid();
        break;

    case SYS_clone: {
        unsigned long flags = va_arg(arguments, unsigned long);
        if ((flags & (CLONE_PIDFD | CLONE_PARENT_SETTID)) ==
            (CLONE_PIDFD | CLONE_PARENT_SETTID)) {
            result = __aether_finish(EINVAL);
            break;
        }
        void *stack = va_arg(arguments, void *);
        struct clone_args args = {.flags = flags & ~UINT64_C(0xff),
                                  .exit_signal = flags & UINT64_C(0xff)};
        __aether_linux_clone_args(flags, &arguments, &args);
        result = stack != NULL ? __aether_finish(ENOSYS)
                               : __aether_clone3(&args, sizeof(args));
        break;
    }

#ifdef SYS_clone3
    case SYS_clone3: {
        const void *args = va_arg(arguments, const void *);
        size_t size = va_arg(arguments, size_t);
        result = __aether_clone3(args, size);
        break;
    }
#endif

    case SYS_waitid: {
        idtype_t type = (idtype_t)va_arg(arguments, long int);
        id_t id = (id_t)va_arg(arguments, long int);
        siginfo_t *info = va_arg(arguments, siginfo_t *);
        int options = (int)va_arg(arguments, long int);
        struct rusage *usage = va_arg(arguments, struct rusage *);
        siginfo_t ignored;
        result = __waitid(type, id, info != NULL ? info : &ignored, options);
        if (result == 0 && usage != NULL)
            *usage = (struct rusage){0};
        break;
    }

    case SYS_getgroups: {
        int count = (int)va_arg(arguments, long int);
        void *list = va_arg(arguments, void *);
        result = (long int)getgroups(count, list);
        break;
    }

    case SYS_setgroups: {
        size_t count = (size_t)va_arg(arguments, unsigned long int);
        const gid_t *list = va_arg(arguments, const gid_t *);
        result = setgroups(count, list);
        break;
    }

    case SYS_uname: {
        void *name = va_arg(arguments, void *);
        result = (long int)uname(name);
        break;
    }

    case SYS_sysinfo: {
        void *information = va_arg(arguments, void *);
        result = (long int)sysinfo(information);
        break;
    }

    case SYS_sched_yield:
        result = (long int)sched_yield();
        break;

    case SYS_sched_get_priority_min:
        result = sched_get_priority_min((int)va_arg(arguments, long int));
        break;
    case SYS_sched_get_priority_max:
        result = sched_get_priority_max((int)va_arg(arguments, long int));
        break;

#ifdef SYS_sched_getparam
    case SYS_sched_getparam: {
        pid_t thread = (pid_t)va_arg(arguments, long int);
        struct sched_param *parameters = va_arg(arguments, void *);
        result = sched_getparam(thread, parameters);
        break;
    }
#endif

#ifdef SYS_sched_getscheduler
    case SYS_sched_getscheduler: {
        pid_t thread = (pid_t)va_arg(arguments, long int);
        result = sched_getscheduler(thread);
        break;
    }
#endif

#ifdef SYS_sched_setscheduler
    case SYS_sched_setscheduler: {
        pid_t thread = (pid_t)va_arg(arguments, long int);
        int policy = (int)va_arg(arguments, long int);
        const struct sched_param *parameters = va_arg(arguments, const void *);
        result = __aether_sched_setscheduler(thread, policy, parameters);
        if (result < 0) {
            __set_errno((int)-result);
            result = -1;
        }
        break;
    }
#endif

#ifdef SYS_sched_setparam
    case SYS_sched_setparam: {
        pid_t thread = (pid_t)va_arg(arguments, long int);
        const struct sched_param *parameters = va_arg(arguments, const void *);
        result = sched_setparam(thread, parameters);
        break;
    }
#endif

#ifdef SYS_sched_rr_get_interval
    case SYS_sched_rr_get_interval: {
        pid_t thread = (pid_t)va_arg(arguments, long int);
        struct timespec *interval = va_arg(arguments, void *);
        result = sched_rr_get_interval(thread, interval);
        break;
    }
#endif
#if defined(SYS_sched_rr_get_interval_time64) && __TIMESIZE != 64
    case SYS_sched_rr_get_interval_time64: {
        pid_t thread = (pid_t)va_arg(arguments, long int);
        struct __timespec64 *interval = va_arg(arguments, void *);
        result = __sched_rr_get_interval64(thread, interval);
        break;
    }
#endif

    case SYS_prctl: {
        int option = (int)va_arg(arguments, long int);
        long second = va_arg(arguments, long int);
        long third = va_arg(arguments, long int);
        long fourth = va_arg(arguments, long int);
        long fifth = va_arg(arguments, long int);
        result = (long int)__aether_prctl(option, second, third, fourth, fifth);
        break;
    }

#ifdef SYS_seccomp
    case SYS_seccomp: {
        unsigned int operation = (unsigned int)va_arg(arguments, unsigned long);
        unsigned int flags = (unsigned int)va_arg(arguments, unsigned long);
        const void *argument = va_arg(arguments, const void *);
        if (operation == SECCOMP_SET_MODE_FILTER) {
            result =
                __aether_linux_seccomp(AETHER_SECCOMP_INSTALL, flags, argument);
        } else if (operation == SECCOMP_GET_ACTION_AVAIL) {
            result = __aether_linux_seccomp(AETHER_SECCOMP_ACTION_AVAILABLE,
                                            flags, argument);
        } else if (operation == SECCOMP_GET_NOTIF_SIZES) {
            result = __aether_finish(EOPNOTSUPP);
        } else {
            result = __aether_finish(EINVAL);
        }
        break;
    }
#endif

    case SYS_capget: {
        cap_user_header_t header = va_arg(arguments, cap_user_header_t);
        cap_user_data_t data = va_arg(arguments, cap_user_data_t);
        result = capget(header, data);
        break;
    }
    case SYS_capset: {
        cap_user_header_t header = va_arg(arguments, cap_user_header_t);
        cap_user_data_t data = va_arg(arguments, cap_user_data_t);
        result = capset(header, data);
        break;
    }

    case SYS_getrlimit: {
        int resource = (int)va_arg(arguments, long int);
        void *limit = va_arg(arguments, void *);
        result = (long int)getrlimit(resource, limit);
        break;
    }

    case SYS_setrlimit: {
        int resource = (int)va_arg(arguments, long int);
        void *limit = va_arg(arguments, void *);
        result = (long int)setrlimit(resource, limit);
        break;
    }

    case SYS_getpriority: {
        int which = (int)va_arg(arguments, long int);
        id_t who = (id_t)va_arg(arguments, long int);
        int saved = errno;
        __set_errno(0);
        int nice = getpriority(which, who);
        if (nice == -1 && errno != 0) {
            result = -1;
        } else {
            __set_errno(saved);
            result = (long)(20 - nice);
        }
        break;
    }

    case SYS_setpriority: {
        int which = (int)va_arg(arguments, long int);
        id_t who = (id_t)va_arg(arguments, long int);
        int priority = (int)va_arg(arguments, long int);
        result = setpriority(which, who, priority);
        break;
    }

    case SYS_getrusage: {
        int who = (int)va_arg(arguments, long int);
        void *usage = va_arg(arguments, void *);
        result = (long int)getrusage(who, usage);
        break;
    }

    case SYS_pidfd_open: {
        int pid = (int)va_arg(arguments, long int);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        result = (long int)pidfd_open(pid, flags);
        break;
    }

    case SYS_pidfd_send_signal: {
        int pidfd = (int)va_arg(arguments, long int);
        int signal = (int)va_arg(arguments, long int);
        siginfo_t *info = va_arg(arguments, siginfo_t *);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        result = (long int)pidfd_send_signal(pidfd, signal, info, flags);
        break;
    }

    case SYS_times: {
        void *buffer = va_arg(arguments, void *);
        result = (long int)times(buffer);
        break;
    }

#ifdef SYS_open
    case SYS_open: {
        const char *path = va_arg(arguments, const char *);
        int flags = (int)va_arg(arguments, long int);
        flags = __aether_linux_open_flags(flags);
        mode_t mode = (mode_t)va_arg(arguments, long int);
        result = (long int)open(path, flags, mode);
        break;
    }

#endif
    case SYS_openat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        int flags = (int)va_arg(arguments, long int);
        flags = __aether_linux_open_flags(flags);
        mode_t mode = (mode_t)va_arg(arguments, long int);
        result = (long int)openat(directory, path, flags, mode);
        break;
    }

    case SYS_close: {
        int descriptor = (int)va_arg(arguments, long int);
        result = (long int)close(descriptor);
        break;
    }

    case SYS_read: {
        int descriptor = (int)va_arg(arguments, long int);
        void *buffer = va_arg(arguments, void *);
        size_t size = (size_t)va_arg(arguments, unsigned long int);
        result = (long int)read(descriptor, buffer, size);
        break;
    }

    case SYS_write: {
        int descriptor = (int)va_arg(arguments, long int);
        void *buffer = va_arg(arguments, void *);
        size_t size = (size_t)va_arg(arguments, unsigned long int);
        result = (long int)write(descriptor, buffer, size);
        break;
    }

#ifdef SYS_sendfile
    case SYS_sendfile: {
        int out_fd = (int)va_arg(arguments, long int);
        int in_fd = (int)va_arg(arguments, long int);
        off_t *offset = va_arg(arguments, void *);
        size_t count = va_arg(arguments, unsigned long int);
        result = sendfile(out_fd, in_fd, offset, count);
        break;
    }
#endif
#if defined(SYS_sendfile64) &&                                                 \
    (!defined(SYS_sendfile) || SYS_sendfile64 != SYS_sendfile)
    case SYS_sendfile64: {
        int out_fd = (int)va_arg(arguments, long int);
        int in_fd = (int)va_arg(arguments, long int);
        off64_t *offset = va_arg(arguments, void *);
        size_t count = va_arg(arguments, unsigned long int);
        result = sendfile64(out_fd, in_fd, offset, count);
        break;
    }
#endif

    case SYS_pread64: {
        int descriptor = (int)va_arg(arguments, long int);
        void *buffer = va_arg(arguments, void *);
        size_t size = (size_t)va_arg(arguments, unsigned long int);
        off_t offset = (off_t)va_arg(arguments, long int);
        result = (long int)pread64(descriptor, buffer, size, offset);
        break;
    }

    case SYS_readahead: {
        int descriptor = (int)va_arg(arguments, long int);
        off64_t offset = (off64_t)va_arg(arguments, long int);
        size_t size = va_arg(arguments, unsigned long int);
        result = readahead(descriptor, offset, size);
        break;
    }

    case SYS_lseek: {
        int descriptor = (int)va_arg(arguments, long int);
        off_t offset = (off_t)va_arg(arguments, long int);
        int whence = (int)va_arg(arguments, long int);
        result = (long int)lseek(descriptor, offset, whence);
        break;
    }

    case SYS_dup: {
        int descriptor = (int)va_arg(arguments, long int);
        result = (long int)dup(descriptor);
        break;
    }

#ifdef SYS_dup2
    case SYS_dup2: {
        int from = (int)va_arg(arguments, long int);
        int to = (int)va_arg(arguments, long int);
        result = (long int)dup2(from, to);
        break;
    }

#endif
    case SYS_dup3: {
        int from = (int)va_arg(arguments, long int);
        int to = (int)va_arg(arguments, long int);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)dup3(from, to, flags);
        break;
    }

    case SYS_fcntl: {
        int descriptor = (int)va_arg(arguments, long int);
        int command = (int)va_arg(arguments, long int);
        void *argument = va_arg(arguments, void *);
        result = (long int)fcntl(descriptor, command, argument);
        break;
    }

    case SYS_ioctl: {
        int descriptor = (int)va_arg(arguments, long int);
        long request = va_arg(arguments, long int);
        void *argument = va_arg(arguments, void *);
        result =
            __aether_linux_ioctl(descriptor, (unsigned long)request, argument);
        break;
    }

    case SYS_mount: {
        const char *source = va_arg(arguments, const char *);
        const char *target = va_arg(arguments, const char *);
        const char *filesystem = va_arg(arguments, const char *);
        unsigned long flags = va_arg(arguments, unsigned long);
        const void *data = va_arg(arguments, const void *);
        result = (long int)mount(source, target, filesystem, flags, data);
        break;
    }

    case SYS_fsopen: {
        const char *filesystem = va_arg(arguments, const char *);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        result = (long int)fsopen(filesystem, flags);
        break;
    }

    case SYS_fsconfig: {
        int descriptor = (int)va_arg(arguments, long int);
        unsigned int command = (unsigned int)va_arg(arguments, long int);
        const char *key = va_arg(arguments, const char *);
        const void *value = va_arg(arguments, const void *);
        int auxiliary = (int)va_arg(arguments, long int);
        result = (long int)fsconfig(descriptor, command, key, value, auxiliary);
        break;
    }

    case SYS_fsmount: {
        int descriptor = (int)va_arg(arguments, long int);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        unsigned int mount_flags = (unsigned int)va_arg(arguments, long int);
        result = (long int)fsmount(descriptor, flags, mount_flags);
        break;
    }

    case SYS_fspick: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        result = (long int)fspick(directory, path, flags);
        break;
    }

    case SYS_open_tree: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        result = (long int)open_tree(directory, path, flags);
        break;
    }

    case SYS_move_mount: {
        int from_directory = (int)va_arg(arguments, long int);
        const char *from_path = va_arg(arguments, const char *);
        int to_directory = (int)va_arg(arguments, long int);
        const char *to_path = va_arg(arguments, const char *);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        result = (long int)move_mount(from_directory, from_path, to_directory,
                                      to_path, flags);
        break;
    }

    case SYS_umount2: {
        const char *target = va_arg(arguments, const char *);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)umount2(target, flags);
        break;
    }

    case SYS_mount_setattr: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        struct mount_attr *attributes = va_arg(arguments, struct mount_attr *);
        size_t size = (size_t)va_arg(arguments, unsigned long int);
        result =
            (long int)mount_setattr(directory, path, flags, attributes, size);
        break;
    }

    case SYS_fsync: {
        int descriptor = (int)va_arg(arguments, long int);
        result = (long int)fsync(descriptor);
        break;
    }

    case SYS_fdatasync: {
        int descriptor = (int)va_arg(arguments, long int);
        result = (long int)fdatasync(descriptor);
        break;
    }

    case SYS_ftruncate: {
        int descriptor = (int)va_arg(arguments, long int);
        off_t length = (off_t)va_arg(arguments, long int);
        result = (long int)ftruncate(descriptor, length);
        break;
    }

    case SYS_truncate: {
        const char *path = va_arg(arguments, const char *);
        off_t length = (off_t)va_arg(arguments, long int);
        result = (long int)truncate(path, length);
        break;
    }

    case SYS_fallocate: {
        int descriptor = (int)va_arg(arguments, long int);
        int mode = (int)va_arg(arguments, long int);
        off_t offset = (off_t)va_arg(arguments, long int);
        off_t length = (off_t)va_arg(arguments, long int);
        result = (long int)fallocate(descriptor, mode, offset, length);
        break;
    }

    case SYS_splice: {
        int from = (int)va_arg(arguments, long int);
        void *from_offset = va_arg(arguments, void *);
        int to = (int)va_arg(arguments, long int);
        void *to_offset = va_arg(arguments, void *);
        size_t size = (size_t)va_arg(arguments, unsigned long int);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        result =
            (long int)splice(from, from_offset, to, to_offset, size, flags);
        break;
    }

#ifdef SYS_stat
    case SYS_stat: {
        const char *path = va_arg(arguments, const char *);
        void *status = va_arg(arguments, void *);
        result = (long int)stat(path, status);
        break;
    }

#endif
#ifdef SYS_lstat
    case SYS_lstat: {
        const char *path = va_arg(arguments, const char *);
        void *status = va_arg(arguments, void *);
        result = (long int)lstat(path, status);
        break;
    }

#endif
    case SYS_fstat: {
        int descriptor = (int)va_arg(arguments, long int);
        void *status = va_arg(arguments, void *);
        result = (long int)fstat(descriptor, status);
        break;
    }

    case SYS_newfstatat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        void *status = va_arg(arguments, void *);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)fstatat(directory, path, status, flags);
        break;
    }

    case SYS_statfs: {
        const char *path = va_arg(arguments, const char *);
        void *space = va_arg(arguments, void *);
        result = (long int)statfs(path, space);
        break;
    }

    case SYS_fstatfs: {
        int descriptor = (int)va_arg(arguments, long int);
        void *space = va_arg(arguments, void *);
        result = (long int)fstatfs(descriptor, space);
        break;
    }

#ifdef SYS_access
    case SYS_access: {
        const char *path = va_arg(arguments, const char *);
        int mode = (int)va_arg(arguments, long int);
        result = (long int)access(path, mode);
        break;
    }

#endif
    case SYS_faccessat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        int mode = (int)va_arg(arguments, long int);
        result = (long int)faccessat(directory, path, mode, 0);
        break;
    }

    case SYS_faccessat2: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        int mode = (int)va_arg(arguments, long int);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)faccessat(directory, path, mode, flags);
        break;
    }

#ifdef SYS_chmod
    case SYS_chmod: {
        const char *path = va_arg(arguments, const char *);
        mode_t mode = (mode_t)va_arg(arguments, long int);
        result = (long int)chmod(path, mode);
        break;
    }

#endif
    case SYS_fchmod: {
        int descriptor = (int)va_arg(arguments, long int);
        mode_t mode = (mode_t)va_arg(arguments, long int);
        result = (long int)fchmod(descriptor, mode);
        break;
    }

    case SYS_fchmodat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        mode_t mode = (mode_t)va_arg(arguments, long int);
        result = (long int)fchmodat(directory, path, mode, 0);
        break;
    }

#ifdef SYS_chown
    case SYS_chown: {
        const char *path = va_arg(arguments, const char *);
        long owner = va_arg(arguments, long int);
        long group = va_arg(arguments, long int);
        result = (long int)chown(path, owner, group);
        break;
    }

#endif
    case SYS_fchown: {
        int descriptor = (int)va_arg(arguments, long int);
        long owner = va_arg(arguments, long int);
        long group = va_arg(arguments, long int);
        result = (long int)fchown(descriptor, owner, group);
        break;
    }

#ifdef SYS_lchown
    case SYS_lchown: {
        const char *path = va_arg(arguments, const char *);
        long owner = va_arg(arguments, long int);
        long group = va_arg(arguments, long int);
        result = (long int)lchown(path, owner, group);
        break;
    }

#endif
    case SYS_fchownat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        long owner = va_arg(arguments, long int);
        long group = va_arg(arguments, long int);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)fchownat(directory, path, owner, group, flags);
        break;
    }

#ifdef SYS_mkdir
    case SYS_mkdir: {
        const char *path = va_arg(arguments, const char *);
        mode_t mode = (mode_t)va_arg(arguments, long int);
        result = (long int)mkdir(path, mode);
        break;
    }

#endif
    case SYS_mkdirat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        mode_t mode = (mode_t)va_arg(arguments, long int);
        result = (long int)mkdirat(directory, path, mode);
        break;
    }

#ifdef SYS_rmdir
    case SYS_rmdir: {
        const char *path = va_arg(arguments, const char *);
        result = (long int)rmdir(path);
        break;
    }

#endif
#ifdef SYS_unlink
    case SYS_unlink: {
        const char *path = va_arg(arguments, const char *);
        result = (long int)unlink(path);
        break;
    }

#endif
    case SYS_unlinkat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)unlinkat(directory, path, flags);
        break;
    }

#ifdef SYS_rename
    case SYS_rename: {
        const char *from = va_arg(arguments, const char *);
        const char *to = va_arg(arguments, const char *);
        result = (long int)rename(from, to);
        break;
    }

#endif
#ifdef SYS_renameat
    case SYS_renameat: {
        int from_directory = (int)va_arg(arguments, long int);
        const char *from = va_arg(arguments, const char *);
        int to_directory = (int)va_arg(arguments, long int);
        const char *to = va_arg(arguments, const char *);
        result = (long int)renameat(from_directory, from, to_directory, to);
        break;
    }

#endif
#ifdef SYS_link
    case SYS_link: {
        const char *from = va_arg(arguments, const char *);
        const char *to = va_arg(arguments, const char *);
        result = (long int)link(from, to);
        break;
    }

#endif
    case SYS_linkat: {
        int from_directory = (int)va_arg(arguments, long int);
        const char *from = va_arg(arguments, const char *);
        int to_directory = (int)va_arg(arguments, long int);
        const char *to = va_arg(arguments, const char *);
        int flags = (int)va_arg(arguments, long int);
        result =
            (long int)linkat(from_directory, from, to_directory, to, flags);
        break;
    }

#ifdef SYS_symlink
    case SYS_symlink: {
        const char *target = va_arg(arguments, const char *);
        const char *path = va_arg(arguments, const char *);
        result = (long int)symlink(target, path);
        break;
    }

#endif
    case SYS_symlinkat: {
        const char *target = va_arg(arguments, const char *);
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        result = (long int)symlinkat(target, directory, path);
        break;
    }

#ifdef SYS_readlink
    case SYS_readlink: {
        const char *path = va_arg(arguments, const char *);
        void *buffer = va_arg(arguments, void *);
        size_t size = (size_t)va_arg(arguments, unsigned long int);
        result = (long int)readlink(path, buffer, size);
        break;
    }

#endif
    case SYS_readlinkat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        void *buffer = va_arg(arguments, void *);
        size_t size = (size_t)va_arg(arguments, unsigned long int);
        result = (long int)readlinkat(directory, path, buffer, size);
        break;
    }

    case SYS_chdir: {
        const char *path = va_arg(arguments, const char *);
        result = (long int)chdir(path);
        break;
    }

    case SYS_fchdir: {
        int descriptor = (int)va_arg(arguments, long int);
        result = (long int)fchdir(descriptor);
        break;
    }

    case SYS_getcwd: {
        void *buffer = va_arg(arguments, void *);
        size_t size = (size_t)va_arg(arguments, unsigned long int);
        result = (long int)(uintptr_t)getcwd(buffer, size);
        break;
    }

    case SYS_utimensat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        void *times = va_arg(arguments, void *);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)utimensat(directory, path, times, flags);
        break;
    }

    case SYS_mknodat: {
        int directory = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        mode_t mode = (mode_t)va_arg(arguments, long int);
        long device = va_arg(arguments, long int);
        result = (long int)mknodat(directory, path, mode, device);
        break;
    }

    case SYS_readv: {
        int descriptor = (int)va_arg(arguments, long int);
        void *vectors = va_arg(arguments, void *);
        int count = (int)va_arg(arguments, long int);
        result = (long int)readv(descriptor, vectors, count);
        break;
    }

    case SYS_writev: {
        int descriptor = (int)va_arg(arguments, long int);
        void *vectors = va_arg(arguments, void *);
        int count = (int)va_arg(arguments, long int);
        result = (long int)writev(descriptor, vectors, count);
        break;
    }

#ifdef SYS_poll
    case SYS_poll: {
        void *descriptors = va_arg(arguments, void *);
        long count = va_arg(arguments, long int);
        int timeout = (int)va_arg(arguments, long int);
        result = (long int)poll(descriptors, count, timeout);
        break;
    }

#endif
    case SYS_ppoll: {
        struct pollfd *descriptors = va_arg(arguments, void *);
        nfds_t count = va_arg(arguments, unsigned long);
        struct timespec *timeout = va_arg(arguments, void *);
        const void *mask = va_arg(arguments, void *);
        size_t size = va_arg(arguments, unsigned long);
        sigset_t wide = {0};
        if (mask != NULL && size != sizeof(uint64_t)) {
            errno = EINVAL;
            result = -1;
            break;
        }
        if (mask != NULL)
            memcpy(&wide, mask, sizeof(uint64_t));
        result =
            ppoll(descriptors, count, timeout, mask != NULL ? &wide : NULL);
        break;
    }

    case SYS_memfd_create: {
        const char *name = va_arg(arguments, const char *);
        unsigned int flags = (unsigned int)va_arg(arguments, long int);
        result = (long int)memfd_create(name, flags);
        break;
    }

    case SYS_mmap: {
        void *address = va_arg(arguments, void *);
        size_t length = (size_t)va_arg(arguments, unsigned long int);
        int protection = (int)va_arg(arguments, long int);
        int flags = (int)va_arg(arguments, long int);
        int descriptor = (int)va_arg(arguments, long int);
        off_t offset = (off_t)va_arg(arguments, long int);
        result = (long int)(uintptr_t)mmap(address, length, protection, flags,
                                           descriptor, offset);
        break;
    }

    case SYS_munmap: {
        void *address = va_arg(arguments, void *);
        size_t length = (size_t)va_arg(arguments, unsigned long int);
        result = (long int)munmap(address, length);
        break;
    }

    case SYS_mlock:
    case SYS_munlock: {
        const void *address = va_arg(arguments, const void *);
        size_t length = (size_t)va_arg(arguments, unsigned long int);
        result = number == SYS_mlock ? mlock(address, length)
                                     : munlock(address, length);
        break;
    }

    case SYS_mlockall: {
        int flags = (int)va_arg(arguments, long int);
        result = (long int)mlockall(flags);
        break;
    }

    case SYS_munlockall:
        result = (long int)munlockall();
        break;

    case SYS_madvise: {
        void *address = va_arg(arguments, void *);
        size_t length = (size_t)va_arg(arguments, unsigned long int);
        int advice = (int)va_arg(arguments, long int);
        result = (long int)madvise(address, length, advice);
        break;
    }

    case SYS_mincore: {
        void *address = va_arg(arguments, void *);
        size_t length = (size_t)va_arg(arguments, unsigned long int);
        unsigned char *vector = va_arg(arguments, unsigned char *);
        result = (long int)mincore(address, length, vector);
        break;
    }

    case SYS_mprotect: {
        void *address = va_arg(arguments, void *);
        size_t length = (size_t)va_arg(arguments, unsigned long int);
        int protection = (int)va_arg(arguments, long int);
        result = (long int)mprotect(address, length, protection);
        break;
    }

    case SYS_mremap: {
        void *address = va_arg(arguments, void *);
        size_t old_length = (size_t)va_arg(arguments, unsigned long int);
        size_t new_length = (size_t)va_arg(arguments, unsigned long int);
        int flags = (int)va_arg(arguments, long int);
        void *new_address = va_arg(arguments, void *);
        result = (long int)(uintptr_t)mremap(address, old_length, new_length,
                                             flags, new_address);
        break;
    }

    case SYS_clock_gettime: {
        int clock = (int)va_arg(arguments, long int);
        void *now = va_arg(arguments, void *);
        result = (long int)clock_gettime(clock, now);
        break;
    }

    case SYS_clock_nanosleep: {
        int clock = (int)va_arg(arguments, long int);
        int flags = (int)va_arg(arguments, long int);
        void *request = va_arg(arguments, void *);
        void *remaining = va_arg(arguments, void *);
        result = (long int)clock_nanosleep(clock, flags, request, remaining);
        break;
    }

    case SYS_nanosleep: {
        void *request = va_arg(arguments, void *);
        void *remaining = va_arg(arguments, void *);
        result = (long int)nanosleep(request, remaining);
        break;
    }

    case SYS_gettimeofday: {
        void *now = va_arg(arguments, void *);
        void *zone = va_arg(arguments, void *);
        result = (long int)gettimeofday(now, zone);
        break;
    }

    case SYS_setitimer: {
        int which = (int)va_arg(arguments, long int);
        void *setting = va_arg(arguments, void *);
        void *previous = va_arg(arguments, void *);
        result = (long int)setitimer(which, setting, previous);
        break;
    }

    case SYS_getitimer: {
        int which = (int)va_arg(arguments, long int);
        void *standing = va_arg(arguments, void *);
        result = (long int)getitimer(which, standing);
        break;
    }

    case SYS_timer_create: {
        int clock = (int)va_arg(arguments, long int);
        void *event = va_arg(arguments, void *);
        void *number = va_arg(arguments, void *);
        result = (long int)timer_create(clock, event, number);
        break;
    }

    case SYS_timer_settime: {
        timer_t number = (timer_t)(intptr_t)va_arg(arguments, long int);
        int flags = (int)va_arg(arguments, long int);
        void *setting = va_arg(arguments, void *);
        void *previous = va_arg(arguments, void *);
        result = (long int)timer_settime(number, flags, setting, previous);
        break;
    }

    case SYS_timer_delete: {
        timer_t number = (timer_t)(intptr_t)va_arg(arguments, long int);
        result = (long int)timer_delete(number);
        break;
    }

    case SYS_kill: {
        int process = (int)va_arg(arguments, long int);
        int signal = (int)va_arg(arguments, long int);
        result = (long int)kill(process, signal);
        break;
    }

    case SYS_sigaltstack: {
        const stack_t *stack = va_arg(arguments, const stack_t *);
        stack_t *previous = va_arg(arguments, stack_t *);
        result = sigaltstack(stack, previous);
        break;
    }
    case SYS_rt_sigaction: {
        int signal = (int)va_arg(arguments, long int);
        struct kernel_action {
            uintptr_t handler;
            unsigned long flags;
#if AETHER_LINUX_SA_RESTORER
            uintptr_t restorer;
#endif
            uint64_t mask;
        };
        const struct kernel_action *action = va_arg(arguments, void *);
        struct kernel_action *previous = va_arg(arguments, void *);
        size_t size = va_arg(arguments, unsigned long);
        if (size != sizeof(uint64_t)) {
            errno = EINVAL;
            result = -1;
            break;
        }
        struct sigaction wide = {0}, old = {0};
        if (action != NULL) {
            wide.sa_handler = (void (*)(int))action->handler;
            wide.sa_flags = (int)action->flags;
#if AETHER_LINUX_SA_RESTORER
            wide.sa_restorer = (void (*)(void))action->restorer;
#endif
            memcpy(&wide.sa_mask, &action->mask, sizeof(action->mask));
        }
        result = sigaction(signal, action != NULL ? &wide : NULL,
                           previous != NULL ? &old : NULL);
        if (result == 0 && previous != NULL) {
            previous->handler = (uintptr_t)old.sa_handler;
            previous->flags = (unsigned long)(unsigned int)old.sa_flags;
#if AETHER_LINUX_SA_RESTORER
            previous->restorer = (uintptr_t)old.sa_restorer;
#endif
            memcpy(&previous->mask, &old.sa_mask, sizeof(previous->mask));
        }
        break;
    }

    case SYS_rt_sigprocmask: {
        int how = (int)va_arg(arguments, long int);
        void *set = va_arg(arguments, void *);
        void *previous = va_arg(arguments, void *);
        size_t size = va_arg(arguments, unsigned long int);
        if (size != sizeof(uint64_t)) {
            errno = EINVAL;
            result = -1;
            break;
        }
        sigset_t wide = {0}, old;
        if (set != NULL)
            memcpy(&wide, set, size);
        int error = __aether_signal_mask_request(
            how, set != NULL ? &wide : NULL, previous != NULL ? &old : NULL);
        if (error == 0 && previous != NULL)
            memcpy(previous, &old, size);
        result = error == 0 ? 0 : (errno = error, -1);
        break;
    }

    case SYS_rt_sigpending: {
        void *set = va_arg(arguments, void *);
        size_t size = va_arg(arguments, unsigned long int);
        if (size != sizeof(uint64_t)) {
            errno = EINVAL;
            result = -1;
            break;
        }
        sigset_t wide;
        result =
            set != NULL ? (long int)sigpending(&wide) : (errno = EFAULT, -1);
        if (result == 0)
            memcpy(set, &wide, size);
        break;
    }

    case SYS_rt_sigsuspend: {
        void *set = va_arg(arguments, void *);
        result = (long int)sigsuspend(set);
        break;
    }

    case SYS_rt_sigtimedwait: {
        void *set = va_arg(arguments, void *);
        void *information = va_arg(arguments, void *);
        void *timeout = va_arg(arguments, void *);
        result = (long int)sigtimedwait(set, information, timeout);
        break;
    }

#ifdef SYS_pipe
    case SYS_pipe: {
        void *descriptors = va_arg(arguments, void *);
        result = (long int)pipe(descriptors);
        break;
    }

#endif
    case SYS_pipe2: {
        void *descriptors = va_arg(arguments, void *);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)pipe2(descriptors, flags);
        break;
    }

    case SYS_socket: {
        int family = (int)va_arg(arguments, long int);
        int type = (int)va_arg(arguments, long int);
        int protocol = (int)va_arg(arguments, long int);
        result = (long int)socket(family, type, protocol);
        break;
    }

    case SYS_bind: {
        int descriptor = (int)va_arg(arguments, long int);
        void *address = va_arg(arguments, void *);
        unsigned int length = (unsigned int)va_arg(arguments, long int);
        result = (long int)bind(descriptor, address, length);
        break;
    }

    case SYS_connect: {
        int descriptor = (int)va_arg(arguments, long int);
        void *address = va_arg(arguments, void *);
        unsigned int length = (unsigned int)va_arg(arguments, long int);
        result = (long int)connect(descriptor, address, length);
        break;
    }

    case SYS_listen: {
        int descriptor = (int)va_arg(arguments, long int);
        int backlog = (int)va_arg(arguments, long int);
        result = (long int)listen(descriptor, backlog);
        break;
    }

    case SYS_accept: {
        int descriptor = (int)va_arg(arguments, long int);
        void *address = va_arg(arguments, void *);
        void *length = va_arg(arguments, void *);
        result = (long int)accept(descriptor, address, length);
        break;
    }

    case SYS_accept4: {
        int descriptor = (int)va_arg(arguments, long int);
        void *address = va_arg(arguments, void *);
        void *length = va_arg(arguments, void *);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)accept4(descriptor, address, length, flags);
        break;
    }

    case SYS_shutdown: {
        int descriptor = (int)va_arg(arguments, long int);
        int how = (int)va_arg(arguments, long int);
        result = (long int)shutdown(descriptor, how);
        break;
    }

    case SYS_getsockname: {
        int descriptor = (int)va_arg(arguments, long int);
        void *address = va_arg(arguments, void *);
        void *length = va_arg(arguments, void *);
        result = (long int)getsockname(descriptor, address, length);
        break;
    }

    case SYS_getpeername: {
        int descriptor = (int)va_arg(arguments, long int);
        void *address = va_arg(arguments, void *);
        void *length = va_arg(arguments, void *);
        result = (long int)getpeername(descriptor, address, length);
        break;
    }

    case SYS_setsockopt: {
        int descriptor = (int)va_arg(arguments, long int);
        int level = (int)va_arg(arguments, long int);
        int option = (int)va_arg(arguments, long int);
        void *value = va_arg(arguments, void *);
        unsigned int length = (unsigned int)va_arg(arguments, long int);
        result = (long int)setsockopt(descriptor, level, option, value, length);
        break;
    }

    case SYS_getsockopt: {
        int descriptor = (int)va_arg(arguments, long int);
        int level = (int)va_arg(arguments, long int);
        int option = (int)va_arg(arguments, long int);
        void *value = va_arg(arguments, void *);
        void *length = va_arg(arguments, void *);
        result = (long int)getsockopt(descriptor, level, option, value, length);
        break;
    }

    case SYS_socketpair: {
        int family = (int)va_arg(arguments, long int);
        int type = (int)va_arg(arguments, long int);
        int protocol = (int)va_arg(arguments, long int);
        void *descriptors = va_arg(arguments, void *);
        result = (long int)socketpair(family, type, protocol, descriptors);
        break;
    }

    case SYS_sendmsg:
    case SYS_recvmsg: {
        int descriptor = (int)va_arg(arguments, long);
        struct msghdr *message = va_arg(arguments, void *);
        int flags = (int)va_arg(arguments, long);
        result = number == SYS_sendmsg ? sendmsg(descriptor, message, flags)
                                       : recvmsg(descriptor, message, flags);
        break;
    }

    case SYS_sendto:
    case SYS_recvfrom: {
        int descriptor = (int)va_arg(arguments, long);
        void *buffer = va_arg(arguments, void *);
        size_t size = va_arg(arguments, unsigned long);
        int flags = (int)va_arg(arguments, long);
        struct sockaddr *address = va_arg(arguments, void *);
        if (number == SYS_sendto) {
            socklen_t length = (socklen_t)va_arg(arguments, unsigned long);
            result = sendto(descriptor, buffer, size, flags, address, length);
        } else {
            socklen_t *length = va_arg(arguments, void *);
            result = recvfrom(descriptor, buffer, size, flags, address, length);
        }
        break;
    }

    case SYS_getrandom: {
        void *buffer = va_arg(arguments, void *);
        size_t size = va_arg(arguments, unsigned long);
        unsigned int flags = (unsigned int)va_arg(arguments, unsigned long);
        result = getrandom(buffer, size, flags);
        break;
    }

    case SYS_epoll_create1: {
        int flags = (int)va_arg(arguments, long int);
        result = (long int)epoll_create1(flags);
        break;
    }

    case SYS_epoll_ctl: {
        int set = (int)va_arg(arguments, long int);
        int operation = (int)va_arg(arguments, long int);
        int descriptor = (int)va_arg(arguments, long int);
        void *event = va_arg(arguments, void *);
        result = (long int)epoll_ctl(set, operation, descriptor, event);
        break;
    }

#ifdef SYS_epoll_wait
    case SYS_epoll_wait: {
        int set = (int)va_arg(arguments, long int);
        void *events = va_arg(arguments, void *);
        int count = (int)va_arg(arguments, long int);
        int timeout = (int)va_arg(arguments, long int);
        result = (long int)epoll_wait(set, events, count, timeout);
        break;
    }

#endif
    case SYS_epoll_pwait:
    case SYS_epoll_pwait2: {
        int set = (int)va_arg(arguments, long);
        struct epoll_event *events = va_arg(arguments, void *);
        int count = (int)va_arg(arguments, long);
        long timeout = va_arg(arguments, long);
        const void *mask = va_arg(arguments, void *);
        size_t size = va_arg(arguments, unsigned long);
        sigset_t wide = {0};
        if (mask != NULL && size != sizeof(uint64_t)) {
            errno = EINVAL;
            result = -1;
            break;
        }
        if (mask != NULL)
            memcpy(&wide, mask, sizeof(uint64_t));
        result = number == SYS_epoll_pwait
                     ? epoll_pwait(set, events, count, (int)timeout,
                                   mask != NULL ? &wide : NULL)
                     : epoll_pwait2(set, events, count,
                                    (const struct timespec *)timeout,
                                    mask != NULL ? &wide : NULL);
        break;
    }

    case SYS_eventfd2: {
        unsigned int count = (unsigned int)va_arg(arguments, long int);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)eventfd(count, flags);
        break;
    }

    case SYS_timerfd_create: {
        int clock = (int)va_arg(arguments, long int);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)timerfd_create(clock, flags);
        break;
    }

    case SYS_timerfd_settime: {
        int descriptor = (int)va_arg(arguments, long int);
        int flags = (int)va_arg(arguments, long int);
        void *setting = va_arg(arguments, void *);
        void *previous = va_arg(arguments, void *);
        result =
            (long int)timerfd_settime(descriptor, flags, setting, previous);
        break;
    }

    case SYS_signalfd4: {
        int descriptor = (int)va_arg(arguments, long int);
        void *set = va_arg(arguments, void *);
        int flags = (int)va_arg(arguments, long int);
        result = (long int)signalfd(descriptor, set, flags);
        break;
    }

    case SYS_inotify_init1: {
        int flags = (int)va_arg(arguments, long int);
        result = (long int)inotify_init1(flags);
        break;
    }

    case SYS_inotify_add_watch: {
        int descriptor = (int)va_arg(arguments, long int);
        const char *path = va_arg(arguments, const char *);
        unsigned int mask = (unsigned int)va_arg(arguments, long int);
        result = (long int)inotify_add_watch(descriptor, path, mask);
        break;
    }

    case SYS_inotify_rm_watch: {
        int descriptor = (int)va_arg(arguments, long int);
        int watch = (int)va_arg(arguments, long int);
        result = (long int)inotify_rm_watch(descriptor, watch);
        break;
    }

    default:
        /* A number this system does not have, or one the port does not answer.
           The kernel's set is larger than this one by design. */
        result = __aether_linux_machine_syscall(number, &arguments);
        break;
    }
#else
    /* The table is the RV64 Linux ABI's numbering, and a 32-bit ABI numbers the
     * wide calls differently, so a caller here is told the call is not one. */
    (void)number;
    result = __aether_finish(ENOSYS);
#endif

    va_end(arguments);
    return result;
}

/* Instructions bypassing libc arrive here through the registered gate. The
 * result is Linux's negative errno, while libc's public syscall uses errno.
 * The caller's errno belongs to the caller and must survive a raw instruction.
 */
long int __aether_linux_raw(long int number, unsigned long a1, unsigned long a2,
                            unsigned long a3, unsigned long a4,
                            unsigned long a5,
                            unsigned long a6) attribute_hidden;
long int __aether_linux_raw(long int number, unsigned long a1, unsigned long a2,
                            unsigned long a3, unsigned long a4,
                            unsigned long a5, unsigned long a6) {
    int saved_errno = errno;
    long int result = syscall(number, a1, a2, a3, a4, a5, a6);
    if (result == -1)
        result = -errno;
    __set_errno(saved_errno);
    return result;
}
