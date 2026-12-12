#include "inotify.h"
#include "pipe.h"
#include <aether/info.h>
#include <aether/posix.h>
#include <aether/string.h>

/* What an instance is: the end the server writes into, the end the program
 * holds, and the number the next watch is to be given. */
struct posix_inotify {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_pipe_end *reader;
    struct posix_pipe_end *source;
    uint32_t uid;
    uint32_t next_watch;
    /* Whether an event was dropped because the reader had not caught up. */
    bool overflowed;
};

/* A name being watched. */
struct posix_inotify_watch {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    /* The instance that is watching, held as the instance itself rather than as
     * a number, because an instance's room never moves while it is live and a
     * watch never outlives the instance it belongs to -- the two go together
     * when either does. */
    struct posix_inotify *instance;
    uint32_t number;
    uint32_t mask;
    char path[AETHER_POSIX_PATH_MAX];
};

/* The instances and the names being watched, in pools rather than tables of
 * fixed length. */
#define INOTIFY_CHUNK 16U
#define INOTIFY_WATCH_CHUNK 8U
static struct session_pool instance_pool = {.live = NULL,
                                            .free = NULL,
                                            .table = NULL,
                                            .table_capacity = 0,
                                            .next_id = 0,
                                            .id_limit = (size_t)-1,
                                            .element_size =
                                                sizeof(struct posix_inotify),
                                            .chunk = INOTIFY_CHUNK,
                                            .live_count = 0};
static struct session_pool watch_pool = {.live = NULL,
                                         .free = NULL,
                                         .table = NULL,
                                         .table_capacity = 0,
                                         .next_id = 0,
                                         .id_limit = (size_t)-1,
                                         .element_size =
                                             sizeof(struct posix_inotify_watch),
                                         .chunk = INOTIFY_WATCH_CHUNK,
                                         .live_count = 0};

size_t posix_inotify_watch_limit(void) {
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return 0;
    /* Budget one percent of physical memory per user for watch records. */
    uint64_t count = info.total_pages * info.page_size / 100U /
                     sizeof(struct posix_inotify_watch);
    return count < INT32_MAX ? (size_t)count : INT32_MAX;
}

/* Every path has room for the bytes of its name and the record that carries it,
 * and a name that does not fit is not one this system has: the file layer
 * refuses a name longer than AETHER_POSIX_PATH_MAX before anything here sees
 * it. */
struct inotify_record {
    struct aether_posix_inotify_event event;
    char name[AETHER_POSIX_NAME_MAX];
};

/* What a record takes up: the header and the name, with the name padded so that
 * the next record begins where the machine wants one to. */
#define RECORD_ALIGNMENT 4U
static size_t record_size(size_t name_length) {
    size_t size = sizeof(struct aether_posix_inotify_event) + name_length;
    return (size + RECORD_ALIGNMENT - 1) & ~(size_t)(RECORD_ALIGNMENT - 1);
}

/* An instance lives while the end the program holds is open. */
static bool instance_live(const struct posix_inotify *instance) {
    return instance->reader != NULL && instance->reader->open;
}

static void instance_dispose(struct posix_inotify *instance) {
    /* The watches of this instance go with it, because a watch with nothing
     * watching is a name nothing is watching for. */
    ulock_lock(&watch_pool.lock);
    for (struct session_link *link = watch_pool.live; link != NULL;) {
        struct session_link *next = link->next;
        struct posix_inotify_watch *watch = (struct posix_inotify_watch *)link;
        if (watch->instance == instance)
            session_pool_release_locked(&watch_pool, watch);
        link = next;
    }
    ulock_unlock(&watch_pool.lock);
    /* The end the server held goes with it, which is what lets the stream be
     * collected: both of its ends are now closed and nothing is reading. */
    if (instance->source != NULL)
        posix_pipe_close(instance->source);
}

/* Forget the instances that are over, so that the room they take can be used
 * again. */
static void sweep(void) {
    /* One at a time rather than a walk that disposes as it goes: disposing is
     * what takes an instance off the list being walked, and it also gives back
     * watches and closes a pipe -- work that cannot be done with the pool's
     * lock held and that would leave the walk holding a pointer it is about to
     * invalidate. */
    for (;;) {
        ulock_lock(&instance_pool.lock);
        struct posix_inotify *dead = NULL;
        for (struct session_link *link = instance_pool.live; link != NULL;
             link = link->next) {
            struct posix_inotify *instance = (struct posix_inotify *)link;
            /* An instance with no reader yet is one being *made* and not one
             * that is over. */
            if (instance->reader == NULL)
                continue;
            if (link->holders == 1 && !instance_live(instance)) {
                dead = instance;
                session_pool_hold_locked(&instance_pool, dead);
                session_pool_release_locked(&instance_pool, dead);
                break;
            }
        }
        ulock_unlock(&instance_pool.lock);
        if (dead == NULL)
            return;
        instance_dispose(dead);
        session_pool_put(&instance_pool, dead);
    }
}

