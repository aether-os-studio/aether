#include "port.h"
#include <limits.h>
#include <aether/lock.h>
#include <aether/exec.h>
#include <aether/config.h>
#include <aether/format.h>
#include <pwd.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/times.h>

char **environ;
char *program_invocation_short_name;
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
    case AETHER_BAD_HANDLE:
        return port_error(EBADF);
    case AETHER_CLOSED:
        return port_error(EPIPE);
    case AETHER_TIMED_OUT:
        return port_error(ETIMEDOUT);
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

static struct aether_identity identity(void) {
    struct aether_program_info info;
    if (aether_program_info(AETHER_CURRENT_THREAD, &info))
        return (struct aether_identity){AETHER_ID_UNCHANGED,
                                        AETHER_ID_UNCHANGED};
    return info.identity;
}

uid_t getuid(void) { return identity().uid; }
gid_t getgid(void) { return identity().gid; }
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
struct account_record {
    struct passwd entry;
    char *line;
};

static int read_account(uid_t id, const char *name,
                        struct account_record *record) {
    FILE *file = fopen("/etc/passwd", "r");
    if (!file)
        return errno == ENOENT ? 0 : errno;
    char *line = NULL;
    size_t capacity = 0;
    ssize_t length;
    while ((length = getline(&line, &capacity, file)) >= 0) {
        if (length && line[length - 1] == '\n')
            line[length - 1] = 0;
        char *rest = line;
        char *fields[7];
        for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); ++i)
            fields[i] = strsep(&rest, ":");
        uint64_t uid, gid;
        if (!fields[6] || !*fields[0] || rest || !udecimal(fields[2], &uid) ||
            !udecimal(fields[3], &gid) || uid >= AETHER_ID_UNCHANGED ||
            gid >= AETHER_ID_UNCHANGED ||
            (name ? strcmp(fields[0], name) != 0 : uid != id))
            continue;
        record->entry = (struct passwd){.pw_name = fields[0],
                                        .pw_passwd = fields[1],
                                        .pw_uid = (uid_t)uid,
                                        .pw_gid = (gid_t)gid,
                                        .pw_gecos = fields[4],
                                        .pw_dir = fields[5],
                                        .pw_shell = fields[6]};
        record->line = line;
        fclose(file);
        return 0;
    }
    int error = feof(file) ? 0 : errno;
    fclose(file);
    free(line);
    return error;
}

static struct passwd *account(uid_t uid, const char *name) {
    static struct account_record record;
    struct account_record next = {0};
    int error = read_account(uid, name, &next);
    free(record.line);
    record = next;
    if (error)
        errno = error;
    return record.line ? &record.entry : NULL;
}

struct passwd *getpwuid(uid_t id) { return account(id, NULL); }
struct passwd *getpwnam(const char *name) { return account(0, name); }

static int copy_passwd(const struct passwd *source, struct passwd *result,
                       char *buffer, size_t size, struct passwd **out) {
    *out = NULL;
    if (!source)
        return 0;
    *result = *source;
    char **fields[] = {&result->pw_name, &result->pw_passwd, &result->pw_gecos,
                       &result->pw_dir, &result->pw_shell};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        size_t length = strlen(*fields[i]) + 1;
        if (length > size)
            return ERANGE;
        *fields[i] = memcpy(buffer, *fields[i], length);
        buffer += length;
        size -= length;
    }
    *out = result;
    return 0;
}
static int account_r(uid_t uid, const char *name, struct passwd *result,
                     char *buffer, size_t size, struct passwd **out) {
    struct account_record record = {0};
    *out = NULL;
    int status = read_account(uid, name, &record);
    if (!status && record.line)
        status = copy_passwd(&record.entry, result, buffer, size, out);
    free(record.line);
    return status;
}

int getpwuid_r(uid_t id, struct passwd *result, char *buffer, size_t size,
               struct passwd **out) {
    return account_r(id, NULL, result, buffer, size, out);
}

int getpwnam_r(const char *name, struct passwd *result, char *buffer,
               size_t size, struct passwd **out) {
    return account_r(0, name, result, buffer, size, out);
}

