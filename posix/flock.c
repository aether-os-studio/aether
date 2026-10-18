#include "flock.h"
#include "nodes.h"
#include "vfs.h"
#include <aether/umalloc.h>

/* The locks the machine is holding, one table for the whole machine rather than
 * one per process, because what a lock is about is a file and a file does not
 * know which process is looking at it. */
struct posix_lock {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_description *owner;
    /* The file, as its filesystem numbers it, and the filesystem it is a
     * number in -- see `identity` below for why it takes both. */
    uint64_t inode;
    const void *filesystem;
    bool exclusive;
};

/* The locks that are held, in a pool rather than a table of fixed length. */
#define LOCK_CHUNK 32U
static struct session_pool lock_pool = {.live = NULL,
                                        .free = NULL,
                                        .table = NULL,
                                        .table_capacity = 0,
                                        .next_id = 0,
                                        .id_limit = (size_t)-1,
                                        .element_size =
                                            sizeof(struct posix_lock),
                                        .chunk = LOCK_CHUNK,
                                        .live_count = 0};

/* Which file a lock is held on. */
static void identity(const struct posix_description *description,
                     uint64_t *inode, const void **filesystem) {
    void *context;
    *filesystem = posix_vfs_owner(description->entry.identifier, &context);
    *inode = description->entry.identifier;
}

/* The lock this description holds on the file, or NULL when it holds none. */
static struct posix_lock *find_locked(struct posix_description *description,
                                      uint64_t inode, const void *filesystem) {
    for (struct session_link *link = lock_pool.live; link != NULL;
         link = link->next) {
        struct posix_lock *held = (struct posix_lock *)link;
        if (held->owner == description && held->inode == inode &&
            held->filesystem == filesystem)
            return held;
    }
    return NULL;
}

void posix_flock_forget(struct posix_description *description) {
    /* The next link is read before the release, because releasing is what takes
     * the one being looked at off the list; and the walk holds the lock for its
     * length, so the release is the locked one. */
    ulock_lock(&lock_pool.lock);
    for (struct session_link *link = lock_pool.live; link != NULL;) {
        struct session_link *next = link->next;
        struct posix_lock *held = (struct posix_lock *)link;
        if (held->owner == description)
            session_pool_release_locked(&lock_pool, held);
        link = next;
    }
    ulock_unlock(&lock_pool.lock);
}

int posix_flock(struct posix_process *process, uint32_t descriptor,
                uint64_t operation) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    uint64_t wanted = operation & ~(uint64_t)AETHER_POSIX_LOCK_NB;
    /* Unlocking is the one thing here that cannot fail. */
    if ((wanted & AETHER_POSIX_LOCK_UN) != 0) {
        uint64_t inode;
        const void *filesystem;
        identity(description, &inode, &filesystem);
        ulock_lock(&lock_pool.lock);
        struct posix_lock *entry = find_locked(description, inode, filesystem);
        if (entry != NULL)
            session_pool_release_locked(&lock_pool, entry);
        ulock_unlock(&lock_pool.lock);
        return AETHER_OK;
    }
    if (wanted != AETHER_POSIX_LOCK_SH && wanted != AETHER_POSIX_LOCK_EX)
        return AETHER_INVALID;
    bool exclusive = wanted == AETHER_POSIX_LOCK_EX;
    uint64_t inode;
    const void *filesystem;
    identity(description, &inode, &filesystem);
    ulock_lock(&lock_pool.lock);
    for (struct session_link *link = lock_pool.live; link != NULL;
         link = link->next) {
        const struct posix_lock *held = (const struct posix_lock *)link;
        /* Every lock on the list is held, so there is no free entry to skip:
         * a released one is not on the list at all. */
        if (held->owner == description || held->inode != inode ||
            held->filesystem != filesystem)
            continue;
        /* Two exclusive locks cannot share a file, and neither can an exclusive
         * and a shared one. */
        if (!held->exclusive && !exclusive)
            continue;
        /* A lock that cannot be taken is reported the same way whether or not
         * LOCK_NB was asked for, and that is a departure from Linux, which
         * would put a caller that did not ask for LOCK_NB to sleep until the
         * file was free. */
        ulock_unlock(&lock_pool.lock);
        return AETHER_POSIX_WOULD_BLOCK;
    }
    /* This description's own entry, if it has one: a lock that is already held
     * is converted rather than taken again, which is what makes LOCK_SH after
     * LOCK_EX a downgrade instead of a deadlock against itself. */
    struct posix_lock *entry = find_locked(description, inode, filesystem);
    if (entry != NULL) {
        entry->exclusive = exclusive;
        ulock_unlock(&lock_pool.lock);
        return AETHER_OK;
    }
    ulock_unlock(&lock_pool.lock);
    size_t id = 0;
    struct posix_lock *taken = session_pool_acquire(&lock_pool, &id);
    if (taken == NULL)
        return AETHER_LIMIT;
    /* The link the pool put in is the pool's, so it is put back over the copy
     * rather than being written over by it. */
    struct session_link link = taken->link;
    *taken = (struct posix_lock){.owner = description,
                                 .inode = inode,
                                 .filesystem = filesystem,
                                 .exclusive = exclusive};
    taken->link = link;
    return AETHER_OK;
}

