/* The server's side of a watch.
 *
 * A watch is a set of descriptors the caller is watching, and the answer the
 * server keeps up to date for it. The set belongs to the caller: it writes it
 * into the area the two of them share, and the server reads it from there. The
 * answer belongs to the server: it writes the ready list into the same area,
 * and the caller reads it from there and waits on the word that moves when it
 * changes.
 *
 * The two of them therefore never have to speak to each other to wait. The
 * server learns that a descriptor has become ready from the network, and the
 * caller learns it from the word -- which is what makes a wait an event rather
 * than a question asked again and again.
 */

#include "pollwatch.h"
#include "poll-state.h"
#include "pipe.h"
#include "socket.h"

#include <aether/net.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

/* What the server has worked out about one member of a watch. */
struct posix_poll_member {
    uint32_t descriptor;
    uint32_t events;
    uint32_t index;
    uint32_t ready;
    /* How many times each direction has become ready, which is what an
     * edge-triggered watcher compares against what it has been told. */
    uint32_t read_edge;
    uint32_t write_edge;
    uint32_t priority_edge;
    bool listed;
    /* The state whose readiness this member follows, and the link into it. */
    struct posix_poll_state *poll;
    struct posix_poll_link link;
};

struct posix_poll_watch {
    struct posix_poll_watch *next;
    struct posix_process *process;
    uint32_t id;
    struct aether_posix_poll_area *area;
    aether_handle_t memory;
    size_t size;
    uint32_t capacity;
    uint32_t count;
    struct posix_poll_member *members;
    /* The members that are ready, as the indices of them. The order of a ready
     * list is not part of what it is, so a member that stops being ready is
   replaced by the last one rather than by moving everything down. */
    uint32_t *ready;
    uint32_t ready_count;
};

/* The one lock that guards the watches.
 *
 * Everything a watch is made of is under it: the members, the ready list, and
 * the links into the states that follow them. It is never held while a state
 * is held -- a state is held while it is published, and publishing tells the
 * watches, so the other order would be two locks held at once in two different
 * orders. */
static struct ulock lock;
static struct posix_poll_watch *watches;
static uint32_t next_id = 1;

/* The members of a watch, and the ready list, are both in the area the caller
 * shares with the server. */
static struct aether_posix_poll_member *
area_members(struct posix_poll_watch *watch) {
    return (struct aether_posix_poll_member *)(void *)(watch->area + 1);
}

static struct aether_posix_poll_ready *
area_ready(struct posix_poll_watch *watch) {
    return (struct aether_posix_poll_ready
                *)(void *)((uintptr_t)(watch->area + 1) +
                           (size_t)watch->capacity *
                               sizeof(struct aether_posix_poll_member));
}

/* What is reported about a member: what it is ready for, and the end of it,
 * which is reported whether or not it was asked for. */
static uint32_t reportable(uint32_t ready, uint32_t events) {
    return (ready & events) |
           (ready &
            (AETHER_POSIX_POLL_ERROR | AETHER_POSIX_POLL_HANGUP |
             AETHER_POSIX_POLL_READ_HANGUP | AETHER_POSIX_POLL_INVALID));
}

/* The state a descriptor's readiness is published through, or null when there
 * is none: a ring, whose readiness is the other end's to say, and a file,
 * which has none to speak of. */
static struct posix_poll_state *source(struct posix_process *process,
                                       uint32_t descriptor) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return NULL;
    return posix_description_poll_source(
        process->descriptors[descriptor].description);
}

/* Whether a descriptor is one the server does not hold, which is not a failed
 * call: it has a place of its own in the answer, and the rest of the set is
 * still looked at. */
static bool invalid(struct posix_process *process, uint32_t descriptor) {
    return descriptor >= AETHER_POSIX_FD_LIMIT ||
           process->descriptors[descriptor].description == NULL;
}