long sysconf(int key) {
    switch (key) {
    case _SC_CLK_TCK:
        return CLOCKS_PER_SEC;
    case _SC_PAGESIZE:
        return AETHER_PAGE_SIZE;
    case _SC_NPROCESSORS_ONLN:
    case _SC_PHYS_PAGES:
    case _SC_AVPHYS_PAGES:
    case _SC_NPROCESSORS_CONF: {
        struct aether_kernel_info info;
        if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
            sizeof(info))
            return port_error(EIO);
        if (key == _SC_PHYS_PAGES || key == _SC_AVPHYS_PAGES) {
            uint64_t pages =
                key == _SC_PHYS_PAGES ? info.total_pages : info.available_pages;
            return pages > LONG_MAX ? port_error(EOVERFLOW) : (long)pages;
        }
        return key == _SC_NPROCESSORS_ONLN ? info.online_cpu_count
                                           : info.cpu_count;
    }
    case _SC_OPEN_MAX:
        /* No fixed process descriptor limit. Leave errno untouched. */
        return -1;
    case _SC_GETPW_R_SIZE_MAX:
    case _SC_GETGR_R_SIZE_MAX:
        return 1024;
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

int getrlimit(int resource, struct rlimit *out) {
    if (!out)
        return port_error(EFAULT);
    if (resource != RLIMIT_NOFILE)
        return port_error(EINVAL);
    *out = (struct rlimit){RLIM_INFINITY, RLIM_INFINITY};
    return 0;
}

int setrlimit(int resource, const struct rlimit *limit) {
    if (!limit)
        return port_error(EFAULT);
    if (resource != RLIMIT_NOFILE)
        return port_error(EINVAL);
    if (limit->rlim_cur > limit->rlim_max)
        return port_error(EINVAL);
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
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC &&
        clock != CLOCK_MONOTONIC_RAW && clock != CLOCK_MONOTONIC_COARSE)
        return port_error(EINVAL);
    int64_t ns = aether_clock(clock == CLOCK_REALTIME ? AETHER_CLOCK_REALTIME
                                                      : AETHER_CLOCK_MONOTONIC);
    if (ns < 0)
        return port_status((int)ns);
    *ts = (struct timespec){ns / 1000000000, (long)(ns % 1000000000)};
    return 0;
}

int timespec_get(struct timespec *ts, int base) {
    if (base != TIME_UTC || clock_gettime(CLOCK_REALTIME, ts))
        return 0;
    return base;
}

