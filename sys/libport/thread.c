#include "port.h"
#include <sched.h>

int sched_getaffinity(pid_t pid, size_t size, cpu_set_t *set) {
    (void)pid;
    if (!set || size < sizeof(*set))
        return port_error(EINVAL);
    CPU_ZERO(set);
    CPU_SET(0, set);
    return 0;
}

int sched_setaffinity(pid_t pid, size_t size, const cpu_set_t *set) {
    (void)pid;
    return set && size >= sizeof(*set) ? 0 : port_error(EINVAL);
}
#include <aether/hashmap.h>
#include <aether/c-thread.h>
#include <limits.h>
#include <locale.h>
#include <pthread.h>
#include <sys/mman.h>

struct port_thread {
    pthread_t self;
    aether_handle_t handle;
    int error;
    locale_t locale;
    struct port_thread_signals signals;
    struct device_session tree;
    void *stack;
    size_t length;
    void *(*function)(void *);
    void *argument, *value;
    struct port_cleanup *cleanup;
    _Atomic uint32_t done;
    atomic_bool joining;
    struct uhashmap specific, locals;
    struct local_hook *hooks;
    pthread_t next;
};

static struct port_thread initial = {.self = &initial};

struct device_session *port_tree(void) {
    /* A session owns a reply queue and the cursors for both tree lanes. */
    struct device_session *tree = &pthread_self()->tree;
    if (!tree->channel)
        port_status(tree_connect(tree, aether_entry_bootstrap()->endpoint,
                                 "fs/root", 0));
    return tree;
}

void port_tree_close(void) { device_disconnect(&pthread_self()->tree); }

void port_tree_fork_child(void) { device_abandon(&pthread_self()->tree); }

aether_handle_t port_thread_handle(void) { return pthread_self()->handle; }

pid_t gettid(void) {
    struct aether_thread_info info;
    int status = aether_thread_info(pthread_self()->handle, &info);
    if (status)
        return port_status(status);
    return info.identifier <= INT_MAX ? (pid_t)info.identifier
                                      : port_error(EOVERFLOW);
}

int port_thread_init(const struct aether_bootstrap *boot) {
    initial.handle = boot->self;
    return aether_thread_set_tls((uintptr_t)&initial);
}

/* A dynamically loaded adapter must leave the process runtime's TLS
 * pointer intact. In that case the runtime supplies emulated TLS, including
 * on threads that predate the loading of this library. */
extern int aether_c_thread_enter(struct aether_c_thread *)
    __attribute__((weak));
extern void aether_c_thread_leave(void) __attribute__((weak));
struct emulated_tls {
    uintptr_t size, alignment, index;
    const void *initial;
};
void *__emutls_get_address(struct emulated_tls *);
int __cxa_thread_atexit(void (*)(void *), void *, void *);

static pthread_t *runtime_thread(void) {
    static struct emulated_tls slot = {sizeof(pthread_t), _Alignof(pthread_t),
                                       0, NULL};
    return __emutls_get_address(&slot);
}

static void detach_runtime_thread(void *arg) {
    pthread_t t = arg;
    port_thread_cleanup();
    *runtime_thread() = NULL;
    free(t);
}

pthread_t pthread_self(void) {
    if (aether_c_thread_enter) {
        pthread_t *slot = runtime_thread();
        if (!*slot) {
            pthread_t t = calloc(1, sizeof(*t));
            if (!t)
                abort();
            *slot = t;
            t->self = t;
            t->handle = AETHER_CURRENT_THREAD;
            if (__cxa_thread_atexit(detach_runtime_thread, t, NULL))
                abort();
        }
        return *slot;
    }
    pthread_t self;
#if defined(__x86_64__)
    __asm__("movq %%fs:0, %0" : "=r"(self));
#elif defined(__aarch64__)
    __asm__("mrs %0, tpidr_el0" : "=r"(self));
#elif defined(__riscv)
    __asm__("mv %0, tp" : "=r"(self));
#else
    self =
        (pthread_t)(uintptr_t)aether_thread_pointer(AETHER_THREAD_READ_TLS, 0);
#endif
    return self;
}

locale_t uselocale(locale_t locale) {
    pthread_t thread = pthread_self();
    locale_t previous = thread->locale ? thread->locale : LC_GLOBAL_LOCALE;
    if (locale)
        thread->locale = locale;
    return previous;
}

