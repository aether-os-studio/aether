#include "host-thread.h"
#include "host-sync.h"
#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/ipc.h>
#include <aether/lock.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

#define STACK_BYTES (2U * 1024U * 1024U)

/* A deleted key can still have values on other threads. Each value keeps its
 * key alive; deletion suppresses the destructor, including after reuse. */
struct lkl_tls_key {
    void (*destructor)(void *);
    atomic_size_t references;
    atomic_bool deleted;
};

struct tls_value {
    struct tls_value *next;
    struct lkl_tls_key *key;
    void *value;
};

struct host_thread {
    struct host_thread *next;
    struct tls_value *values;
    void (*function)(void *);
    void *argument, *stack, *context;
    size_t stack_size;
    aether_handle_t handle;
    atomic_uint finished;
    bool detached;
};

static struct ulock retire_lock = ULOCK_INITIALIZER;
static struct host_thread *retired;
static bool reaper_started;
static atomic_uint retire_sequence;
static struct host_thread root;
static uintptr_t root_tls;

void aether_lkl_thread_init(const struct aether_bootstrap *boot) {
    int64_t tls = aether_thread_pointer(AETHER_THREAD_READ_TLS, 0);
    if (tls < 0)
        aether_lkl_panic();
    /* The ELF loader owns the initial thread's TLS block. Only the threads
     * created by this adapter use their host_thread as the TLS pointer. */
    root_tls = (uintptr_t)tls;
    const uintptr_t *aux = (const void *)(uintptr_t)boot->auxv;
    for (; aux && aux[0]; aux += 2) {
        if (aux[0] == AETHER_AT_STACK_BASE)
            root.stack = (void *)aux[1];
        if (aux[0] == AETHER_AT_STACK_SIZE)
            root.stack_size = aux[1];
    }
}

static struct host_thread *current(void) {
    int64_t tls = aether_thread_pointer(AETHER_THREAD_READ_TLS, 0);
    if (tls < 0)
        aether_lkl_panic();
    return (uintptr_t)tls == root_tls ? &root : (void *)(uintptr_t)tls;
}

static void drop_key(struct lkl_tls_key *key) {
    if (atomic_fetch_sub(&key->references, 1) == 1)
        ufree(key);
}

struct lkl_tls_key *aether_lkl_tls_alloc(void (*destructor)(void *)) {
    struct lkl_tls_key *key = ucalloc(1, sizeof(*key));
    if (key) {
        key->destructor = destructor;
        atomic_init(&key->references, 1);
    }
    return key;
}

void aether_lkl_tls_free(struct lkl_tls_key *key) {
    atomic_store(&key->deleted, true);
    drop_key(key);
}

int aether_lkl_tls_set(struct lkl_tls_key *key, void *data) {
    struct host_thread *self = current();
    struct tls_value **link = &self->values;
    while (*link && (*link)->key != key)
        link = &(*link)->next;
    if (*link) {
        struct tls_value *value = *link;
        if (data)
            value->value = data;
        else {
            *link = value->next;
            drop_key(key);
            ufree(value);
        }
    } else if (data) {
        struct tls_value *value = umalloc(sizeof(*value));
        if (!value)
            return -1;
        atomic_fetch_add(&key->references, 1);
        *value = (struct tls_value){.key = key, .value = data};
        *link = value;
    }
    return 0;
}

void *aether_lkl_tls_get(struct lkl_tls_key *key) {
    for (struct tls_value *v = current()->values; v; v = v->next)
        if (v->key == key)
            return v->value;
    return NULL;
}

static void reclaim(struct host_thread *thread) {
    /* The exiting thread still uses its stack between its last wake and the
     * exit syscall. Kernel death is the handoff for unmapping that stack. */
    struct aether_thread_info info;
    for (;;) {
        if (aether_thread_info(thread->handle, &info) != AETHER_OK)
            aether_lkl_panic();
        if (info.state == AETHER_THREAD_DEAD)
            break;
        (void)aether_yield();
    }
    (void)aether_destroy_handle(thread->handle);
    aether_lkl_page_free(thread->stack, thread->stack_size);
    ufree(thread);
}

