#include "SDL_internal.h"
#include "thread/SDL_systhread.h"
#include <pthread.h>
#include <aether/lock.h>
#include <aether/ipc.h>
#include <aether/syscall.h>
#include <stdatomic.h>

struct sdl_worker {
    pthread_t native;
    SDL_Thread *thread;
    _Atomic uint32_t started;
};

/* SDL_CleanupTLS owns the data and runs its destructors. The C runtime
 * supplies a distinct slot even for threads created outside SDL. */
static _Thread_local struct {
    SDL_ThreadID id;
    SDL_TLSData *data;
} local;

void SDL_SYS_InitTLSData(void) {}
SDL_TLSData *SDL_SYS_GetTLSData(void) { return local.data; }
bool SDL_SYS_SetTLSData(SDL_TLSData *data) {
    local.data = data;
    return true;
}
void SDL_SYS_QuitTLSData(void) {}

SDL_ThreadID SDL_GetCurrentThreadID(void) {
    if (!local.id) {
        struct aether_thread_info info;
        if (aether_thread_info(AETHER_CURRENT_THREAD, &info))
            return 0;
        local.id = info.identifier;
    }
    return local.id;
}

struct SDL_Mutex {
    struct ulock gate;
    _Atomic uintptr_t owner;
    size_t depth;
};

SDL_Mutex *SDL_CreateMutex(void) {
    SDL_Mutex *mutex = SDL_malloc(sizeof(*mutex));
    if (mutex) {
        ulock_init(&mutex->gate);
        atomic_init(&mutex->owner, 0);
        mutex->depth = 0;
    }
    return mutex;
}

void SDL_DestroyMutex(SDL_Mutex *mutex) { SDL_free(mutex); }

/* Only the owner touches depth. Other threads need only inspect the owner
 * token to tell recursive entry from a contended acquisition. */
static bool acquire_mutex(SDL_Mutex *mutex, bool wait) {
    if (!mutex)
        return true;
    uintptr_t self = (uintptr_t)&local;
    if (atomic_load_explicit(&mutex->owner, memory_order_relaxed) != self) {
        if (wait)
            ulock_lock(&mutex->gate);
        else if (!ulock_try(&mutex->gate))
            return false;
        atomic_store_explicit(&mutex->owner, self, memory_order_relaxed);
    }
    ++mutex->depth;
    return true;
}

void SDL_LockMutex(SDL_Mutex *mutex) { (void)acquire_mutex(mutex, true); }
bool SDL_TryLockMutex(SDL_Mutex *mutex) { return acquire_mutex(mutex, false); }

void SDL_UnlockMutex(SDL_Mutex *mutex) {
    if (!mutex)
        return;
    if (atomic_load_explicit(&mutex->owner, memory_order_relaxed) !=
        (uintptr_t)&local) {
        SDL_assert(!"Unlocking a mutex owned by another thread");
        return;
    }
    if (!--mutex->depth) {
        atomic_store_explicit(&mutex->owner, 0, memory_order_relaxed);
        ulock_unlock(&mutex->gate);
    }
}

static void *run(void *argument) {
    struct sdl_worker *worker = argument;
    SDL_Thread *thread = worker->thread;
    thread->threadid = SDL_GetCurrentThreadID();
    atomic_store(&worker->started, 1);
    aether_futex_wake((const uint32_t *)&worker->started, 1);
    SDL_RunThread(thread);
    return NULL;
}

bool SDL_SYS_CreateThread(SDL_Thread *thread, SDL_FunctionPointer begin,
                          SDL_FunctionPointer end) {
    struct sdl_worker *worker = SDL_calloc(1, sizeof(*worker));
    if (!worker)
        return false;
    thread->handle = worker;
    worker->thread = thread;
    pthread_attr_t attr;
    int status = pthread_attr_init(&attr);
    if (!status) {
        if (thread->stacksize)
            status = pthread_attr_setstacksize(&attr, thread->stacksize);
        if (!status)
            status = pthread_create(&worker->native, &attr, run, worker);
        pthread_attr_destroy(&attr);
    }
    if (status) {
        SDL_free(worker);
        return SDL_SetError("Cannot start Aether thread (%d)", status);
    }
    while (!atomic_load(&worker->started))
        aether_futex_wait((const uint32_t *)&worker->started, 0,
                          AETHER_WAIT_FOREVER);
    return true;
}

void SDL_SYS_SetupThread(const char *name) {}

bool SDL_SYS_SetThreadPriority(SDL_ThreadPriority priority) {
    return priority == SDL_THREAD_PRIORITY_NORMAL || SDL_Unsupported();
}

void SDL_SYS_WaitThread(SDL_Thread *thread) {
    struct sdl_worker *worker = thread->handle;
    pthread_join(worker->native, NULL);
    SDL_free(worker);
}

void SDL_SYS_DetachThread(SDL_Thread *thread) {
    struct sdl_worker *worker = thread->handle;
    pthread_detach(worker->native);
    SDL_free(worker);
}

struct SDL_Semaphore {
    _Atomic uint32_t count;
};

SDL_Semaphore *SDL_CreateSemaphore(Uint32 initial) {
    SDL_Semaphore *sem = SDL_malloc(sizeof(*sem));
    if (sem)
        atomic_init(&sem->count, initial);
    return sem;
}

void SDL_DestroySemaphore(SDL_Semaphore *sem) { SDL_free(sem); }

Uint32 SDL_GetSemaphoreValue(SDL_Semaphore *sem) {
    return sem ? atomic_load(&sem->count) : 0;
}

void SDL_SignalSemaphore(SDL_Semaphore *sem) {
    if (!sem)
        return;
    atomic_fetch_add(&sem->count, 1);
    aether_futex_wake((const uint32_t *)&sem->count, 1);
}

bool SDL_WaitSemaphoreTimeoutNS(SDL_Semaphore *sem, Sint64 timeout) {
    if (!sem)
        return true;
    uint64_t deadline =
        timeout < 0 ? AETHER_WAIT_FOREVER
                    : (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + timeout;
    for (;;) {
        uint32_t count = atomic_load(&sem->count);
        if (count) {
            if (atomic_compare_exchange_weak(&sem->count, &count, count - 1))
                return true;
        } else {
            if (!timeout)
                return false;
            int status =
                aether_futex_wait((const uint32_t *)&sem->count, 0, deadline);
            if (status && status != AETHER_BUSY && status != AETHER_INTERRUPTED)
                return false;
        }
    }
}