int *__errno_location(void) { return &pthread_self()->error; }
int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

static int thread_error(int status) {
    int saved = errno;
    int error = port_status(status) ? errno : 0;
    errno = saved;
    return error;
}

int sched_yield(void) { return port_status(aether_yield()); }
int sched_get_priority_min(int policy) {
    if (policy == SCHED_OTHER)
        return 0;
    return policy == SCHED_FIFO || policy == SCHED_RR
               ? (int)AETHER_SCHED_PRIORITY_MIN
               : port_error(EINVAL);
}
int sched_get_priority_max(int policy) {
    if (policy == SCHED_OTHER)
        return 0;
    return policy == SCHED_FIFO || policy == SCHED_RR
               ? (int)AETHER_SCHED_PRIORITY_MAX
               : port_error(EINVAL);
}

int pthread_getschedparam(pthread_t thread, int *policy,
                          struct sched_param *p) {
    struct aether_thread_scheduler scheduler;
    int result =
        (int)aether_call6(AETHER_SYS_THREAD_SCHEDULER_INFO,
                          thread == pthread_self() ? 0 : thread->handle,
                          (uintptr_t)&scheduler, 0, 0, 0, 0);
    if (result)
        return thread_error(result);
    *policy = (int)scheduler.policy;
    p->sched_priority = (int)scheduler.priority;
    return 0;
}

int pthread_setschedparam(pthread_t thread, int policy,
                          const struct sched_param *p) {
    return thread_error((int)aether_call6(
        AETHER_SYS_THREAD_SCHEDULER,
        thread == pthread_self() ? 0 : thread->handle, (uint32_t)policy,
        (uint32_t)p->sched_priority, 0, 0, 0));
}

int pthread_attr_init(pthread_attr_t *attr) {
    *attr = (pthread_attr_t){.stack_size = 64 * AETHER_PAGE_SIZE};
    return 0;
}
int pthread_attr_destroy(pthread_attr_t *attr) {
    (void)attr;
    return 0;
}

int pthread_attr_setstacksize(pthread_attr_t *attr, size_t bytes) {
    if (bytes < AETHER_PAGE_SIZE || bytes > SIZE_MAX - 2 * AETHER_PAGE_SIZE)
        return EINVAL;
    attr->stack_size = bytes;
    return 0;
}

struct key {
    void (*destroy)(void *);
};

static struct uhashmap keys;
static unsigned next_key;
static struct ulock keys_lock = ULOCK_INITIALIZER;

int pthread_key_create(pthread_key_t *key, void (*destroy)(void *)) {
    struct key *item = malloc(sizeof(*item));
    if (!item)
        return ENOMEM;
    item->destroy = destroy;
    ulock_lock(&keys_lock);
    int status = 0;
    if (next_key == UINT_MAX)
        status = EAGAIN;
    else if (!uhashmap_put(&keys, next_key + 1U, item))
        status = ENOMEM;
    else
        *key = ++next_key;
    ulock_unlock(&keys_lock);
    if (status)
        free(item);
    return status;
}

int pthread_key_delete(pthread_key_t key) {
    ulock_lock(&keys_lock);
    struct key *old = uhashmap_remove(&keys, key);
    ulock_unlock(&keys_lock);
    if (!old)
        return EINVAL;
    free(old);
    return 0;
}

int pthread_setspecific(pthread_key_t key, const void *value) {
    struct uhashmap *map = &pthread_self()->specific;
    ulock_lock(&keys_lock);
    bool exists = uhashmap_get(&keys, key) != NULL;
    ulock_unlock(&keys_lock);
    if (!exists)
        return EINVAL;
    if (!value) {
        uhashmap_remove(map, key);
        return 0;
    }
    return uhashmap_put(map, key, (void *)value) ? 0 : ENOMEM;
}

void *pthread_getspecific(pthread_key_t key) {
    return uhashmap_get(&pthread_self()->specific, key);
}

/* Compiler-emitted emulated TLS descriptors are immutable identifiers.
 * Each thread resolves just the variables it actually accesses. */
void *__emutls_get_address(struct emulated_tls *variable) {
    struct uhashmap *map = &pthread_self()->locals;
    void *ptr = uhashmap_get(map, (uintptr_t)variable);
    if (!ptr) {
        ptr = umemalign(variable->alignment, variable->size);
        if (!ptr || !uhashmap_put(map, (uintptr_t)variable, ptr))
            abort();
        if (variable->initial)
            memcpy(ptr, variable->initial, variable->size);
        else
            memset(ptr, 0, variable->size);
    }
    return ptr;
}

