#include "aether-c.h"
#include <aether/net.h>

#include <aether/exec.h>
#include <aether/info.h>
#include <aether/lock.h>
#include <aether/library.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <errno.h>
#include <cpuid.h>
#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

static struct aether_c_thread initial_thread;
static bool has_fsgsbase;
static const struct aether_modules *modules;
uintptr_t __stack_chk_guard;

void *aether_c_startup_library(void) {
    static unsigned char startup_library;
    return &startup_library;
}

char *setlocale(int category, const char *name) {
    if (category < LC_CTYPE || category > LC_ALL)
        return NULL;
    if (name && *name && strcmp(name, "C") && strcmp(name, "POSIX") &&
        strcmp(name, "C.UTF-8"))
        return NULL;
    return "C.UTF-8";
}

char *strerror(int error) {
    static const char *const messages[] = {
#define E(number, message) [number] = message,
#include "__strerror.h"
#undef E
    };
    if ((unsigned)error < sizeof(messages) / sizeof(messages[0]) &&
        messages[error])
        return (char *)messages[error];
    return "Unknown error";
}

extern int __secs_to_tm(long long, struct tm *);

struct tm *aether_c_utc(int64_t seconds, struct tm *result) {
    if (__secs_to_tm(seconds, result) < 0) {
        errno = EOVERFLOW;
        return NULL;
    }
    result->tm_isdst = 0;
    result->__tm_gmtoff = 0;
    result->__tm_zone = "UTC";
    return result;
}

const char *__tm_to_tzname(const struct tm *value) {
    return value->__tm_zone ? value->__tm_zone : "";
}

struct tm *gmtime(const time_t *clock) {
    static _Thread_local struct tm result;
    return aether_c_utc(*clock, &result);
}

struct tm *localtime(const time_t *clock) { return gmtime(clock); }

extern char *__asctime_r(const struct tm *, char *);

char *ctime(const time_t *clock) {
    struct tm value;
    static _Thread_local char text[26]; // ISO C asctime representation.
    return aether_c_utc(*clock, &value) ? __asctime_r(&value, text) : NULL;
}

size_t wcsftime(wchar_t *restrict result, size_t length,
                const wchar_t *restrict format,
                const struct tm *restrict value) {
    if (!length || length > SIZE_MAX / MB_CUR_MAX)
        return 0;
    size_t format_size = wcstombs(NULL, format, 0);
    if (format_size == (size_t)-1)
        return 0;
    char *narrow_format = malloc(format_size + 1);
    char *text = malloc(length * MB_CUR_MAX);
    size_t written = 0;
    if (narrow_format && text &&
        wcstombs(narrow_format, format, format_size + 1) != (size_t)-1 &&
        strftime(text, length * MB_CUR_MAX, narrow_format, value)) {
        size_t characters = mbstowcs(result, text, length);
        if (characters < length)
            written = characters;
    }
    free(text);
    free(narrow_format);
    return written;
}

size_t __ctype_get_mb_cur_max(void) { return 4; }

time_t time(time_t *result) {
    int64_t nanos = aether_clock(AETHER_CLOCK_REALTIME);
    time_t seconds = nanos < 0 ? -1 : nanos / INT64_C(1000000000);
    if (result)
        *result = seconds;
    return seconds;
}

int aether_c_thread_enter(struct aether_c_thread *state) {
    return aether_thread_set_tls((uintptr_t)state);
}

static struct aether_c_thread *current_thread(void) {
    uintptr_t pointer;
    if (has_fsgsbase)
        __asm__ volatile("rdfsbase %0" : "=r"(pointer));
    else
        pointer = aether_thread_pointer(AETHER_THREAD_READ_TLS, 0);
    struct aether_c_thread *thread = (void *)pointer;
    return thread ? thread : &initial_thread;
}

int aether_c_thread_stack(uintptr_t *base, size_t *size) {
    struct aether_c_thread *state = current_thread();
    if (!state->stack_size)
        return AETHER_NOT_FOUND;
    *base = state->stack_base;
    *size = state->stack_size;
    return AETHER_OK;
}

int *__errno_location(void) { return &current_thread()->error; }

__attribute__((alias("__errno_location"), visibility("hidden"))) int *
___errno_location(void);

struct emulated_tls {
    size_t size, alignment;
    void *reserved;
    const void *initial;
};

struct aether_c_local {
    struct aether_c_local *next;
    const struct emulated_tls *variable;
    void *data;
};

struct aether_c_thread_destructor {
    struct aether_c_thread_destructor *next;
    void (*function)(void *);
    void *argument;
    struct aether_library *owner;
};