static void reap(void *unused) {
    (void)unused;
    for (;;) {
        ulock_lock(&retire_lock);
        struct host_thread *list = retired;
        retired = NULL;
        unsigned int seq = atomic_load(&retire_sequence);
        ulock_unlock(&retire_lock);
        if (!list)
            (void)aether_futex_wait((const uint32_t *)&retire_sequence, seq,
                                    AETHER_WAIT_FOREVER);
        while (list) {
            struct host_thread *next = list->next;
            reclaim(list);
            list = next;
        }
    }
}

void aether_lkl_thread_exit(void) {
    struct host_thread *self = current();
    while (self->values) {
        struct tls_value *value = self->values;
        self->values = value->next;
        struct lkl_tls_key *key = value->key;
        if (!atomic_load(&key->deleted) && key->destructor)
            key->destructor(value->value);
        drop_key(key);
        ufree(value);
    }
    if (self->detached) {
        ulock_lock(&retire_lock);
        self->next = retired;
        retired = self;
        atomic_fetch_add(&retire_sequence, 1);
        ulock_unlock(&retire_lock);
        (void)aether_futex_wake((const uint32_t *)&retire_sequence, 1);
    } else {
        atomic_store(&self->finished, 1);
        (void)aether_futex_wake((const uint32_t *)&self->finished, 1);
    }
    aether_thread_exit(0);
}

static void entry(struct host_thread *thread) {
    thread->function(thread->argument);
    aether_lkl_thread_exit();
}

lkl_thread_t aether_lkl_thread_create(void (*fn)(void *), void *arg) {
    struct host_thread *thread = ucalloc(1, sizeof(*thread));
    if (!thread)
        return 0;
    thread->stack = aether_lkl_page_alloc(STACK_BYTES);
    thread->stack_size = STACK_BYTES;
    thread->function = fn;
    thread->argument = arg;
    if (thread->stack) {
        int64_t result = aether_thread_create(&(struct aether_thread_options){
            .entry = (uintptr_t)entry,
            .argument = (uintptr_t)thread,
            .stack = aether_thread_entry_stack((uintptr_t)thread->stack +
                                               STACK_BYTES),
            .tls = (uintptr_t)thread,
            .cpu = AETHER_CPU_ANY});
        if (result > 0) {
            thread->handle = (aether_handle_t)result;
            if (aether_unblock_thread(thread->handle) == AETHER_OK)
                return (lkl_thread_t)(uintptr_t)thread;
            (void)aether_stop_thread(thread->handle, 0);
            (void)aether_destroy_handle(thread->handle);
        }
        aether_lkl_page_free(thread->stack, STACK_BYTES);
    }
    ufree(thread);
    return 0;
}

void aether_lkl_thread_detach(void) {
    struct host_thread *thread = current();
    ulock_lock(&retire_lock);
    if (!reaper_started)
        reaper_started = aether_lkl_thread_create(reap, NULL) != 0;
    if (!reaper_started)
        aether_lkl_panic();
    thread->detached = true;
    ulock_unlock(&retire_lock);
}

int aether_lkl_thread_join(lkl_thread_t id) {
    struct host_thread *thread = (void *)(uintptr_t)id;
    if (!thread || thread == current())
        return -1;
    while (!atomic_load(&thread->finished))
        (void)aether_futex_wait((const uint32_t *)&thread->finished, 0,
                                AETHER_WAIT_FOREVER);
    reclaim(thread);
    return 0;
}

lkl_thread_t aether_lkl_thread_self(void) {
    return (lkl_thread_t)(uintptr_t)current();
}

int aether_lkl_thread_equal(lkl_thread_t a, lkl_thread_t b) { return a == b; }

void *aether_lkl_thread_context(void) { return current()->context; }

void aether_lkl_thread_set_context(void *context) {
    current()->context = context;
}

void *aether_lkl_thread_stack(lkl_ulong_t *size) {
    struct host_thread *self = current();
    if (size)
        *size = self->stack_size;
    return self->stack;
}