/* What one descriptor is ready for now.
 *
 * The readiness of a descriptor the server watches is the readiness the server
 * has already published for it: the network server says what is ready about a
 * socket, the server publishes that, and this reads the published answer.
 * Asking the descriptor again would be a question about something that has
 * been answered already -- and a question that takes a lock the publishing
 * side holds, which is how a wait and a publication end up waiting for each
 * other. */
static uint32_t evaluate(struct posix_process *process, uint32_t descriptor) {
    struct posix_poll_state *state = source(process, descriptor);
    if (state == NULL)
        return 0;
    return __atomic_load_n(&state->events, __ATOMIC_RELAXED);
}

/* Put a member into the ready list, or take it out. */
static void list(struct posix_poll_watch *watch,
                 struct posix_poll_member *member, bool listed) {
    if (listed == member->listed)
        return;
    if (listed) {
        watch->ready[watch->ready_count++] =
            (uint32_t)(member - watch->members);
        member->listed = true;
        return;
    }
    for (uint32_t index = 0; index < watch->ready_count; ++index) {
        if (watch->ready[index] != (uint32_t)(member - watch->members))
            continue;
        watch->ready[index] = watch->ready[--watch->ready_count];
        break;
    }
    member->listed = false;
}

/* Write the ready list into the area, and move the word that says it has
 * changed.
 *
 * The word is moved before the list is written and again after it, so that a
 * reader can tell whether the list it read was whole: a word that is odd is a
 * write in progress, and a word that has moved is a list that is about to be
 * or has just been replaced. */
static void publish(struct posix_poll_watch *watch) {
    struct aether_posix_poll_ready *ready = area_ready(watch);
    __atomic_add_fetch(&watch->area->sequence, 1, __ATOMIC_ACQ_REL);
    for (uint32_t index = 0; index < watch->ready_count; ++index) {
        struct posix_poll_member *member = &watch->members[watch->ready[index]];
        ready[index] = (struct aether_posix_poll_ready){
            .descriptor = member->descriptor,
            .events = reportable(member->ready, member->events),
            .read_edge = member->read_edge,
            .write_edge = member->write_edge,
            .priority_edge = member->priority_edge,
            .index = member->index};
    }
    __atomic_store_n(&watch->area->ready_count, watch->ready_count,
                     __ATOMIC_RELEASE);
    __atomic_add_fetch(&watch->area->sequence, 1, __ATOMIC_RELEASE);
    (void)aether_futex_wake(&watch->area->sequence, UINT32_MAX);
}

static struct posix_poll_watch *find(struct posix_process *process,
                                     uint32_t id) {
    for (struct posix_poll_watch *watch = watches; watch != NULL;
         watch = watch->next)
        if (watch->process == process && watch->id == id)
            return watch;
    return NULL;
}

