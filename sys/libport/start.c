#include "port.h"
#include <aether/format.h>
#include <pwd.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/times.h>

int errno;
char **environ;
pid_t port_parent, port_pid, port_group;

int port_error(int error) {
    errno = error;
    return -1;
}
int port_status(int status) {
    switch (status) {
    case AETHER_OK:
        return 0;
    case AETHER_NOT_FOUND:
        return port_error(ENOENT);
    case AETHER_NO_MEMORY:
        return port_error(ENOMEM);
    case AETHER_DENIED:
        return port_error(EACCES);
    case AETHER_EXISTS:
        return port_error(EEXIST);
    case AETHER_INVALID:
        return port_error(EINVAL);
    case AETHER_BUSY:
        return port_error(EAGAIN);
    case AETHER_CYCLE:
        return port_error(ELOOP);
    case AETHER_WRONG_TYPE:
        return port_error(ENOTDIR);
    case AETHER_INTERRUPTED:
        return port_error(EINTR);
    case AETHER_LIMIT:
        return port_error(EOVERFLOW);
    case AETHER_NO_SPACE:
        return port_error(ENOSPC);
    case AETHER_NOT_SUPPORTED:
        return port_error(ENOTSUP);
    default:
        return port_error(EIO);
    }
}

char *strerror(int error) {
    switch (error) {
    case 0:
        return "Success";
    case ENOENT:
        return "No such file or directory";
    case ECHILD:
        return "No child processes";
    case EACCES:
        return "Permission denied";
    case EEXIST:
        return "File exists";
    case EINVAL:
        return "Invalid argument";
    case ENOEXEC:
        return "Exec format error";
    case ENOTDIR:
        return "Not a directory";
    case EISDIR:
        return "Is a directory";
    case EBADF:
        return "Bad file descriptor";
    case ENOMEM:
        return "Out of memory";
    case EINTR:
        return "Interrupted";
    case EAGAIN:
        return "Try again";
    case EROFS:
        return "Read-only file system";
    case EPIPE:
        return "Broken pipe";
    case ENOSYS:
    case ENOTSUP:
        return "Operation not supported";
    default:
        return "I/O error";
    }
}

char *strsignal(int number) {
    static char text[sizeof("Signal -2147483648")];
    usnprintf(text, sizeof(text), "Signal %d", number);
    return text;
}

uid_t getuid(void) { return 0; }
gid_t getgid(void) { return 0; }
uid_t geteuid(void) { return getuid(); }
gid_t getegid(void) { return getgid(); }
int setuid(uid_t uid) { return uid == getuid() ? 0 : port_error(EPERM); }
int setgid(gid_t gid) { return gid == getgid() ? 0 : port_error(EPERM); }
int getgroups(int size, gid_t *groups) {
    if (size < 0)
        return port_error(EINVAL);
    if (size)
        groups[0] = getgid();
    return 1;
}
int gethostname(char *name, size_t size) {
    if (size < sizeof(AETHER_HOSTNAME))
        return port_error(ENAMETOOLONG);
    memcpy(name, AETHER_HOSTNAME, sizeof(AETHER_HOSTNAME));
    return 0;
}
struct passwd *getpwuid(uid_t id) {
    static struct passwd root = {.pw_name = "root",
                                 .pw_dir = "/",
                                 .pw_shell = "/bin/sh",
                                 .pw_passwd = "*",
                                 .pw_gecos = ""};
    return id == 0 ? &root : NULL;
}
struct passwd *getpwnam(const char *name) {
    return !strcmp(name, "root") ? getpwuid(0) : NULL;
}

long sysconf(int key) {
    switch (key) {
    case _SC_CLK_TCK:
        return CLOCKS_PER_SEC;
    case _SC_PAGESIZE:
        return AETHER_PAGE_SIZE;
    case _SC_OPEN_MAX:
        /* No fixed process descriptor limit. Leave errno untouched. */
        return -1;
    default:
        return port_error(EINVAL);
    }
}
/* Aether accounts CPU residency without splitting user and kernel time.
 * Include the current time slice. Charge a child after wait has reaped it. */
static int runtime(uint64_t *ns) {
    struct aether_thread_info info;
    int result = aether_thread_info(AETHER_CURRENT_THREAD, &info);
    if (!result)
        *ns = info.runtime_ns;
    return port_status(result);
}

clock_t clock(void) {
    uint64_t ns;
    return runtime(&ns) ? (clock_t)-1 : (clock_t)(ns / 1000);
}

clock_t times(struct tms *t) {
    clock_t self = clock();
    if (self == (clock_t)-1)
        return self;
    if (t)
        *t = (struct tms){.tms_utime = self,
                          .tms_cutime = (clock_t)(port_reaped_ns / 1000)};
    return (clock_t)(aether_clock(AETHER_CLOCK_MONOTONIC) / 1000);
}