int posix_inotify_create(struct posix_process *process, uint32_t status,
                         uint32_t flags, uint32_t *descriptor) {
    if (descriptor == NULL)
        return AETHER_INVALID;
    sweep();
    struct posix_pipe_end *reader = NULL;
    struct posix_pipe_end *source = NULL;
    uint32_t number = 0;
    int result = posix_pipe_serve(process, status, flags, &source, &number);
    if (result != AETHER_OK)
        return result;
    /* The end the program was given is the one the descriptor points at; the
     * descriptor is what the request named, so this is where the two are tied
     * together. */
    reader = process->descriptors[number].description->pipe;
    /* The room is taken last, once nothing that can fail is left to do, so an
     * instance that was never made does not hold its slot; a slot that could
     * not be taken leaves the stream to be closed, which is what collects it.
     */
    size_t id = 0;
    ulock_lock(&instance_pool.lock);
    struct posix_inotify *instance =
        session_pool_acquire_locked(&instance_pool, &id);
    if (instance == NULL) {
        ulock_unlock(&instance_pool.lock);
        (void)posix_close_fd(process, number);
        posix_pipe_close(source);
        return AETHER_LIMIT;
    }
    instance->reader = reader;
    instance->source = source;
    instance->uid = process->euid;
    instance->next_watch = 1;
    ulock_unlock(&instance_pool.lock);
    *descriptor = number;
    return AETHER_OK;
}

struct posix_inotify *
posix_inotify_instance(const struct posix_process *process,
                       uint64_t descriptor) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return NULL;
    const struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->pipe == NULL)
        return NULL;
    /* The instance is held for the caller, because the lock that found it is
     * given back as this returns and the sweep can dispose of an instance whose
     * program has ended at any moment. */
    ulock_lock(&instance_pool.lock);
    for (struct session_link *link = instance_pool.live; link != NULL;
         link = link->next) {
        struct posix_inotify *instance = (struct posix_inotify *)link;
        if (instance->reader == description->pipe) {
            session_pool_hold_locked(&instance_pool, instance);
            ulock_unlock(&instance_pool.lock);
            return instance;
        }
    }
    ulock_unlock(&instance_pool.lock);
    return NULL;
}

void posix_inotify_release(struct posix_inotify *instance) {
    session_pool_put(&instance_pool, instance);
}

/* The record of one event, written whole into `record`. */
static size_t make_record(struct inotify_record *record, int32_t watch,
                          uint32_t mask, const char *name) {
    size_t used = 0;
    if (name != NULL) {
        used = strlen(name);
        if (used >= sizeof(record->name))
            used = sizeof(record->name) - 1;
        memcpy(record->name, name, used);
        record->name[used++] = 0;
    }
    /* What the record says its name is long is the name and the room after it,
     * because that is what a reader steps by: a program walks these with
     * `sizeof(struct inotify_event) + len`, so the two have to add up to where
     * the next record starts. */
    size_t padded =
        record_size(used) - sizeof(struct aether_posix_inotify_event);
    for (size_t index = used; index < padded; ++index)
        record->name[index] = 0;
    record->event = (struct aether_posix_inotify_event){
        .watch = watch, .mask = mask, .cookie = 0, .length = (uint32_t)padded};
    return record_size(used);
}

/* Put a record on the stream an instance reads, and say whether it fitted. */
static bool report(struct posix_inotify *instance, int32_t watch, uint32_t mask,
                   const char *name) {
    if (!instance_live(instance))
        return false;
    struct inotify_record record;
    size_t size = make_record(&record, watch, mask, name);
    if (instance->overflowed && mask != AETHER_POSIX_IN_Q_OVERFLOW) {
        struct inotify_record lost;
        size_t lost_size =
            make_record(&lost, -1, AETHER_POSIX_IN_Q_OVERFLOW, NULL);
        if (!posix_pipe_inject(instance->source, &lost, lost_size))
            return false;
        instance->overflowed = false;
    }
    if (!posix_pipe_inject(instance->source, &record, size)) {
        instance->overflowed = true;
        return false;
    }
    return true;
}

