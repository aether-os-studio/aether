/* The client's side of a watch.
 *
 * A watch is a set of descriptors the POSIX server watches for the caller: the
 * server works out which of them are ready, and the caller waits on the one
 * word that moves when the answer changes. A caller that waits this way does
 * not ask the server about a descriptor at all while it waits -- which is what
 * makes the wait an event rather than a question asked again and again.
 *
 * The set is written into the area the two of them share, and the answer comes
 * back into the same area: the members the caller is watching, and the list of
 * the ones that are ready.
 *
 * Copyright (C) 1994-2026 Free Software Foundation, Inc.
 * This file is part of the GNU C Library.
 *
 * The GNU C Library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * The GNU C Library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with the GNU C Library; if not, see
 * <https://www.gnu.org/licenses/>.  */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

#include "aether-cdev.h"
#include "aether-libc.h"
#include "aether-poll.h"
#include "aether-posix.h"

/* The members of a watch, and the ready list, are both in the area the caller
 * shares with the server. */
static struct aether_posix_poll_member *
area_members(struct aether_poll_watch *watch) {
    return (struct aether_posix_poll_member *)(void *)(watch->area + 1);
}

static struct aether_posix_poll_ready *
area_ready(struct aether_poll_watch *watch) {
    return (struct aether_posix_poll_ready
                *)(void *)((uintptr_t)(watch->area + 1) +
                           (size_t)watch->capacity *
                               sizeof(struct aether_posix_poll_member));
}

static void drop_watch(uint32_t id) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_POLL_WATCH,
                                           .arguments = {0, id}};
    (void)__aether_posix_request(&control, 0, 0, NULL, NULL);
}

static struct aether_poll_watch *watch_new(uint32_t capacity) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_POLL_WATCH,
                                           .arguments = {capacity, 0}};
    aether_handle_t memory = 0;
    if (__aether_posix_request(&control, 0, 0, NULL, &memory) != 0 ||
        memory == 0)
        return NULL;
    size_t size = (size_t)control.arguments[0];
    uint32_t id = (uint32_t)control.arguments[1];
    if (size < sizeof(struct aether_posix_poll_area)) {
        (void)aether_destroy_handle(memory);
        drop_watch(id);
        return NULL;
    }
    int64_t address = aether_map_any(0, memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    (void)aether_destroy_handle(memory);
    if (address < 0) {
        drop_watch(id);
        return NULL;
    }
    struct aether_poll_watch *watch = umalloc(sizeof(*watch));
    struct aether_posix_poll_member *members =
        umalloc(capacity * sizeof(*members));
    struct aether_posix_poll_ready *ready = umalloc(capacity * sizeof(*ready));
    if (watch == NULL || members == NULL || ready == NULL) {
        if (watch != NULL)
            ufree(watch);
        if (members != NULL)
            ufree(members);
        if (ready != NULL)
            ufree(ready);
        (void)aether_unmap(0, (uint64_t)address, size);
        drop_watch(id);
        return NULL;
    }
    *watch = (struct aether_poll_watch){
        .area = (struct aether_posix_poll_area *)(uintptr_t)address,
        .id = id,
        .capacity = capacity,
        .size = size,
        .members = members,
        .ready = ready};
    return watch;
}

bool __aether_poll_watch_reserve(struct aether_poll_watch **slot,
                                 size_t count) {
    if (count == 0 || (*slot != NULL && (*slot)->capacity >= count))
        return true;
    if (count > AETHER_POSIX_FD_LIMIT)
        return false;
    uint32_t capacity = (uint32_t)count;
    if (*slot != NULL && (*slot)->capacity * 2U > capacity)
        capacity = (*slot)->capacity * 2U;
    if (capacity > AETHER_POSIX_FD_LIMIT)
        capacity = AETHER_POSIX_FD_LIMIT;
    struct aether_poll_watch *grown = watch_new(capacity);
    if (grown == NULL)
        return false;
    __aether_poll_watch_free(*slot);
    *slot = grown;
    return true;
}

void __aether_poll_watch_free(struct aether_poll_watch *watch) {
    if (watch == NULL)
        return;
    /* The server is told the watch is over, so that the area it is answered in
     * is let go of rather than held until the program ends. */
    drop_watch(watch->id);
    __aether_poll_watch_detach(watch);
}