int getrusage(int who, struct rusage *out) {
    if (!out)
        return port_error(EFAULT);
    uint64_t ns = port_reaped_ns;
    if (who == RUSAGE_SELF) {
        if (runtime(&ns))
            return -1;
    } else if (who != RUSAGE_CHILDREN)
        return port_error(EINVAL);
    *out = (struct rusage){.ru_utime = {(time_t)(ns / 1000000000),
                                        (suseconds_t)(ns % 1000000000 / 1000)}};
    return 0;
}

int clock_gettime(int clock, struct timespec *ts) {
    if (!ts)
        return port_error(EFAULT);
    if (clock == CLOCK_PROCESS_CPUTIME_ID || clock == CLOCK_THREAD_CPUTIME_ID) {
        uint64_t ns;
        if (runtime(&ns))
            return -1;
        *ts = (struct timespec){(time_t)(ns / 1000000000),
                                (long)(ns % 1000000000)};
        return 0;
    }
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC)
        return port_error(EINVAL);
    int64_t ns = aether_clock(clock == CLOCK_REALTIME ? AETHER_CLOCK_REALTIME
                                                      : AETHER_CLOCK_MONOTONIC);
    if (ns < 0)
        return port_status((int)ns);
    *ts = (struct timespec){ns / 1000000000, (long)(ns % 1000000000)};
    return 0;
}
time_t time(time_t *out) {
    struct timespec value;
    if (clock_gettime(CLOCK_REALTIME, &value))
        return -1;
    time_t now = value.tv_sec;
    if (out)
        *out = now;
    return now;
}
int gettimeofday(struct timeval *tv, void *zone) {
    (void)zone;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts))
        return -1;
    *tv = (struct timeval){ts.tv_sec, ts.tv_nsec / 1000};
    return 0;
}
int nanosleep(const struct timespec *delay, struct timespec *left) {
    if (!delay)
        return port_error(EFAULT);
    if (delay->tv_sec < 0 || delay->tv_nsec < 0 || delay->tv_nsec >= 1000000000)
        return port_error(EINVAL);
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    if ((uint64_t)delay->tv_sec >
        (UINT64_MAX - 1 - now - delay->tv_nsec) / 1000000000)
        return port_error(EOVERFLOW);
    uint64_t deadline =
        now + (uint64_t)delay->tv_sec * UINT64_C(1000000000) + delay->tv_nsec;
    while (now < deadline) {
        int status = aether_wait_queues(NULL, 0, port_deadline(deadline));
        now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (port_timer_check())
            status = AETHER_INTERRUPTED;
        if (status && status != AETHER_TIMED_OUT) {
            if (left) {
                uint64_t remaining = now < deadline ? deadline - now : 0;
                *left = (struct timespec){(time_t)(remaining / 1000000000),
                                          (long)(remaining % 1000000000)};
            }
            return port_status(status);
        }
    }
    return 0;
}
unsigned sleep(unsigned seconds) {
    struct timespec ts = {seconds, 0};
    return nanosleep(&ts, &ts) ? (unsigned)ts.tv_sec + (ts.tv_nsec != 0) : 0;
}
int usleep(unsigned us) {
    return nanosleep(
        &(struct timespec){us / 1000000, (long)(us % 1000000) * 1000}, NULL);
}

int vasprintf(char **out, const char *format, va_list ap) {
    int length = uvsnprintf(NULL, 0, format, ap);
    if (length < 0)
        return port_error(EINVAL);
    *out = malloc((size_t)length + 1);
    if (!*out)
        return port_error(ENOMEM);
    return uvsnprintf(*out, (size_t)length + 1, format, ap);
}
int asprintf(char **out, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int result = vasprintf(out, format, ap);
    va_end(ap);
    return result;
}

_Noreturn void _exit(int code) {
    port_close_all();
    aether_program_exit(code);
}
_Noreturn void abort(void) { _exit(134); }

int port_start(const struct aether_bootstrap *boot,
               int (*entry)(int, char **, char **)) {
    if (boot->version != AETHER_BOOT_VERSION || boot->devices || boot->ddi ||
        !boot->endpoint || !boot->argument_count)
        return AETHER_INVALID;
    struct aether_program_info info;
    if (aether_program_info(boot->self, &info))
        return AETHER_FAULT;
    port_pid = port_group = (pid_t)info.identifier;
    port_parent = 1;
    environ = (void *)(uintptr_t)boot->envp;
    if (port_io_init(boot))
        return AETHER_INVALID;
    exit(entry((int)boot->argument_count, (char **)(uintptr_t)boot->argv,
               environ));
}

struct exit_hook {
    void (*callback)(void);
    struct exit_hook *next;
};
static struct exit_hook *hooks;

int atexit(void (*callback)(void)) {
    struct exit_hook *hook = malloc(sizeof(*hook));
    if (!hook)
        return port_error(ENOMEM);
    *hook = (struct exit_hook){callback, hooks};
    hooks = hook;
    return 0;
}

_Noreturn void exit(int status) {
    while (hooks) {
        struct exit_hook *hook = hooks;
        hooks = hook->next;
        void (*callback)(void) = hook->callback;
        free(hook);
        callback();
    }
    (void)fflush(NULL);
    _exit(status);
}