void *__emutls_get_address(const struct emulated_tls *variable) {
    struct aether_c_thread *thread = current_thread();
    for (struct aether_c_local *item = thread->locals; item;
         item = item->next) {
        if (item->variable == variable)
            return item->data;
    }
    struct aether_c_local *item = malloc(sizeof(*item));
    void *data = umemalign(variable->alignment, variable->size);
    if (!item || !data) {
        static const char message[] = "C runtime thread allocation failed";
        (void)aether_log_stream(AETHER_LOG_ERROR, message, sizeof(message) - 1);
        abort();
    }
    if (variable->initial)
        memcpy(data, variable->initial, variable->size);
    else
        memset(data, 0, variable->size);
    *item = (struct aether_c_local){thread->locals, variable, data};
    thread->locals = item;
    return data;
}

int __cxa_thread_atexit(void (*function)(void *), void *argument,
                        void *module) {
    (void)module;
    struct aether_c_thread_destructor *item = malloc(sizeof(*item));
    if (!item)
        return -1;
    struct aether_c_thread *thread = current_thread();
    *item = (struct aether_c_thread_destructor){
        thread->destructors, function, argument,
        aether_c_library_pin((const void *)function)};
    thread->destructors = item;
    return 0;
}

void aether_c_thread_leave(void) {
    struct aether_c_thread *thread = current_thread();
    while (thread->destructors) {
        struct aether_c_thread_destructor *item = thread->destructors;
        thread->destructors = item->next;
        item->function(item->argument);
        if (item->owner)
            aether_c_library_close(item->owner);
        free(item);
    }
    while (thread->locals) {
        struct aether_c_local *item = thread->locals;
        thread->locals = item->next;
        ufree(item->data);
        free(item);
    }
    aether_thread_set_tls(0);
}

int aether_c_error(int status) {
    switch (status) {
    case AETHER_OK:
        return 0;
    case AETHER_INVALID:
        errno = EINVAL;
        break;
    case AETHER_NO_MEMORY:
        errno = ENOMEM;
        break;
    case AETHER_BAD_HANDLE:
        errno = EBADF;
        break;
    case AETHER_DENIED:
        errno = EACCES;
        break;
    case AETHER_WRONG_TYPE:
        errno = ENOTDIR;
        break;
    case AETHER_NOT_FOUND:
        errno = ENOENT;
        break;
    case AETHER_EXISTS:
        errno = EEXIST;
        break;
    case AETHER_BUSY:
        errno = EAGAIN;
        break;
    case AETHER_CLOSED:
        errno = EPIPE;
        break;
    case AETHER_LIMIT:
        errno = EOVERFLOW;
        break;
    case AETHER_FAULT:
        errno = EFAULT;
        break;
    case AETHER_CYCLE:
        errno = ELOOP;
        break;
    case AETHER_NOT_SUPPORTED:
        errno = ENOTSUP;
        break;
    case AETHER_TIMED_OUT:
        errno = ETIMEDOUT;
        break;
    case AETHER_INTERRUPTED:
        errno = EINTR;
        break;
    case AETHER_NO_SPACE:
        errno = ENOSPC;
        break;
    case AETHER_NET_ADDRESS_IN_USE:
        errno = EADDRINUSE;
        break;
    case AETHER_NET_CONNECTION_REFUSED:
        errno = ECONNREFUSED;
        break;
    case AETHER_NET_NOT_CONNECTED:
        errno = ENOTCONN;
        break;
    case AETHER_NET_ALREADY_CONNECTED:
        errno = EISCONN;
        break;
    case AETHER_NET_CONNECTION_RESET:
        errno = ECONNRESET;
        break;
    case AETHER_NET_NETWORK_UNREACHABLE:
        errno = ENETUNREACH;
        break;
    case AETHER_NET_MESSAGE_SIZE:
        errno = EMSGSIZE;
        break;
    default:
        errno = EIO;
        break;
    }
    return -1;
}

static void *check_allocation(void *pointer) {
    if (!pointer)
        errno = ENOMEM;
    return pointer;
}

void *malloc(size_t size) { return check_allocation(umalloc(size)); }

void *calloc(size_t count, size_t size) {
    return check_allocation(ucalloc(count, size));
}

void *realloc(void *pointer, size_t size) {
    if (pointer && size == 0) {
        ufree(pointer);
        return NULL;
    }
    return check_allocation(urealloc(pointer, size));
}

void free(void *pointer) { ufree(pointer); }

void *aligned_alloc(size_t alignment, size_t size) {
    if (alignment == 0 || (alignment & (alignment - 1)) || size % alignment) {
        errno = EINVAL;
        return NULL;
    }
    return check_allocation(umemalign(alignment, size));
}

char *getenv(const char *name) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot || !*name || strchr(name, '='))
        return NULL;
    size_t length = strlen(name);
    char *const *entry = (void *)(uintptr_t)boot->envp;
    for (uint32_t i = 0; i < boot->environment_count; ++i) {
        if (strncmp(entry[i], name, length) == 0 && entry[i][length] == '=')
            return entry[i] + length + 1;
    }
    return NULL;
}