void __aether_poll_watch_detach(struct aether_poll_watch *watch) {
    (void)aether_unmap(0, (uint64_t)(uintptr_t)watch->area, watch->size);
    ufree(watch->members);
    ufree(watch->ready);
    ufree(watch);
}

struct aether_posix_poll_member *
__aether_poll_watch_members(struct aether_poll_watch *watch) {
    return area_members(watch);
}

int __aether_poll_watch_put(struct aether_poll_watch *watch, uint32_t count) {
    if (count > watch->capacity)
        return EINVAL;
    struct aether_posix_poll_member *members = area_members(watch);
    /* The set the server is answering about is the set it was last given, so a
       set that has not changed is not put again: a wait that asks about the
       same descriptors again does not ask again. */
    if (watch->count == count &&
        watch->stale ==
            (__atomic_load_n(&watch->area->stale, __ATOMIC_ACQUIRE) != 0) &&
        memcmp(watch->members, members,
               count * sizeof(struct aether_posix_poll_member)) == 0)
        return 0;
    __atomic_store_n(&watch->area->member_count, count, __ATOMIC_RELEASE);
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_POLL_SET,
                                           .arguments = {watch->id}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return error;
    memcpy(watch->members, members,
           count * sizeof(struct aether_posix_poll_member));
    watch->count = count;
    /* The server says whether it can watch every member: one it cannot is
       answered by the caller, because there is nothing to be told about it
       when it changes. */
    watch->stale = __atomic_load_n(&watch->area->stale, __ATOMIC_ACQUIRE) != 0;
    return 0;
}

uint32_t __aether_poll_watch_ready(struct aether_poll_watch *watch,
                                   struct aether_posix_poll_ready *out,
                                   uint32_t capacity) {
    for (unsigned int attempt = 0; attempt < 64; ++attempt) {
        uint32_t sequence =
            __atomic_load_n(&watch->area->sequence, __ATOMIC_ACQUIRE);
        /* An odd word is a write in progress, and the list it is writing is
           not one to be read. */
        if ((sequence & 1U) != 0)
            continue;
        uint32_t count =
            __atomic_load_n(&watch->area->ready_count, __ATOMIC_ACQUIRE);
        if (count > watch->capacity)
            count = watch->capacity;
        if (count > capacity)
            count = capacity;
        const struct aether_posix_poll_ready *list = area_ready(watch);
        for (uint32_t index = 0; index < count; ++index)
            out[index] = list[index];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (sequence ==
            __atomic_load_n(&watch->area->sequence, __ATOMIC_ACQUIRE))
            return count;
    }
    return 0;
}

bool __aether_poll_file(int descriptor, bool consume, uint32_t *events) {
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return false;
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0 ||
        (snapshot.status_flags & AETHER_POSIX_CONSUMABLE_POLL) == 0)
        return false;
    const struct aether_posix_view *view = __aether_view();
    const struct aether_posix_poll_state *state =
        &view->descriptors[descriptor].poll;
    __aether_poll_word(&state->sequence);
    *events = __atomic_load_n(&state->events, __ATOMIC_ACQUIRE);
    if (consume && (*events & AETHER_POSIX_POLL_ERROR) != 0) {
        /* Consume the change on the open file, including across dup and fork.
         */
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_POLL_CONSUME,
            .arguments = {(uint32_t)descriptor, snapshot.object}};
        *events = __aether_posix_request(&control, 0, 0, NULL, NULL) == 0
                      ? (uint32_t)control.arguments[0]
                      : 0;
    }
    return true;
}

int __aether_poll_watched(int descriptor) {
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT ||
        __aether_cdev_known(descriptor))
        return 0;
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state((uint32_t)descriptor, &snapshot) != 0)
        return 0;
    /* A shared stream is shared with the other end of it, which is another
       program: what that program does to it is not the server's to say, so the
       ring's own word is what says it has changed. */
    if ((snapshot.status_flags &
         (AETHER_POSIX_SHARED_RING | AETHER_POSIX_CONSUMABLE_POLL)) != 0)
        return 0;
    return (snapshot.status_flags & AETHER_POSIX_DIRECT_POLL) != 0;
}