struct record_lock {
    struct record_lock *next;
    struct posix_process *owner;
    const struct posix_description *description;
    const void *filesystem;
    uint64_t inode;
    uint64_t first;
    uint64_t last; /* Inclusive, INT64_MAX for a lock through future EOF. */
    uint32_t type;
};

static struct ulock record_mutex;
static struct record_lock *records;

static bool same_file(const struct record_lock *lock, uint64_t inode,
                      const void *filesystem) {
    return lock->inode == inode && lock->filesystem == filesystem;
}

void posix_record_forget(struct posix_process *process,
                         const struct posix_description *description) {
    uint64_t inode;
    const void *filesystem;
    identity(description, &inode, &filesystem);
    ulock_lock(&record_mutex);
    for (struct record_lock **at = &records; *at != NULL;) {
        struct record_lock *lock = *at;
        if ((process != NULL ? lock->owner == process
                             : lock->description == description) &&
            same_file(lock, inode, filesystem)) {
            *at = lock->next;
            ufree(lock);
        } else {
            at = &lock->next;
        }
    }
    ulock_unlock(&record_mutex);
}

/* Prepare the replacement before touching the live list: allocation failure
 * must leave the caller's existing locks intact, including split ranges. */
static bool record_add(struct record_lock **list,
                       const struct record_lock *shape, uint64_t first,
                       uint64_t last) {
    struct record_lock *copy = umalloc(sizeof(*copy));
    if (copy == NULL)
        return false;
    *copy = *shape;
    copy->first = first;
    copy->last = last;
    copy->next = *list;
    *list = copy;
    return true;
}