struct exit_callback {
    struct exit_callback *next;
    union {
        void (*plain)(void);
        void (*cxx)(void *);
    } function;
    void *argument, *module;
    bool takes_argument;
};

static struct ulock exit_lock = ULOCK_INITIALIZER;
static struct exit_callback *exit_callbacks;

static int register_exit(struct exit_callback value) {
    struct exit_callback *entry = malloc(sizeof(*entry));
    if (!entry)
        return -1;
    ulock_lock(&exit_lock);
    *entry = value;
    entry->next = exit_callbacks;
    exit_callbacks = entry;
    ulock_unlock(&exit_lock);
    return 0;
}

int atexit(void (*function)(void)) {
    return register_exit((struct exit_callback){.function.plain = function});
}

int __cxa_atexit(void (*function)(void *), void *argument, void *module) {
    return register_exit((struct exit_callback){.function.cxx = function,
                                                .argument = argument,
                                                .module = module,
                                                .takes_argument = true});
}

static bool callback_in_library(const struct exit_callback *entry,
                                const struct aether_library *library) {
    if (entry->module && aether_library_contains(library, entry->module))
        return true;
    const void *function = entry->takes_argument
                               ? (const void *)entry->function.cxx
                               : (const void *)entry->function.plain;
    return aether_library_contains(library, function);
}

static void run_callbacks(void *module, const struct aether_library *library) {
    for (;;) {
        ulock_lock(&exit_lock);
        struct exit_callback **link = &exit_callbacks;
        while (*link && ((module && (*link)->module != module) ||
                         (library && !callback_in_library(*link, library))))
            link = &(*link)->next;
        struct exit_callback *callback = *link;
        if (callback)
            *link = callback->next;
        ulock_unlock(&exit_lock);
        if (!callback)
            break;
        struct exit_callback value = *callback;
        free(callback);
        if (value.takes_argument)
            value.function.cxx(value.argument);
        else
            value.function.plain();
    }
}

void __cxa_finalize(void *module) { run_callbacks(module, NULL); }

void aether_c_library_finalize(const struct aether_library *library) {
    run_callbacks(NULL, library);
}

typedef void (*module_callback)(void);

_Noreturn void exit(int status) {
    aether_c_thread_leave();
    __cxa_finalize(NULL);
    for (size_t i = modules ? modules->count : 0; i; --i) {
        const struct aether_module *module = &modules->entries[i - 1];
        const module_callback *callbacks = (const void *)module->fini_array;
        for (size_t j = module->fini_count; j; --j)
            callbacks[j - 1]();
        if (module->fini)
            ((module_callback)module->fini)();
    }
    aether_program_exit(status);
}

_Noreturn void _Exit(int status) { aether_program_exit(status); }

_Noreturn void abort(void) { aether_program_exit(EXIT_FAILURE); }

_Noreturn void __stack_chk_fail(void) {
    static const char message[] = "C runtime stack integrity check failed";
    (void)aether_log_stream(AETHER_LOG_ERROR, message, sizeof(message) - 1);
    abort();
}

static void initialize_stack_guard(void) {
    int64_t bytes;
    do {
        bytes =
            aether_get_kernel_info(AETHER_INFO_RANDOM, 0, &__stack_chk_guard,
                                   sizeof(__stack_chk_guard));
        if (bytes == AETHER_BUSY)
            aether_yield();
    } while (bytes == AETHER_BUSY);
    if (bytes != sizeof(__stack_chk_guard))
        abort();
    __stack_chk_guard &= ~(uintptr_t)0xff;
}

void __assert_fail(const char *condition, const char *file, int line,
                   const char *function) {
    fprintf(stderr, "%s:%d: %s: assertion failed: %s\n", file, line, function,
            condition);
    abort();
}

void aether_c_init(const struct aether_bootstrap *boot) {
    /* Aether enables CR4.FSGSBASE on x86 CPUs advertising leaf 7 bit 0. */
    unsigned int a, b, c, d;
    has_fsgsbase = __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & 1);
    if (aether_c_thread_enter(&initial_thread) != AETHER_OK)
        abort();
    initialize_stack_guard();
    if (aether_c_init_stdio(boot) != AETHER_OK)
        abort();
    const uintptr_t *entry = (const void *)(uintptr_t)boot->auxv;
    for (; entry && entry[0]; entry += 2) {
        if (entry[0] == AETHER_AT_MODULES)
            modules = (const void *)entry[1];
    }
    for (size_t i = 0; modules && i < modules->count; ++i) {
        const struct aether_module *module = &modules->entries[i];
        if (module->init)
            ((module_callback)module->init)();
        const module_callback *callbacks = (const void *)module->init_array;
        for (size_t j = 0; j < module->init_count; ++j)
            callbacks[j]();
    }
}