int posix_inotify_watch(struct posix_inotify *instance, const char *path,
                        uint32_t mask, uint32_t *number) {
    if (instance == NULL || path == NULL || number == NULL)
        return AETHER_INVALID;
    /* The word a caller writes carries both the events it wants and the
     * instructions about the watch itself, and only the events are what the
     * watch is about. */
    uint32_t asked = mask;
    if ((asked & AETHER_POSIX_IN_ALL_EVENTS) == 0 ||
        (asked & ~(AETHER_POSIX_IN_ALL_EVENTS | AETHER_POSIX_IN_WATCH_FLAGS |
                   AETHER_POSIX_IN_EVENT_FLAGS)) != 0)
        return AETHER_INVALID;
    mask = asked & AETHER_POSIX_IN_ALL_EVENTS;
    size_t length = strlen(path);
    if (length >= AETHER_POSIX_PATH_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;
    /* Watching a name that is already watched changes what the watch is about
     * rather than making a second one, which is Linux's rule and the one a
     * program relies on when it re-reads a configuration and asks for the same
     * watch again: the number it already holds stays the number that answers
     * for that name. */
    /* The search and the change to what the watch is about are one critical
     * section: an event arriving between them would be judged against the old
     * mask, and the whole reason the mask is written rather than a second watch
     * made is that the two are meant to be one fact. */
    size_t watches = 0;
    size_t limit = posix_inotify_watch_limit();
    sweep();
    ulock_lock(&watch_pool.lock);
    for (struct session_link *link = watch_pool.live; link != NULL;
         link = link->next) {
        struct posix_inotify_watch *watch = (struct posix_inotify_watch *)link;
        if (watch->instance->uid == instance->uid)
            ++watches;
        if (watch->instance != instance)
            continue;
        if (strlen(watch->path) != length ||
            memcmp(watch->path, path, length) != 0)
            continue;
        watch->mask =
            (asked & AETHER_POSIX_IN_MASK_ADD) != 0 ? watch->mask | mask : mask;
        *number = watch->number;
        ulock_unlock(&watch_pool.lock);
        return AETHER_OK;
    }
    if (watches >= limit) {
        ulock_unlock(&watch_pool.lock);
        return AETHER_NO_SPACE;
    }
    /* The room is taken once the name is known to fit, so a name that is too
     * long holds nothing and the watch is not left half made. */
    size_t id = 0;
    struct posix_inotify_watch *watch =
        session_pool_acquire_locked(&watch_pool, &id);
    if (watch == NULL) {
        ulock_unlock(&watch_pool.lock);
        return AETHER_NO_MEMORY;
    }
    watch->instance = instance;
    watch->number = instance->next_watch++;
    watch->mask = mask;
    memcpy(watch->path, path, length + 1);
    *number = watch->number;
    ulock_unlock(&watch_pool.lock);
    return AETHER_OK;
}

int posix_inotify_forget(struct posix_inotify *instance, uint64_t number) {
    if (instance == NULL || number == 0 || number > UINT32_MAX)
        return AETHER_INVALID;
    ulock_lock(&watch_pool.lock);
    for (struct session_link *link = watch_pool.live; link != NULL;
         link = link->next) {
        struct posix_inotify_watch *watch = (struct posix_inotify_watch *)link;
        if (watch->instance != instance || watch->number != (uint32_t)number)
            continue;
        session_pool_release_locked(&watch_pool, watch);
        ulock_unlock(&watch_pool.lock);
        return AETHER_OK;
    }
    ulock_unlock(&watch_pool.lock);
    return AETHER_NOT_FOUND;
}

/* Whether two names are the same name: as long as each other and the same
 * bytes, which is the only comparison this build of the C library carries. */
static bool same_name(const char *left, const char *right, size_t length) {
    return strlen(left) == length && memcmp(left, right, length) == 0;
}

void posix_inotify_notify(const char *path, bool directory, uint32_t self,
                          uint32_t parent) {
    if (path == NULL || (self == 0 && parent == 0))
        return;
    sweep();
    /* The name of the entry and the name of the directory holding it. */
    const char *leaf = path;
    size_t parent_length = 0;
    for (const char *scan = path; *scan != 0; ++scan)
        if (*scan == '/') {
            leaf = scan + 1;
            parent_length = (size_t)(scan - path);
        }
    const char *holding = path;
    size_t holding_length = parent_length;
    if (parent_length == 0) {
        /* A name directly under the root is held by the root, which is a name
         * of its own rather than the empty one. */
        holding = "/";
        holding_length = 1;
    }
    uint32_t flagged = directory ? AETHER_POSIX_IN_ISDIR : 0;
    /* Every live watch belongs to a live instance -- one that has gone takes
     * its watches with it, and `sweep` above has already done that -- so the
     * walk is over watches and the instance is read from each. */
    ulock_lock(&watch_pool.lock);
    for (struct session_link *link = watch_pool.live; link != NULL;) {
        struct session_link *next = link->next;
        struct posix_inotify_watch *watch = (struct posix_inotify_watch *)link;
        struct posix_inotify *instance = watch->instance;
        if (same_name(watch->path, path, strlen(path))) {
            if ((watch->mask & self) != 0)
                (void)report(instance, (int32_t)watch->number, self | flagged,
                             NULL);
            /* A watch whose name is gone is a watch with nothing left to be
             * about, and saying so is the last thing it is told: Linux delivers
             * IN_DELETE_SELF and then IN_IGNORED, and a program that keeps a
             * table of its watches is expected to drop this one. */
            if ((self & AETHER_POSIX_IN_DELETE_SELF) != 0) {
                (void)report(instance, (int32_t)watch->number,
                             AETHER_POSIX_IN_IGNORED, NULL);
                session_pool_release_locked(&watch_pool, watch);
            }
            link = next;
            continue;
        }
        /* A name inside a watched directory: the event is about that name, so
         * it carries it, and it is the same event either way -- what differs is
         * which question was asked of which name. */
        if (leaf[0] != 0 && same_name(watch->path, holding, holding_length) &&
            (watch->mask & parent) != 0)
            (void)report(instance, (int32_t)watch->number, parent | flagged,
                         leaf);
        link = next;
    }
    ulock_unlock(&watch_pool.lock);
}
