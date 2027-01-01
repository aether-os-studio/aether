#include <aether/lock.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <sqlite3.h>

struct sqlite3_mutex {
    struct ulock lock;
    atomic_uint_fast64_t owner;
    unsigned depth;
    bool recursive;
};

static sqlite3_mutex
    fixed[SQLITE_MUTEX_STATIC_VFS3 - SQLITE_MUTEX_STATIC_MAIN + 1];

static int mutex_ok(void) { return SQLITE_OK; }

static sqlite3_mutex *mutex_alloc(int kind) {
    if (kind >= SQLITE_MUTEX_STATIC_MAIN && kind <= SQLITE_MUTEX_STATIC_VFS3)
        return &fixed[kind - SQLITE_MUTEX_STATIC_MAIN];
    if (kind != SQLITE_MUTEX_FAST && kind != SQLITE_MUTEX_RECURSIVE)
        return NULL;
    sqlite3_mutex *m = ucalloc(1, sizeof(*m));
    if (m) {
        ulock_init(&m->lock);
        atomic_init(&m->owner, 0);
        m->recursive = kind == SQLITE_MUTEX_RECURSIVE;
    }
    return m;
}

static uint64_t current_thread(void) {
    struct aether_thread_info info;
    if (aether_thread_info(0, &info) != AETHER_OK)
        __builtin_trap();
    return info.identifier;
}

static int acquire(sqlite3_mutex *m, bool wait) {
    uint64_t id = m->recursive ? current_thread() : 0;
    if (id && atomic_load_explicit(&m->owner, memory_order_relaxed) == id) {
        ++m->depth;
        return SQLITE_OK;
    }
    if (wait)
        ulock_lock(&m->lock);
    else if (!ulock_try(&m->lock))
        return SQLITE_BUSY;
    if (id) {
        atomic_store_explicit(&m->owner, id, memory_order_relaxed);
        m->depth = 1;
    }
    return SQLITE_OK;
}

static void mutex_enter(sqlite3_mutex *m) { (void)acquire(m, true); }
static int mutex_try(sqlite3_mutex *m) { return acquire(m, false); }
static void mutex_free(sqlite3_mutex *m) { ufree(m); }

static void mutex_leave(sqlite3_mutex *m) {
    if (m->recursive) {
        if (--m->depth)
            return;
        atomic_store_explicit(&m->owner, 0, memory_order_relaxed);
    }
    ulock_unlock(&m->lock);
}

const sqlite3_mutex_methods *sqlite3AetherMutex(void) {
    static const sqlite3_mutex_methods methods = {.xMutexInit = mutex_ok,
                                                  .xMutexEnd = mutex_ok,
                                                  .xMutexAlloc = mutex_alloc,
                                                  .xMutexFree = mutex_free,
                                                  .xMutexEnter = mutex_enter,
                                                  .xMutexTry = mutex_try,
                                                  .xMutexLeave = mutex_leave};
    return &methods;
}