int posix_poll_watch_create(struct posix_process *process,
                            struct aether_posix_control *control) {
    uint32_t capacity = (uint32_t)control->arguments[0];
    if (capacity == 0) {
        /* A capacity of zero is a watch being given back: the area it was
           answered in is let go of rather than held until the program ends. */
        ulock_lock(&lock);
        struct posix_poll_watch **link = &watches;
        while (*link != NULL) {
            struct posix_poll_watch *watch = *link;
            if (watch->process != process ||
                watch->id != (uint32_t)control->arguments[1]) {
                link = &watch->next;
                continue;
            }
            *link = watch->next;
            for (uint32_t index = 0; index < watch->count; ++index) {
                struct posix_poll_member *member = &watch->members[index];
                if (member->poll == NULL)
                    continue;
                struct posix_poll_link **entry = &member->poll->links;
                while (*entry != NULL && *entry != &member->link)
                    entry = &(*entry)->next;
                if (*entry == &member->link)
                    *entry = member->link.next;
            }
            (void)aether_unmap(0, (uint64_t)(uintptr_t)watch->area,
                               watch->size);
            (void)aether_destroy_handle(watch->memory);
            ufree(watch->members);
            ufree(watch->ready);
            ufree(watch);
            break;
        }
        ulock_unlock(&lock);
        return AETHER_OK;
    }
    if (capacity > AETHER_POSIX_FD_LIMIT)
        return AETHER_INVALID;
    size_t size = sizeof(struct aether_posix_poll_area) +
                  (size_t)capacity * sizeof(struct aether_posix_poll_member) +
                  (size_t)capacity * sizeof(struct aether_posix_poll_ready);
    const size_t page = AETHER_PAGE_SIZE;
    size = (size + page - 1U) & ~(page - 1U);
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int64_t address = aether_map_any(0, (aether_handle_t)memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle((aether_handle_t)memory);
        return (int)address;
    }
    struct posix_poll_watch *watch = umalloc(sizeof(*watch));
    struct posix_poll_member *members =
        umalloc(capacity * sizeof(*watch->members));
    uint32_t *ready = umalloc(capacity * sizeof(*ready));
    if (watch == NULL || members == NULL || ready == NULL) {
        if (watch != NULL)
            ufree(watch);
        if (members != NULL)
            ufree(members);
        if (ready != NULL)
            ufree(ready);
        (void)aether_unmap(0, (uint64_t)address, size);
        (void)aether_destroy_handle((aether_handle_t)memory);
        return AETHER_NO_SPACE;
    }
    *watch = (struct posix_poll_watch){
        .process = process,
        .area = (struct aether_posix_poll_area *)(uintptr_t)address,
        .memory = (aether_handle_t)memory,
        .size = size,
        .capacity = capacity,
        .members = members,
        .ready = ready};
    watch->area->capacity = capacity;
    ulock_lock(&lock);
    watch->id = next_id++;
    watch->next = watches;
    watches = watch;
    ulock_unlock(&lock);
    process->request->response.memory = watch->memory;
    process->request->response.offset = 0;
    process->request->response.length = watch->size;
    process->request->response.rights =
        AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP;
    control->arguments[0] = watch->size;
    control->arguments[1] = watch->id;
    return AETHER_OK;
}

int posix_poll_watch_set(struct posix_process *process,
                         struct aether_posix_control *control) {
    uint32_t id = (uint32_t)control->arguments[0];
    ulock_lock(&lock);
    struct posix_poll_watch *watch = find(process, id);
    if (watch == NULL) {
        ulock_unlock(&lock);
        return AETHER_INVALID;
    }
    /* The caller has written the set into the area; the server reads it from
       there. What it cannot watch is marked, and the caller asks again: there
       is nothing to be told about it when it changes. */
    uint32_t count =
        __atomic_load_n(&watch->area->member_count, __ATOMIC_ACQUIRE);
    if (count > watch->capacity)
        count = watch->capacity;
    struct aether_posix_poll_member *given = area_members(watch);
    bool stale = false;
    for (uint32_t index = 0; index < watch->count; ++index) {
        struct posix_poll_member *member = &watch->members[index];
        if (member->poll != NULL) {
            struct posix_poll_link **link = &member->poll->links;
            while (*link != NULL && *link != &member->link)
                link = &(*link)->next;
            if (*link == &member->link)
                *link = member->link.next;
        }
    }
    watch->count = count;
    watch->ready_count = 0;
    for (uint32_t index = 0; index < count; ++index) {
        struct posix_poll_member *member = &watch->members[index];
        *member =
            (struct posix_poll_member){.descriptor = given[index].descriptor,
                                       .events = given[index].events,
                                       .index = given[index].index};
        member->poll = source(process, member->descriptor);
        if (member->poll != NULL) {
            member->link = (struct posix_poll_link){
                .next = member->poll->links, .watch = watch, .member = index};
            member->poll->links = &member->link;
        } else {
            stale = true;
        }
        member->ready = evaluate(process, member->descriptor);
        if (invalid(process, member->descriptor))
            member->ready |= AETHER_POSIX_POLL_INVALID;
        /* The edges of a member that is ready when it is added are counted from
           nothing: the caller is being told about this readiness now, and there
           is no earlier one it could have been told about. */
        if ((member->ready & AETHER_POSIX_POLL_READABLE) != 0)
            ++member->read_edge;
        if ((member->ready & AETHER_POSIX_POLL_WRITABLE) != 0)
            ++member->write_edge;
        if ((member->ready & AETHER_POSIX_POLL_PRIORITY) != 0)
            ++member->priority_edge;
        list(watch, member, reportable(member->ready, member->events) != 0);
    }
    __atomic_store_n(&watch->area->stale, stale ? 1 : 0, __ATOMIC_RELEASE);
    publish(watch);
    ulock_unlock(&lock);
    return AETHER_OK;
}

