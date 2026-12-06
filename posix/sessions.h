#ifndef POSIX_SESSIONS_H
#define POSIX_SESSIONS_H

#include <aether/lock.h>
#include <aether/string.h>
#include <aether/umalloc.h>

/* The requests a service has taken and not finished. */

/* What every session begins with. */
struct session_link {
    struct session_link *next;
    struct session_link *previous;
    struct session_link *free_next;
    /* How many threads are using this session. */
    uint32_t holders;
    size_t id;
};

struct session_pool {
    /* Guards the lists, the table and the counters below. */
    struct ulock lock;
    struct session_link *live;
    struct session_link *free;
    struct session_link **table;
    size_t table_capacity;
    _Atomic size_t next_id;
    /* The largest id that may be handed out, which is the width of the field
     * in a tag that carries one. See `tag_for` in `posix/pipe.c`. */
    size_t id_limit;
    size_t element_size;
    size_t chunk;
    /* The size to make the table once, when the ids a pool hands out are
     * bounded and the table can be made large enough the first time. */
    size_t table_ceiling;
    size_t live_count;
};

/* How many sessions a chunk holds. */
#define SESSION_CHUNK 64U

/* Make a chunk of sessions and put them on the free list. */
static inline bool session_pool_grow(struct session_pool *pool) {
    size_t next = atomic_load_explicit(&pool->next_id, memory_order_relaxed);
    if (next >= pool->id_limit)
        return false;
    size_t count = pool->chunk;
    /* Large process records must not commit several unused records at once. */
    if (count > 1 && pool->element_size > 4096 / count)
        count = pool->element_size < 4096 ? 4096 / pool->element_size : 1;
    if (count > pool->id_limit - next)
        count = pool->id_limit - next;
    if (next + count > pool->table_capacity) {
        size_t capacity = pool->table_capacity != 0 ? pool->table_capacity : 64;
        while (capacity < next + count)
            capacity *= 2;
        /* A pool that knows how far its ids reach has its table made that
         * large once and never grown again: see `table_ceiling`. */
        if (capacity < pool->table_ceiling)
            capacity = pool->table_ceiling;
        struct session_link **table =
            urealloc(pool->table, capacity * sizeof(*table));
        if (table == NULL)
            return false;
        memset(table + pool->table_capacity, 0,
               (capacity - pool->table_capacity) * sizeof(*table));
        pool->table = table;
        pool->table_capacity = capacity;
    }
    unsigned char *block = umalloc(count * pool->element_size);
    if (block == NULL)
        return false;
    for (size_t index = 0; index < count; ++index) {
        struct session_link *link =
            (struct session_link *)(void *)(block + index * pool->element_size);
        memset(link, 0, pool->element_size);
        link->id = next + index;
        link->free_next = pool->free;
        pool->free = link;
        pool->table[link->id] = link;
    }
    atomic_store_explicit(&pool->next_id, next + count, memory_order_release);
    return true;
}

static inline void session_pool_init(struct session_pool *pool,
                                     size_t element_size, size_t id_limit) {
    ulock_init(&pool->lock);
    pool->live = NULL;
    pool->free = NULL;
    pool->table = NULL;
    pool->table_capacity = 0;
    atomic_store_explicit(&pool->next_id, 0, memory_order_relaxed);
    pool->id_limit = id_limit;
    pool->element_size = element_size;
    pool->chunk = SESSION_CHUNK;
    pool->live_count = 0;
}

/* A session of the pool's kind, zeroed and on the list of live ones, or NULL
 * when the id space is exhausted or the kernel would not give more memory. */
static inline void *session_pool_acquire_locked(struct session_pool *pool,
                                                size_t *id) {
    if (pool->free == NULL && !session_pool_grow(pool))
        return NULL;
    struct session_link *link = pool->free;
    pool->free = link->free_next;
    link->free_next = NULL;
    link->previous = NULL;
    link->holders = 1;
    link->next = pool->live;
    if (pool->live != NULL)
        pool->live->previous = link;
    pool->live = link;
    ++pool->live_count;
    *id = link->id;
    return link;
}

/* Take a session off the list of live ones and put it on the free list, with
 * everything after the link cleared: a session that is free is one whose fields
 * say nothing, which is what makes a stale pointer to it harmless. */
