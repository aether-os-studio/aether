#pragma once
#include <aether/lock.h>
#include <sched.h>
#include <sys/types.h>
#include <time.h>

typedef struct {
    size_t stack_size;
} pthread_attr_t;

typedef struct {
    int type;
} pthread_mutexattr_t;

typedef struct {
    struct ulock gate;
    _Atomic(pthread_t) owner;
    unsigned depth;
    int type;
} pthread_mutex_t;

typedef struct {
    clockid_t clock;
} pthread_condattr_t;

typedef struct {
    _Atomic uint32_t sequence;
    clockid_t clock;
} pthread_cond_t;

typedef _Atomic uint32_t pthread_once_t;
typedef unsigned pthread_key_t;
#define PTHREAD_MUTEX_INITIALIZER {.gate = ULOCK_INITIALIZER}
#define PTHREAD_MUTEX_NORMAL 0
#define PTHREAD_MUTEX_RECURSIVE 1
#define PTHREAD_MUTEX_ERRORCHECK 2
#define PTHREAD_MUTEX_DEFAULT PTHREAD_MUTEX_NORMAL
#define PTHREAD_COND_INITIALIZER {.clock = CLOCK_REALTIME}
#define PTHREAD_ONCE_INIT 0
#define PTHREAD_DESTRUCTOR_ITERATIONS 4

pthread_t pthread_self(void);
int64_t port_thread_runtime(pthread_t);
int pthread_equal(pthread_t a, pthread_t b);
int pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *),
                   void *);
int pthread_join(pthread_t thread, void **result);
int pthread_detach(pthread_t);
int pthread_key_create(pthread_key_t *, void (*)(void *));
int pthread_key_delete(pthread_key_t);
void *pthread_getspecific(pthread_key_t);
int pthread_setspecific(pthread_key_t, const void *);
_Noreturn void pthread_exit(void *retval);
int pthread_once(pthread_once_t *, void (*)(void));
int pthread_getschedparam(pthread_t, int *, struct sched_param *);
int pthread_setschedparam(pthread_t, int, const struct sched_param *);
int pthread_attr_init(pthread_attr_t *);
int pthread_attr_destroy(pthread_attr_t *);
int pthread_attr_setstacksize(pthread_attr_t *, size_t);
int pthread_mutex_init(pthread_mutex_t *, const pthread_mutexattr_t *);
int pthread_mutex_destroy(pthread_mutex_t *);
int pthread_mutex_lock(pthread_mutex_t *);
int pthread_mutex_trylock(pthread_mutex_t *);
int pthread_mutex_timedlock(pthread_mutex_t *, const struct timespec *);
int pthread_mutex_unlock(pthread_mutex_t *);
int pthread_mutexattr_init(pthread_mutexattr_t *);
int pthread_mutexattr_destroy(pthread_mutexattr_t *);
int pthread_mutexattr_settype(pthread_mutexattr_t *, int);
int pthread_condattr_init(pthread_condattr_t *);
int pthread_condattr_destroy(pthread_condattr_t *);
int pthread_condattr_setclock(pthread_condattr_t *, clockid_t);
int pthread_cond_init(pthread_cond_t *, const pthread_condattr_t *);
int pthread_cond_destroy(pthread_cond_t *);
int pthread_cond_broadcast(pthread_cond_t *);
int pthread_cond_signal(pthread_cond_t *);
int pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
int pthread_cond_timedwait(pthread_cond_t *, pthread_mutex_t *,
                           const struct timespec *);

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned readers;
    pthread_t writer;
} pthread_rwlock_t;
typedef struct {
    int pshared;
} pthread_rwlockattr_t;
#define PTHREAD_RWLOCK_INITIALIZER                                             \
    {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER}
int pthread_rwlock_init(pthread_rwlock_t *, const pthread_rwlockattr_t *);
int pthread_rwlock_destroy(pthread_rwlock_t *);
int pthread_rwlock_rdlock(pthread_rwlock_t *);
int pthread_rwlock_wrlock(pthread_rwlock_t *);
int pthread_rwlock_tryrdlock(pthread_rwlock_t *);
int pthread_rwlock_trywrlock(pthread_rwlock_t *);
int pthread_rwlock_unlock(pthread_rwlock_t *);

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned count, waiting, generation;
} pthread_barrier_t;
typedef struct {
    int pshared;
} pthread_barrierattr_t;
#define PTHREAD_BARRIER_SERIAL_THREAD (-1)
int pthread_barrier_init(pthread_barrier_t *, const pthread_barrierattr_t *,
                         unsigned);
int pthread_barrier_destroy(pthread_barrier_t *);
int pthread_barrier_wait(pthread_barrier_t *);

struct port_cleanup {
    void (*function)(void *);
    void *arg;
    struct port_cleanup *previous;
};
void port_cleanup_push(struct port_cleanup *);
void port_cleanup_pop(int execute);
#define pthread_cleanup_push(callback, argument)                               \
    do {                                                                       \
        struct port_cleanup cleanup_entry = {(callback), (argument), NULL};    \
        port_cleanup_push(&cleanup_entry);
#define pthread_cleanup_pop(execute)                                           \
    port_cleanup_pop(execute);                                                 \
    }                                                                          \
    while (0)
