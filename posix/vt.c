#include "vt.h"

/* The terminals, in the pool the header describes. */
struct session_pool posix_vt_pool;

/* The one being looked at. */
static uint32_t active = 1;

/* The terminal a number names, or null when no terminal does. */
static struct posix_vt *terminal(uint32_t number) {
    if (number < 1)
        return NULL;
    ulock_lock(&posix_vt_pool.lock);
    struct posix_vt *vt =
        (struct posix_vt *)session_pool_find_locked(&posix_vt_pool, number - 1);
    ulock_unlock(&posix_vt_pool.lock);
    return vt;
}

void posix_vt_init(void) {
    session_pool_init(&posix_vt_pool, sizeof(struct posix_vt),
                      AETHER_POSIX_VT_LIMIT);
    active = 1;
    /* What each terminal *is* comes from the pool and not from here: a
     * terminal's number is the room it was given, so the only thing this loop
     * decides is how many of them there are. */
    for (uint32_t made = 0; made < AETHER_POSIX_VT_LIMIT; ++made) {
        /* The slot is the pool's to name and this loop has no use for it: a
         * terminal's number is worked out from the room whenever it is asked
         * for, so the room it was given need not be remembered here. */
        size_t slot = 0;
        struct posix_vt *vt = session_pool_acquire(&posix_vt_pool, &slot);
        (void)slot;
        /* A pool that will not grow is one `umalloc` would not give memory to,
         * and there is nothing this server can do about that but keep the
         * terminals it has. */
        if (vt == NULL)
            break;
        vt->graphics = false;
        vt->owner = 0;
    }
}

bool posix_vt_valid(uint32_t number) { return terminal(number) != NULL; }

uint32_t posix_vt_active(void) { return active; }

/* The pool counts in `size_t` and a terminal is named by a number that has to
 * fit in the word the ABI carries it in. */
uint32_t posix_vt_count(void) {
    ulock_lock(&posix_vt_pool.lock);
    uint32_t count = (uint32_t)posix_vt_pool.live_count;
    ulock_unlock(&posix_vt_pool.lock);
    return count;
}

/* Which terminals are taken over, as a bit per number, with the pool's lock
 * held by the caller. */
static uint64_t taken_locked(void) {
    uint64_t taken = 0;
    for (struct session_link *link = posix_vt_pool.live; link != NULL;
         link = link->next) {
        const struct posix_vt *vt = (const struct posix_vt *)link;
        if (vt->graphics)
            taken |= UINT64_C(1) << vt->link.id;
    }
    return taken;
}

uint64_t posix_vt_taken(void) {
    ulock_lock(&posix_vt_pool.lock);
    uint64_t taken = taken_locked();
    ulock_unlock(&posix_vt_pool.lock);
    return taken;
}

uint32_t posix_vt_free(void) {
    /* The live list is in no order, so the lowest number is found by looking at
     * all of them rather than by taking the one at the front. */
    ulock_lock(&posix_vt_pool.lock);
    uint64_t taken = taken_locked();
    uint32_t count = (uint32_t)posix_vt_pool.live_count;
    ulock_unlock(&posix_vt_pool.lock);
    for (uint32_t number = 1; number <= count; ++number)
        if ((taken & (UINT64_C(1) << (number - 1U))) == 0)
            return number;
    return 0;
}

void posix_vt_activate(uint32_t number) {
    if (posix_vt_valid(number))
        active = number;
}

uint32_t posix_vt_mode(uint32_t number) {
    struct posix_vt *vt = terminal(number);
    if (vt == NULL || !vt->graphics)
        return AETHER_POSIX_VT_TEXT;
    return AETHER_POSIX_VT_GRAPHICS;
}

void posix_vt_set_mode(uint32_t number, uint32_t mode, uint32_t owner) {
    struct posix_vt *vt = terminal(number);
    if (vt == NULL)
        return;
    /* Taken over, it belongs to whoever asked; given back, it belongs to
     * nobody. */
    vt->graphics = mode == AETHER_POSIX_VT_GRAPHICS;
    vt->owner = vt->graphics ? owner : 0;
}

void posix_vt_exit(struct posix_process *process) {
    if (process == NULL || process->pid == 0)
        return;
    /* Giving a terminal back is a write to it, so it is done with the pool's
     * lock held rather than through a pointer that was found under it and then
     * written after it went back. */
    ulock_lock(&posix_vt_pool.lock);
    for (struct session_link *link = posix_vt_pool.live; link != NULL;
         link = link->next) {
        struct posix_vt *vt = (struct posix_vt *)link;
        if (vt->graphics && vt->owner == process->pid) {
            vt->graphics = false;
            vt->owner = 0;
        }
    }
    ulock_unlock(&posix_vt_pool.lock);
}