static inline void session_pool_release_locked(struct session_pool *pool,
                                               void *element) {
    struct session_link *link = element;
    if (link->previous != NULL)
        link->previous->next = link->next;
    else
        pool->live = link->next;
    if (link->next != NULL)
        link->next->previous = link->previous;
    --pool->live_count;
    link->next = NULL;
    link->previous = NULL;
    /* The caller's reference is gone; the session is nobody's owner's now. */
    if (--link->holders == 0) {
        memset((unsigned char *)link + sizeof(*link), 0,
               pool->element_size - sizeof(*link));
        link->free_next = pool->free;
        pool->free = link;
    }
}

/* Take a reference to a session a search handed back, so that it is still
 * there to be read after the search's lock is given up. */
static inline void *session_pool_hold_locked(struct session_pool *pool,
                                             const void *element) {
    (void)pool;
    if (element != NULL)
        ((struct session_link *)(void *)element)->holders += 1;
    return (void *)element;
}

/* Table slots survive removal. Only members of the live list can be found
 * by id, even when an existing holder still pins a detached record. */
static inline void *session_pool_find_locked(struct session_pool *pool,
                                             size_t id) {
    struct session_link *link =
        id < pool->table_capacity ? pool->table[id] : NULL;
    return link != NULL && (link->previous != NULL || pool->live == link)
               ? link
               : NULL;
}

/* The three a caller uses when it is not already inside the pool. */
static inline void *session_pool_acquire(struct session_pool *pool,
                                         size_t *id) {
    ulock_lock(&pool->lock);
    void *element = session_pool_acquire_locked(pool, id);
    ulock_unlock(&pool->lock);
    return element;
}

static inline void session_pool_release(struct session_pool *pool,
                                        void *element) {
    ulock_lock(&pool->lock);
    session_pool_release_locked(pool, element);
    ulock_unlock(&pool->lock);
}

/* The same, held. */
static inline void *session_pool_find(struct session_pool *pool, size_t id) {
    ulock_lock(&pool->lock);
    void *element = session_pool_find_locked(pool, id);
    session_pool_hold_locked(pool, element);
    ulock_unlock(&pool->lock);
    return element;
}

/* Keep a session a search handed back, and let it go again. */
static inline void *session_pool_hold(struct session_pool *pool,
                                      const void *element) {
    if (element == NULL)
        return NULL;
    ulock_lock(&pool->lock);
    session_pool_hold_locked(pool, element);
    ulock_unlock(&pool->lock);
    return (void *)element;
}

static inline void session_pool_put(struct session_pool *pool,
                                    const void *element) {
    struct session_link *link = (struct session_link *)(void *)element;
    if (link == NULL)
        return;
    ulock_lock(&pool->lock);
    if (--link->holders == 0) {
        memset((unsigned char *)link + sizeof(*link), 0,
               pool->element_size - sizeof(*link));
        link->free_next = pool->free;
        pool->free = link;
    }
    ulock_unlock(&pool->lock);
}

/* Every live session `accept` says yes to, taken under the pool's lock and
 * copied into an array the caller owns. */
static inline void **session_pool_collect(struct session_pool *pool,
                                          bool (*accept)(const void *element,
                                                         void *context),
                                          void *context, size_t *count) {
    *count = 0;
    ulock_lock(&pool->lock);
    size_t matching = 0;
    for (struct session_link *link = pool->live; link != NULL;
         link = link->next)
        if (accept(link, context))
            ++matching;
    if (matching == 0) {
        ulock_unlock(&pool->lock);
        return NULL;
    }
    /* The count and the copying are the same walk twice rather than a growing
     * array, because the first pass is under the lock either way and a second
     * walk of the same length costs less than an array that reallocates. */
    void **taken = umalloc(matching * sizeof(*taken));
    if (taken == NULL) {
        /* No room for the list. */
        ulock_unlock(&pool->lock);
        return NULL;
    }
    size_t used = 0;
    for (struct session_link *link = pool->live; link != NULL;
         link = link->next) {
        if (!accept(link, context))
            continue;
        session_pool_hold_locked(pool, link);
        taken[used++] = link;
    }
    ulock_unlock(&pool->lock);
    *count = used;
    return taken;
}

#endif