void posix_poll_watch_publish(struct posix_poll_state *state, uint32_t events) {
    ulock_lock(&lock);
    for (struct posix_poll_link *link = state->links; link != NULL;
         link = link->next) {
        struct posix_poll_watch *watch = link->watch;
        if (watch == NULL || link->member >= watch->count)
            continue;
        struct posix_poll_member *member = &watch->members[link->member];
        if (member->ready == events)
            continue;
        /* Each direction is counted on its own rising edge, so that a socket
           that stays writable still reports an incoming message. */
        if ((events & AETHER_POSIX_POLL_READABLE) != 0 &&
            (member->ready & AETHER_POSIX_POLL_READABLE) == 0)
            ++member->read_edge;
        if ((events & AETHER_POSIX_POLL_WRITABLE) != 0 &&
            (member->ready & AETHER_POSIX_POLL_WRITABLE) == 0)
            ++member->write_edge;
        if ((events & AETHER_POSIX_POLL_PRIORITY) != 0 &&
            (member->ready & AETHER_POSIX_POLL_PRIORITY) == 0)
            ++member->priority_edge;
        member->ready = events;
        list(watch, member, reportable(events, member->events) != 0);
        publish(watch);
    }
    ulock_unlock(&lock);
}

void posix_poll_watch_forget(struct posix_process *process,
                             uint32_t descriptor) {
    ulock_lock(&lock);
    for (struct posix_poll_watch *watch = watches; watch != NULL;
         watch = watch->next) {
        if (watch->process != process)
            continue;
        bool changed = false;
        for (uint32_t index = 0; index < watch->count; ++index) {
            struct posix_poll_member *member = &watch->members[index];
            if (member->descriptor != descriptor)
                continue;
            if (member->poll != NULL) {
                struct posix_poll_link **link = &member->poll->links;
                while (*link != NULL && *link != &member->link)
                    link = &(*link)->next;
                if (*link == &member->link)
                    *link = member->link.next;
            }
            member->poll = NULL;
            member->ready = 0;
            /* Taken out of the ready list as well: a member that is no longer
             * watched must not be reported, and the list has room for only as
             * many as there are members. */
            list(watch, member, false);
            changed = true;
        }
        if (changed) {
            /* The number may be reused with the same poll interest. Force
             * the next call to resolve it again and wake any current wait. */
            __atomic_store_n(&watch->area->stale, 1, __ATOMIC_RELEASE);
            publish(watch);
        }
    }
    ulock_unlock(&lock);
}

void posix_poll_watch_close(struct posix_process *process) {
    ulock_lock(&lock);
    struct posix_poll_watch **link = &watches;
    while (*link != NULL) {
        struct posix_poll_watch *watch = *link;
        if (watch->process != process) {
            link = &watch->next;
            continue;
        }
        *link = watch->next;
        for (uint32_t index = 0; index < watch->count; ++index) {
            struct posix_poll_member *member = &watch->members[index];
            if (member->poll == NULL)
                continue;
            struct posix_poll_link **entry = &member->poll->links;
            while (*entry != NULL && *entry != &member->link)
                entry = &(*entry)->next;
            if (*entry == &member->link)
                *entry = member->link.next;
        }
        (void)aether_unmap(0, (uint64_t)(uintptr_t)watch->area, watch->size);
        (void)aether_destroy_handle(watch->memory);
        ufree(watch->members);
        ufree(watch->ready);
        ufree(watch);
    }
    ulock_unlock(&lock);
}