int posix_record_lock(struct posix_process *process,
                      struct aether_posix_control *control) {
    uint64_t *args = control->arguments;
    if (args[0] >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[args[0]].description;
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    bool query = (args[1] & AETHER_POSIX_RECORD_QUERY) != 0;
    bool ofd = (args[1] & AETHER_POSIX_RECORD_OFD) != 0;
    if ((args[1] &
         ~(uint64_t)(AETHER_POSIX_RECORD_QUERY | AETHER_POSIX_RECORD_OFD)) ||
        args[2] > AETHER_POSIX_RECORD_UNLOCK || args[3] > 2 ||
        (query && args[2] == AETHER_POSIX_RECORD_UNLOCK))
        return AETHER_INVALID;
    if (!description->file || (description->entry.mode & 0170000U) != 0100000U)
        return AETHER_BAD_HANDLE;
    uint32_t type = (uint32_t)args[2];
    if (!query && ((type == AETHER_POSIX_RECORD_READ &&
                    (description->status & AETHER_POSIX_READ) == 0) ||
                   (type == AETHER_POSIX_RECORD_WRITE &&
                    (description->status & AETHER_POSIX_WRITE) == 0)))
        return AETHER_BAD_HANDLE;

    uint64_t size = description->entry.size;
    if (args[3] == 2) {
        struct aether_archive_entry entry = description->entry;
        int result = AETHER_OK;
        if (description->kind == POSIX_DESCRIPTION_MEMFD)
            entry.size = description->memfd->length;
        else if (posix_nodes_owns(entry.identifier))
            result = posix_nodes_refresh(entry.identifier, &entry);
        else if (description->filesystem != NULL &&
                 description->filesystem->stat != NULL)
            result = description->filesystem->stat(
                description->filesystem_context, entry.identifier, &entry);
        if (result != AETHER_OK)
            return result;
        size = entry.size;
    }
    uint64_t base = args[3] == 0   ? 0
                    : args[3] == 1 ? description->offset
                                   : size;
    int64_t start, length = (int64_t)args[5];
    if (base > INT64_MAX ||
        __builtin_add_overflow((int64_t)base, (int64_t)args[4], &start) ||
        start < 0)
        return AETHER_INVALID;
    uint64_t first = (uint64_t)start, last = INT64_MAX;
    if (length > 0) {
        int64_t end;
        if (__builtin_add_overflow(start, length - 1, &end))
            return AETHER_INVALID;
        last = (uint64_t)end;
    } else if (length < 0) {
        int64_t begin;
        if (__builtin_add_overflow(start, length, &begin) || begin < 0 ||
            start == 0)
            return AETHER_INVALID;
        first = (uint64_t)begin;
        last = (uint64_t)start - 1;
    }
    uint64_t inode;
    const void *filesystem;
    identity(description, &inode, &filesystem);
    struct posix_process *owner = ofd ? NULL : process;
    const struct posix_description *lock_description = ofd ? description : NULL;
    ulock_lock(&record_mutex);
    if (type != AETHER_POSIX_RECORD_UNLOCK) {
        for (struct record_lock *lock = records; lock != NULL;
             lock = lock->next) {
            if ((lock->owner == owner &&
                 lock->description == lock_description) ||
                !same_file(lock, inode, filesystem) || lock->last < first ||
                lock->first > last ||
                (type == AETHER_POSIX_RECORD_READ &&
                 lock->type == AETHER_POSIX_RECORD_READ))
                continue;
            if (query) {
                args[2] = lock->type;
                args[3] = lock->first;
                args[4] =
                    lock->last == INT64_MAX ? 0 : lock->last - lock->first + 1;
                args[5] = lock->owner != NULL ? lock->owner->pid : UINT64_MAX;
                ulock_unlock(&record_mutex);
                return AETHER_OK;
            }
            ulock_unlock(&record_mutex);
            return AETHER_POSIX_WOULD_BLOCK;
        }
    }
    if (query) {
        args[2] = AETHER_POSIX_RECORD_UNLOCK;
        ulock_unlock(&record_mutex);
        return AETHER_OK;
    }
    struct record_lock *replacement = NULL;
    struct record_lock shape = {.owner = owner,
                                .description = lock_description,
                                .filesystem = filesystem,
                                .inode = inode,
                                .type = type};
    bool ready = type == AETHER_POSIX_RECORD_UNLOCK ||
                 record_add(&replacement, &shape, first, last);
    for (struct record_lock *lock = records; ready && lock != NULL;
         lock = lock->next) {
        if (lock->owner != owner || lock->description != lock_description ||
            !same_file(lock, inode, filesystem))
            continue;
        if (lock->last < first || lock->first > last) {
            ready = record_add(&replacement, lock, lock->first, lock->last);
            continue;
        }
        if (lock->first < first)
            ready = record_add(&replacement, lock, lock->first, first - 1);
        if (ready && lock->last > last)
            ready = record_add(&replacement, lock, last + 1, lock->last);
    }
    if (ready) {
        /* Keep adjacent regions of the same type as one lock, so GETLK returns
         * the entire conflicting range after extensions or conversions. */
        for (struct record_lock *lock = replacement; lock != NULL;
             lock = lock->next) {
            for (struct record_lock **at = &lock->next; *at != NULL;) {
                struct record_lock *other = *at;
                if (lock->type == other->type &&
                    lock->first <= other->last + 1 &&
                    other->first <= lock->last + 1) {
                    if (other->first < lock->first)
                        lock->first = other->first;
                    if (other->last > lock->last)
                        lock->last = other->last;
                    *at = other->next;
                    ufree(other);
                    at = &lock->next;
                } else {
                    at = &other->next;
                }
            }
        }
        for (struct record_lock **at = &records; *at != NULL;) {
            struct record_lock *lock = *at;
            if (lock->owner == owner && lock->description == lock_description &&
                same_file(lock, inode, filesystem)) {
                *at = lock->next;
                ufree(lock);
            } else {
                at = &lock->next;
            }
        }
    }
    while (replacement != NULL) {
        struct record_lock *next = replacement->next;
        if (ready) {
            replacement->next = records;
            records = replacement;
        } else {
            ufree(replacement);
        }
        replacement = next;
    }
    ulock_unlock(&record_mutex);
    return ready ? AETHER_OK : AETHER_LIMIT;
}