struct local_hook {
    struct local_hook *next;
    void (*callback)(void *);
    void *argument;
};

int __cxa_thread_atexit(void (*callback)(void *), void *arg, void *module) {
    (void)module;
    pthread_t t = pthread_self();
    struct local_hook *item = malloc(sizeof(*item));
    if (!item)
        return -1;
    *item = (struct local_hook){t->hooks, callback, arg};
    t->hooks = item;
    return 0;
}

void port_thread_cleanup(void) {
    pthread_t t = pthread_self();
    while (t->hooks) {
        struct local_hook *hook = t->hooks;
        t->hooks = hook->next;
        hook->callback(hook->argument);
        free(hook);
    }
    /* POSIX permits destructors to install new values during cleanup. */
    for (unsigned pass = 0;
         pass < PTHREAD_DESTRUCTOR_ITERATIONS && t->specific.count; ++pass) {
        struct uhashmap values = t->specific;
        t->specific = (struct uhashmap){0};
        for (size_t i = 0; i < values.capacity; ++i) {
            struct uhashmap_entry e = values.entries[i];
            if (!e.value)
                continue;
            ulock_lock(&keys_lock);
            struct key *key = uhashmap_get(&keys, e.key);
            void (*destroy)(void *) = key ? key->destroy : NULL;
            ulock_unlock(&keys_lock);
            if (destroy)
                destroy(e.value);
        }
        uhashmap_destroy(&values);
    }
    uhashmap_destroy(&t->specific);
    port_tree_close();
}

static void release_locals(pthread_t t) {
    for (size_t i = 0; i < t->locals.capacity; ++i)
        free(t->locals.entries[i].value);
    uhashmap_destroy(&t->locals);
}

static struct ulock retired_lock = ULOCK_INITIALIZER;
static pthread_t retired;

static void release_thread(pthread_t t) {
    if (t == &initial)
        return;
    release_locals(t);
    (void)aether_destroy_handle(t->handle);
    munmap(t->stack, t->length);
    free(t);
}

/* Detached stacks cannot be unmapped by the thread running on them. */
static void collect_detached(void) {
    ulock_lock(&retired_lock);
    for (pthread_t *link = &retired; *link;) {
        pthread_t t = *link;
        struct aether_thread_info info;
        if (!aether_thread_info(t->handle, &info) &&
            info.state == AETHER_THREAD_DEAD) {
            *link = t->next;
            release_thread(t);
        } else {
            link = &t->next;
        }
    }
    ulock_unlock(&retired_lock);
}

int pthread_detach(pthread_t t) {
    if (!t)
        return ESRCH;
    if (atomic_exchange(&t->joining, true))
        return EINVAL;
    ulock_lock(&retired_lock);
    t->next = retired;
    retired = t;
    ulock_unlock(&retired_lock);
    collect_detached();
    return 0;
}

void port_cleanup_push(struct port_cleanup *entry) {
    pthread_t self = pthread_self();
    entry->previous = self->cleanup;
    self->cleanup = entry;
}

void port_cleanup_pop(int execute) {
    pthread_t self = pthread_self();
    struct port_cleanup *entry = self->cleanup;
    self->cleanup = entry->previous;
    if (execute)
        entry->function(entry->arg);
}

_Noreturn void pthread_exit(void *value) {
    pthread_t self = pthread_self();
    while (self->cleanup)
        port_cleanup_pop(1);
    port_thread_cleanup();
    if (aether_c_thread_leave)
        aether_c_thread_leave();
    self->value = value;
    atomic_store_explicit(&self->done, 1, memory_order_release);
    (void)aether_futex_wake((uint32_t *)&self->done, UINT32_MAX);
    aether_thread_exit(0);
}

static _Noreturn void start_thread(uint64_t argument) {
    pthread_t thread = (pthread_t)(uintptr_t)argument;
    struct aether_c_thread state = {0};
    if (aether_c_thread_enter) {
        state.stack_base = (uintptr_t)thread->stack + AETHER_PAGE_SIZE;
        state.stack_size = thread->length - AETHER_PAGE_SIZE;
        if (aether_c_thread_enter(&state))
            abort();
        *runtime_thread() = thread;
    }
    pthread_exit(thread->function(thread->argument));
}

