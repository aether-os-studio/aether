#include "config.h"
#include "threads.h"
#include <stdlib.h>

int althrd_create(althrd_t *thr, althrd_start_t func, void *arg) {
    return media_thread_start(thr, 0, func, arg) ? althrd_error
                                                 : althrd_success;
}
int althrd_join(althrd_t thr, int *res) {
    return media_thread_join(thr, res) ? althrd_error : althrd_success;
}

static uintptr_t identity(void) {
    return (uintptr_t)aether_thread_pointer(AETHER_THREAD_READ_TLS, 0);
}

int almtx_init(almtx_t *m, int type) {
    ulock_init(&m->lock);
    atomic_init(&m->owner, 0);
    m->depth = 0;
    m->recursive = type == almtx_recursive;
    return althrd_success;
}

void almtx_destroy(almtx_t *m) {}

static int lock(almtx_t *m, bool wait) {
    uintptr_t self = identity();
    if (m->recursive && self && atomic_load(&m->owner) == self) {
        if (m->depth == SIZE_MAX)
            return althrd_error;
        ++m->depth;
        return althrd_success;
    }
    if (wait)
        ulock_lock(&m->lock);
    else if (!ulock_try(&m->lock))
        return althrd_busy;
    m->depth = 1;
    atomic_store(&m->owner, self);
    return althrd_success;
}

int almtx_lock(almtx_t *m) { return lock(m, true); }
int almtx_trylock(almtx_t *m) { return lock(m, false); }
int almtx_unlock(almtx_t *m) {
    if (atomic_load(&m->owner) != identity() || !m->depth)
        return althrd_error;
    if (!--m->depth) {
        atomic_store(&m->owner, 0);
        ulock_unlock(&m->lock);
    }
    return althrd_success;
}

void alcall_once(alonce_flag *once, void (*callback)(void)) {
    unsigned previous = 0;
    if (atomic_compare_exchange_strong(once, &previous, 1)) {
        callback();
        atomic_store(once, 2);
        (void)aether_futex_wake((const uint32_t *)once, UINT32_MAX);
    } else {
        while (atomic_load(once) != 2)
            (void)aether_futex_wait((const uint32_t *)once, 1,
                                    AETHER_WAIT_FOREVER);
    }
}

int alsem_init(alsem_t *sem, unsigned value) {
    atomic_init(sem, value);
    return althrd_success;
}
void alsem_destroy(alsem_t *sem) {}
int alsem_post(alsem_t *sem) {
    unsigned value = atomic_load(sem);
    do {
        if (value == UINT32_MAX)
            return althrd_error;
    } while (!atomic_compare_exchange_weak(sem, &value, value + 1));
    (void)aether_futex_wake((const uint32_t *)sem, 1);
    return althrd_success;
}
int alsem_trywait(alsem_t *sem) {
    unsigned value = atomic_load(sem);
    do {
        if (!value)
            return althrd_busy;
    } while (!atomic_compare_exchange_weak(sem, &value, value - 1));
    return althrd_success;
}
int alsem_wait(alsem_t *sem) {
    while (alsem_trywait(sem) == althrd_busy) {
        int status =
            aether_futex_wait((const uint32_t *)sem, 0, AETHER_WAIT_FOREVER);
        if (status && status != AETHER_BUSY && status != AETHER_INTERRUPTED)
            return althrd_error;
    }
    return althrd_success;
}

struct altss_key {
    altss_dtor_t callback;
    atomic_size_t references;
};

struct slot {
    struct slot *next;
    altss_t key;
    void *value;
};

static _Thread_local struct slot *slots;
extern int __cxa_thread_atexit(void (*callback)(void *), void *data,
                               void *module);

static void release_key(altss_t key) {
    if (atomic_fetch_sub(&key->references, 1) == 1)
        free(key);
}

static void clear_slots(void *unused) {
    struct slot *slot = slots;
    slots = NULL;
    while (slot) {
        struct slot *next = slot->next;
        if (slot->value && slot->key->callback)
            slot->key->callback(slot->value);
        release_key(slot->key);
        free(slot);
        slot = next;
    }
}

int altss_create(altss_t *key, altss_dtor_t callback) {
    *key = malloc(sizeof(**key));
    if (!*key)
        return althrd_nomem;
    (*key)->callback = callback;
    atomic_init(&(*key)->references, 1);
    return althrd_success;
}

void altss_delete(altss_t key) {
    key->callback = NULL;
    release_key(key);
}

void *altss_get(altss_t key) {
    for (struct slot *p = slots; p; p = p->next)
        if (p->key == key)
            return p->value;
    return NULL;
}

int altss_set(altss_t key, void *value) {
    for (struct slot *p = slots; p; p = p->next) {
        if (p->key == key) {
            p->value = value;
            return althrd_success;
        }
    }
    if (!value)
        return althrd_success;
    struct slot *p = malloc(sizeof(*p));
    if (!p)
        return althrd_nomem;
    if (!slots && __cxa_thread_atexit(clear_slots, NULL, NULL)) {
        free(p);
        return althrd_nomem;
    }
    atomic_fetch_add(&key->references, 1);
    *p = (struct slot){slots, key, value};
    slots = p;
    return althrd_success;
}