pid_t setsid(void) { return getpid(); }
int nice(int increment) { return increment; }
int posix_openpt(int flags) { return open("/dev/ptmx", flags); }
int grantpt(int fd) { return fd >= 0 ? 0 : port_error(EBADF); }
int unlockpt(int fd) { return fd >= 0 ? 0 : port_error(EBADF); }
int memfd_create(const char *name, unsigned int flags) {
    (void)name;
    (void)flags;
    return port_error(ENOTSUP);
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

int vsnprintf(char *output, size_t size, const char *format, va_list args) {
    return uvsnprintf(output, size, format, args);
}

int snprintf(char *output, size_t size, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int result = uvsnprintf(output, size, format, args);
    va_end(args);
    return result;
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

_Noreturn void port_assert_fail(const char *file, int line,
                                const char *expression) {
    char message[AETHER_LOG_LIMIT];
    int n = usnprintf(message, sizeof(message), "%s:%d: assertion failed: %s",
                      file, line, expression);
    if (n > 0)
        (void)aether_log_print(
            AETHER_LOG_ERROR, message,
            (size_t)n < sizeof(message) ? (size_t)n : sizeof(message) - 1);
    abort();
}

struct exit_hook {
    void (*plain)(void);
    void (*destroy)(void *);
    void *argument, *module;
    struct exit_hook *next;
};
static struct ulock hook_lock = ULOCK_INITIALIZER;
static struct exit_hook *hooks;

static int add_hook(struct exit_hook value) {
    struct exit_hook *hook = malloc(sizeof(*hook));
    if (!hook)
        return port_error(ENOMEM);
    ulock_lock(&hook_lock);
    value.next = hooks;
    *hook = value;
    hooks = hook;
    ulock_unlock(&hook_lock);
    return 0;
}

int atexit(void (*callback)(void)) {
    return add_hook((struct exit_hook){.plain = callback});
}

int __cxa_atexit(void (*destroy)(void *), void *arg, void *module) {
    return add_hook((struct exit_hook){
        .destroy = destroy, .argument = arg, .module = module});
}

void __cxa_finalize(void *module) {
    for (;;) {
        ulock_lock(&hook_lock);
        struct exit_hook **link = &hooks;
        while (*link && module && (*link)->module != module)
            link = &(*link)->next;
        struct exit_hook *item = *link;
        if (item)
            *link = item->next;
        ulock_unlock(&hook_lock);
        if (!item)
            break;
        if (item->plain)
            item->plain();
        else
            item->destroy(item->argument);
        free(item);
    }
}

typedef void (*initializer)(void);

static void finish_module(void *arg) {
    const struct aether_module *m = arg;
    const initializer *callbacks = (void *)m->fini_array;
    for (size_t i = m->fini_count; i; --i)
        callbacks[i - 1]();
    if (m->fini)
        ((initializer)m->fini)();
}

static void start_modules(const struct aether_bootstrap *boot) {
    const uintptr_t *aux = (const void *)(uintptr_t)boot->auxv;
    for (; aux && *aux; aux += 2) {
        if (*aux != AETHER_AT_MODULES || !aux[1])
            continue;
        const struct aether_modules *modules = (void *)aux[1];
        for (size_t i = 0; i < modules->count; ++i) {
            const struct aether_module *m = &modules->entries[i];
            if ((m->fini || m->fini_count) &&
                __cxa_atexit(finish_module, (void *)m, NULL))
                abort();
            if (m->init)
                ((initializer)m->init)();
            const initializer *callbacks = (void *)m->init_array;
            for (size_t j = 0; j < m->init_count; ++j)
                callbacks[j]();
        }
    }
}

_Noreturn void exit(int status) {
    port_thread_cleanup();
    __cxa_finalize(NULL);
    (void)fflush(NULL);
    _exit(status);
}

static int process_info(const struct aether_bootstrap *boot) {
    struct aether_program_info info;
    if (aether_program_info(boot->self, &info))
        return AETHER_FAULT;
    port_pid = port_group = (pid_t)info.identifier;
    port_parent = 1;
    char *name = (*(char **)(uintptr_t)boot->argv);
    char *last = strrchr(name, '/');
    program_invocation_short_name = last ? last + 1 : name;
    environ = (void *)(uintptr_t)boot->envp;
    return AETHER_OK;
}

/* A native executable may load a ported library after startup. Its runtime
 * owns the inherited capabilities and TLS. Create a separate descriptor
 * table for the adapter without consuming the startup record twice. */
static bool attached;

__attribute__((constructor)) static void attach_runtime(void) {
    if (port_pid)
        return;
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot || !boot->argument_count || process_info(boot))
        return;
    struct aether_bootstrap local = *boot;
    local.startup = AETHER_INVALID_HANDLE;
    if (port_io_init(&local))
        port_close_all();
    else
        attached = true;
}

__attribute__((destructor)) static void detach_runtime(void) {
    if (attached)
        port_close_all();
}

int port_start(const struct aether_bootstrap *boot,
               int (*entry)(int, char **, char **)) {
    if (port_thread_init(boot))
        return AETHER_FAULT;
    if (boot->version != AETHER_BOOT_VERSION || boot->devices || boot->ddi ||
        !boot->endpoint || !boot->argument_count)
        return AETHER_INVALID;
    if (process_info(boot))
        return AETHER_FAULT;
    if (port_io_init(boot))
        return AETHER_INVALID;
    start_modules(boot);
    exit(entry((int)boot->argument_count, (char **)(uintptr_t)boot->argv,
               environ));
}

int clock_getres(clockid_t clock, struct timespec *res) {
    struct timespec now;
    if (clock_gettime(clock, &now))
        return -1;
    if (res)
        *res = (struct timespec){.tv_nsec = 1};
    return 0;
}

int getpagesize(void) { return AETHER_PAGE_SIZE; }