int pthread_create(pthread_t *result, const pthread_attr_t *attr,
                   void *(*function)(void *), void *argument) {
    collect_detached();
    pthread_attr_t defaults;
    if (!attr) {
        pthread_attr_init(&defaults);
        attr = &defaults;
    }
    if (attr->stack_size < AETHER_PAGE_SIZE ||
        attr->stack_size > SIZE_MAX - 2 * AETHER_PAGE_SIZE)
        return EINVAL;
    pthread_t t = calloc(1, sizeof(*t));
    if (!t)
        return ENOMEM;
    t->self = t;
    t->signals.blocked = pthread_self()->signals.blocked;
    t->function = function;
    t->argument = argument;
    t->length = ((attr->stack_size + AETHER_PAGE_SIZE - 1) &
                 ~(size_t)(AETHER_PAGE_SIZE - 1)) +
                AETHER_PAGE_SIZE;
    t->stack = mmap(NULL, t->length, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int error = ENOMEM;
    if (t->stack == MAP_FAILED)
        goto fail;
    if (mprotect(t->stack, AETHER_PAGE_SIZE, PROT_NONE)) {
        error = errno;
        goto fail;
    }
    int64_t handle = aether_thread_create(&(struct aether_thread_options){
        .entry = (uintptr_t)start_thread,
        .stack = aether_thread_entry_stack((uintptr_t)t->stack + t->length),
        .cpu = AETHER_CPU_ANY,
        .tls = (uintptr_t)t,
        .argument = (uintptr_t)t});
    if (handle < 0) {
        error = thread_error((int)handle);
        goto fail;
    }
    t->handle = (aether_handle_t)handle;
    *result = t;
    error = thread_error(aether_unblock_thread(t->handle));
    if (!error)
        return 0;
    (void)aether_destroy_handle(t->handle);
    *result = NULL;
fail:
    if (t->stack != MAP_FAILED)
        munmap(t->stack, t->length);
    free(t);
    return error;
}

int pthread_join(pthread_t t, void **value) {
    if (!t)
        return ESRCH;
    if (t == pthread_self())
        return EDEADLK;
    if (atomic_exchange(&t->joining, true))
        return EINVAL;
    struct aether_thread_info info;
    for (;;) {
        int status = aether_thread_info(t->handle, &info);
        if (status) {
            atomic_store(&t->joining, false);
            return thread_error(status);
        }
        if (info.state == AETHER_THREAD_DEAD)
            break;
        if (!atomic_load_explicit(&t->done, memory_order_acquire)) {
            uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
            (void)aether_futex_wait((uint32_t *)&t->done, 0,
                                    now + UINT64_C(1000000000));
        } else {
            (void)aether_yield();
        }
    }
    bool normal = atomic_load_explicit(&t->done, memory_order_acquire);
    if (value)
        *value = normal ? t->value : NULL;
    release_thread(t);
    return normal ? 0 : ECANCELED;
}

int pthread_once(pthread_once_t *once, void (*initialize)(void)) {
    uint32_t idle = 0;
    if (atomic_compare_exchange_strong(once, &idle, 1)) {
        initialize();
        atomic_store_explicit(once, 2, memory_order_release);
        (void)aether_futex_wake((uint32_t *)once, UINT32_MAX);
    } else {
        while (atomic_load_explicit(once, memory_order_acquire) == 1)
            (void)aether_futex_wait((uint32_t *)once, 1, AETHER_WAIT_FOREVER);
    }
    return 0;
}

int pthread_mutexattr_init(pthread_mutexattr_t *attr) {
    attr->type = PTHREAD_MUTEX_NORMAL;
    return 0;
}

int pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type) {
    if (type < PTHREAD_MUTEX_NORMAL || type > PTHREAD_MUTEX_ERRORCHECK)
        return EINVAL;
    attr->type = type;
    return 0;
}
int pthread_mutexattr_destroy(pthread_mutexattr_t *attr) {
    (void)attr;
    return 0;
}

int pthread_mutex_init(pthread_mutex_t *mutex,
                       const pthread_mutexattr_t *attr) {
    *mutex =
        (pthread_mutex_t){.gate = ULOCK_INITIALIZER,
                          .type = attr ? attr->type : PTHREAD_MUTEX_NORMAL};
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *mutex) {
    return atomic_load(&mutex->gate.word) ? EBUSY : 0;
}

static int wait_deadline(clockid_t clock, const struct timespec *until,
                         uint64_t *deadline) {
    *deadline = AETHER_WAIT_FOREVER;
    if (!until)
        return 0;
    if (until->tv_nsec < 0 || until->tv_nsec >= 1000000000)
        return EINVAL;
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    struct timespec current;
    if (clock_gettime(clock, &current))
        return errno;
    if (until->tv_sec < current.tv_sec || (until->tv_sec == current.tv_sec &&
                                           until->tv_nsec <= current.tv_nsec)) {
        *deadline = 0;
        return 0;
    }
    uint64_t seconds = (uint64_t)until->tv_sec - (uint64_t)current.tv_sec;
    if (seconds < (UINT64_MAX - now) / 1000000000)
        *deadline =
            now + seconds * 1000000000 + until->tv_nsec - current.tv_nsec;
    return 0;
}

static int take_mutex(pthread_mutex_t *mutex, bool wait,
                      const struct timespec *until) {
    pthread_t self = pthread_self();
    if (mutex->type &&
        atomic_load_explicit(&mutex->owner, memory_order_relaxed) == self) {
        if (mutex->type != PTHREAD_MUTEX_RECURSIVE)
            return wait ? EDEADLK : EBUSY;
        if (mutex->depth == UINT_MAX)
            return EAGAIN;
        ++mutex->depth;
        return 0;
    }
    if (!wait) {
        if (!ulock_try(&mutex->gate))
            return EBUSY;
    } else if (!until) {
        ulock_lock(&mutex->gate);
    } else if (!ulock_try(&mutex->gate)) {
        uint64_t deadline;
        int error = wait_deadline(CLOCK_REALTIME, until, &deadline);
        if (error)
            return error;
        int status = ulock_lock_until(&mutex->gate, deadline);
        if (status)
            return thread_error(status);
    }
    atomic_store_explicit(&mutex->owner, self, memory_order_relaxed);
    mutex->depth = 1;
    return 0;
}

int pthread_mutex_lock(pthread_mutex_t *mutex) {
    return take_mutex(mutex, true, NULL);
}
int pthread_mutex_trylock(pthread_mutex_t *mutex) {
    return take_mutex(mutex, false, NULL);
}
int pthread_mutex_timedlock(pthread_mutex_t *mutex,
                            const struct timespec *until) {
    return take_mutex(mutex, true, until);
}
int pthread_mutex_unlock(pthread_mutex_t *mutex) {
    if (atomic_load_explicit(&mutex->owner, memory_order_relaxed) !=
        pthread_self())
        return EPERM;
    if (!--mutex->depth) {
        atomic_store_explicit(&mutex->owner, NULL, memory_order_relaxed);
        ulock_unlock(&mutex->gate);
    }
    return 0;
}

int pthread_condattr_init(pthread_condattr_t *attr) {
    attr->clock = CLOCK_REALTIME;
    return 0;
}
int pthread_condattr_destroy(pthread_condattr_t *attr) {
    (void)attr;
    return 0;
}

int pthread_condattr_setclock(pthread_condattr_t *attr, clockid_t clock) {
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC)
        return EINVAL;
    attr->clock = clock;
    return 0;
}

int pthread_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr) {
    *cond = (pthread_cond_t){.clock = attr ? attr->clock : CLOCK_REALTIME};
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *cond) {
    (void)cond;
    return 0;
}
static int signal_cond(pthread_cond_t *cond, uint32_t count) {
    atomic_fetch_add_explicit(&cond->sequence, 1, memory_order_release);
    int64_t n = aether_futex_wake((uint32_t *)&cond->sequence, count);
    return n < 0 ? thread_error((int)n) : 0;
}
int pthread_cond_broadcast(pthread_cond_t *cond) {
    return signal_cond(cond, UINT32_MAX);
}
int pthread_cond_signal(pthread_cond_t *cond) { return signal_cond(cond, 1); }

int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                           const struct timespec *until) {
    uint64_t deadline;
    int status = wait_deadline(cond->clock, until, &deadline);
    if (status)
        return status;
    uint32_t seq = atomic_load_explicit(&cond->sequence, memory_order_acquire);
    int error = pthread_mutex_unlock(mutex);
    if (error)
        return error;
    status = aether_futex_wait((uint32_t *)&cond->sequence, seq, deadline);
    error = pthread_mutex_lock(mutex);
    if (error)
        return error;
    if (status == AETHER_BUSY || status == AETHER_INTERRUPTED)
        return 0;
    return status == AETHER_TIMED_OUT ? ETIMEDOUT : thread_error(status);
}

int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex) {
    return pthread_cond_timedwait(cond, mutex, NULL);
}

struct port_thread_signals *port_thread_signals(void) {
    return &pthread_self()->signals;
}

int pthread_sigmask(int how, const sigset_t *mask, sigset_t *old) {
    int saved = errno;
    int error = sigprocmask(how, mask, old) ? errno : 0;
    errno = saved;
    return error;
}

int64_t port_thread_runtime(pthread_t thread) {
    struct aether_thread_info info;
    int status = aether_thread_info(
        thread == pthread_self() ? AETHER_CURRENT_THREAD : thread->handle,
        &info);
    return status ? -1 : (int64_t)info.runtime_ns;
}

int pthread_rwlock_init(pthread_rwlock_t *rw,
                        const pthread_rwlockattr_t *attr) {
    if (attr && attr->pshared)
        return ENOTSUP;
    *rw = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
    return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t *rw) {
    return rw->writer || rw->readers ? EBUSY : 0;
}

static int take_rwlock(pthread_rwlock_t *rw, bool write, bool try) {
    int error = try
        ? pthread_mutex_trylock(&rw->lock) : pthread_mutex_lock(&rw->lock);
    if (error)
        return error;
    while (rw->writer || (write && rw->readers)) {
        if (try) {
            error = EBUSY;
            break;
        }
        if (rw->writer == pthread_self()) {
            error = EDEADLK;
            break;
        }
        error = pthread_cond_wait(&rw->changed, &rw->lock);
        if (error)
            break;
    }
    if (!error) {
        if (write)
            rw->writer = pthread_self();
        else if (rw->readers == UINT_MAX)
            error = EAGAIN;
        else
            rw->readers++;
    }
    pthread_mutex_unlock(&rw->lock);
    return error;
}

int pthread_rwlock_rdlock(pthread_rwlock_t *rw) {
    return take_rwlock(rw, false, false);
}

int pthread_rwlock_wrlock(pthread_rwlock_t *rw) {
    return take_rwlock(rw, true, false);
}

int pthread_rwlock_tryrdlock(pthread_rwlock_t *rw) {
    return take_rwlock(rw, false, true);
}

int pthread_rwlock_trywrlock(pthread_rwlock_t *rw) {
    return take_rwlock(rw, true, true);
}

int pthread_rwlock_unlock(pthread_rwlock_t *rw) {
    pthread_mutex_lock(&rw->lock);
    int error = 0;
    if (rw->writer == pthread_self())
        rw->writer = NULL;
    else if (rw->readers)
        rw->readers--;
    else
        error = EPERM;
    if (!error && !rw->readers)
        pthread_cond_broadcast(&rw->changed);
    pthread_mutex_unlock(&rw->lock);
    return error;
}

int pthread_barrier_init(pthread_barrier_t *barrier,
                         const pthread_barrierattr_t *attr, unsigned count) {
    if (!count)
        return EINVAL;
    if (attr && attr->pshared)
        return ENOTSUP;
    *barrier = (pthread_barrier_t){.count = count,
                                   .lock = PTHREAD_MUTEX_INITIALIZER,
                                   .changed = PTHREAD_COND_INITIALIZER};
    return 0;
}

int pthread_barrier_destroy(pthread_barrier_t *barrier) {
    return barrier->waiting ? EBUSY : 0;
}

int pthread_barrier_wait(pthread_barrier_t *barrier) {
    pthread_mutex_lock(&barrier->lock);
    int result = 0;
    if (++barrier->waiting == barrier->count) {
        barrier->waiting = 0;
        barrier->generation++;
        result = PTHREAD_BARRIER_SERIAL_THREAD;
        pthread_cond_broadcast(&barrier->changed);
    } else {
        unsigned generation = barrier->generation;
        while (generation == barrier->generation)
            pthread_cond_wait(&barrier->changed, &barrier->lock);
    }
    pthread_mutex_unlock(&barrier->lock);
    return result;
}
