#include <kernel/syscall.h>
#include <kernel/thread.h>
#include <kernel/scheduler.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <aether/syscall.h>
#include <kernel/ipc.h>
#include <kernel/info.h>
#include <kernel/device.h>
#include <kernel/wait.h>
#include <kernel/clock.h>
#include <kernel/heap.h>

/* How much of a `mincore` answer is built in the kernel before it is carried
 * out to the caller: one byte of vector per page of range, so this is how many
 * pages are answered per trip. */
#define MINCORE_CHUNK 256

static int lookup(uint64_t handle, enum aether_resource_type type,
                  uint32_t rights, struct resource **resource) {
    return handle_lookup(thread_handle_space(thread_current()), handle, type,
                         rights, resource);
}

static int select_space(uint64_t handle, enum aether_resource_type type,
                        struct resource **resource) {
    if (handle != AETHER_CURRENT_SPACE)
        return lookup(handle, type, AETHER_RIGHT_MANAGE, resource);
    struct thread *current = thread_current();
    *resource = type == AETHER_ADDRESS_SPACE
                    ? address_space_resource(thread_address_space(current))
                    : handle_space_resource(thread_handle_space(current));
    return resource_get(*resource) ? AETHER_OK : AETHER_LIMIT;
}

static int64_t install(struct resource *resource) {
    if (resource == NULL)
        return AETHER_NO_MEMORY;
    aether_handle_t handle;
    int result = handle_install(thread_handle_space(thread_current()), resource,
                                AETHER_RIGHT_ALL, &handle);
    resource_put(resource);
    return result == AETHER_OK ? (int64_t)handle : result;
}

static int copy_in(void *destination, uint64_t source, size_t size) {
    return address_space_read(thread_address_space(thread_current()),
                              destination, source, size);
}

static int copy_out(uint64_t destination, const void *source, size_t size) {
    return address_space_write(thread_address_space(thread_current()),
                               destination, source, size);
}

static void inline_message(struct aether_message *message, uint64_t cookie,
                           uint32_t length, const uint64_t *control) {
    message->capability = AETHER_INVALID_HANDLE;
    message->offset = 0;
    message->length = 0;
    message->cookie = cookie;
    message->rights = 0;
    message->control_length = length;
    /* Only these control bytes are read; the completion clears its remainder.
     */
    if (length != 0)
        memcpy(message->control, control, length);
}

/* What `mincore` asks of a program's own address space: which of a range's
 * pages are mapped. */
static int64_t mincore(uint64_t space_handle, uint64_t address, uint64_t length,
                       uint64_t vector) {
    if (length == 0 || vector == 0)
        return AETHER_INVALID;
    struct resource *space;
    int result = select_space(space_handle, AETHER_ADDRESS_SPACE, &space);
    if (result != AETHER_OK)
        return result;
    /* Refused before the walk rather than during it: a range that does not lie
     * inside the address space is one no page of which could be mapped, and
     * saying so once is cheaper than walking to the end of the limit. */
    if (address >= USER_LIMIT || length > USER_LIMIT - address) {
        resource_put(space);
        return AETHER_NOT_FOUND;
    }
    size_t pages = (size_t)((length + PAGE_SIZE - 1) / PAGE_SIZE);
    unsigned char chunk[MINCORE_CHUNK];
    result = AETHER_OK;
    for (size_t done = 0; done < pages; done += MINCORE_CHUNK) {
        size_t count = MIN(pages - done, (size_t)MINCORE_CHUNK);
        result =
            address_space_mincore((struct address_space *)space,
                                  address + done * PAGE_SIZE, count, chunk);
        if (result != AETHER_OK)
            break;
        result = copy_out(vector + done, chunk, count);
        if (result != AETHER_OK)
            break;
    }
    resource_put(space);
    return result;
}

static int64_t create_thread(uint64_t pointer) {
    struct aether_thread_options options;
    int result = copy_in(&options, pointer, sizeof(options));
    if (result != AETHER_OK)
        return result;
    struct resource *space;
    result = select_space(options.address_space, AETHER_ADDRESS_SPACE, &space);
    if (result != AETHER_OK)
        return result;
    struct thread *creator = thread_current();
    if (creator != NULL && creator->service &&
        space == address_space_resource(thread_address_space(creator)))
        options.reserved |= AETHER_THREAD_SERVICE;
    struct resource *handles;
    result = select_space(options.handle_space, AETHER_HANDLE_SPACE, &handles);
    struct thread *thread = NULL;
    if (result == AETHER_OK) {
        thread =
            thread_create((struct address_space *)space,
                          (struct handle_space *)handles, &options, &result);
        resource_put(handles);
    }
    resource_put(space);
    if (thread == NULL)
        return result;
    return install(&thread->resource);
}

static int replace_program(const uint64_t arguments[6]) {
    if (arguments[1] || arguments[2] || arguments[3] || arguments[4] ||
        arguments[5])
        return AETHER_INVALID;
    struct aether_thread_options options;
    int result = copy_in(&options, arguments[0], sizeof(options));
    if (result)
        return result;
    if (options.reserved || options.cpu != AETHER_CPU_ANY ||
        !options.address_space || !options.handle_space ||
        options.tls >= USER_LIMIT)
        return AETHER_INVALID;
    struct handle_query spaces[] = {
        {options.address_space, AETHER_ADDRESS_SPACE, AETHER_RIGHT_MANAGE,
         NULL},
        {options.handle_space, AETHER_HANDLE_SPACE, AETHER_RIGHT_MANAGE, NULL}};
    result = handle_lookup_many(thread_handle_space(thread_current()), spaces,
                                ARRAY_SIZE(spaces));
    if (result)
        return result;
    result =
        program_replace((struct address_space *)spaces[0].resource,
                        (struct handle_space *)spaces[1].resource, &options);
    if (result) {
        resource_put(spaces[0].resource);
        resource_put(spaces[1].resource);
    }
    return result;
}

static int64_t duplicate(const uint64_t arguments[6]) {
    if (arguments[2] > UINT32_MAX)
        return AETHER_INVALID;
    struct resource *destination;
    int result = select_space(arguments[1], AETHER_HANDLE_SPACE, &destination);
    if (result != AETHER_OK)
        return result;
    aether_handle_t handle;
    result = handle_duplicate(thread_handle_space(thread_current()),
                              arguments[0], (struct handle_space *)destination,
                              (uint32_t)arguments[2], &handle);
    resource_put(destination);
    return result == AETHER_OK ? (int64_t)handle : result;
}

static int clone_thread(const uint64_t arguments[6]) {
    if (arguments[2] != 0 || arguments[3] != 0 || arguments[4] != 0 ||
        arguments[5] != 0)
        return AETHER_INVALID;
    struct resource *source;
    int result = lookup(arguments[0], AETHER_THREAD,
                        AETHER_RIGHT_MANAGE | AETHER_RIGHT_INSPECT |
                            AETHER_RIGHT_DUPLICATE,
                        &source);
    if (result != AETHER_OK)
        return result;
    struct thread *thread = thread_clone((struct thread *)source, &result);
    resource_put(source);
    if (thread == NULL)
        return result;
    struct handle_space *caller = thread_handle_space(thread_current());
    struct resource *resources[] = {
        &thread->resource, address_space_resource(thread_address_space(thread)),
        handle_space_resource(thread_handle_space(thread))};
    aether_handle_t handles[ARRAY_SIZE(resources)] = {0};
    thread->snapshot_active = true;
    for (size_t index = 0; index < ARRAY_SIZE(resources); ++index) {
        if (!resource_get(resources[index])) {
            result = AETHER_LIMIT;
            for (size_t previous = 0; previous < index; ++previous)
                resource_put(resources[previous]);
            break;
        }
    }
    if (result == AETHER_OK) {
        for (size_t index = 0;
             index < ARRAY_SIZE(resources) && result == AETHER_OK; ++index)
            result = handle_install(caller, resources[index], AETHER_RIGHT_ALL,
                                    &handles[index]);
        if (result == AETHER_OK) {
            const struct aether_thread_clone_result output = {
                handles[0], handles[1], handles[2]};
            result = copy_out(arguments[1], &output, sizeof(output));
        }
        for (size_t index = 0; index < ARRAY_SIZE(resources); ++index)
            resource_put(resources[index]);
    }
    if (result != AETHER_OK) {
        thread_stop(thread, AETHER_EXIT_NORMAL, 0);
        for (size_t index = 0; index < ARRAY_SIZE(handles); ++index)
            if (handles[index] != 0)
                (void)handle_close(caller, handles[index]);
    }
    (void)thread_snapshot_end(thread);
    resource_put(&thread->resource);
    return result;
}

static int64_t mapping(uint64_t number, const uint64_t arguments[6]) {
    struct aether_map_options options = {0};
    uint64_t space_handle = arguments[0];
    if (number == AETHER_SYS_MAP) {
        if (arguments[1] != 0 || arguments[2] != 0 || arguments[3] != 0 ||
            arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        int copied = copy_in(&options, arguments[0], sizeof(options));
        if (copied != AETHER_OK)
            return copied;
        if (options.version != AETHER_MAP_OPTIONS_VERSION ||
            (options.flags &
             ~(AETHER_MAP_FIXED | AETHER_MAP_ANONYMOUS | AETHER_MAP_PRIVATE |
               AETHER_MAP_REPLACE | AETHER_MAP_SHARED)) != 0 ||
            options.reserved != 0 ||
            ((options.flags & (AETHER_MAP_PRIVATE | AETHER_MAP_SHARED)) ==
             (AETHER_MAP_PRIVATE | AETHER_MAP_SHARED)) ||
            ((options.flags & AETHER_MAP_REPLACE) != 0 &&
             (options.flags & AETHER_MAP_FIXED) == 0) ||
            ((options.flags & AETHER_MAP_ANONYMOUS) != 0 &&
             (options.memory != 0 || options.offset != 0 ||
              (options.flags & (AETHER_MAP_PRIVATE | AETHER_MAP_SHARED)) != 0)))
            return AETHER_INVALID;
        space_handle = options.address_space;
    }
    struct resource *space;
    int result = select_space(space_handle, AETHER_ADDRESS_SPACE, &space);
    if (result != AETHER_OK)
        return result;
    int64_t output = AETHER_INVALID;
    if (number == AETHER_SYS_MAP &&
        (options.flags & AETHER_MAP_ANONYMOUS) != 0) {
        uint64_t address;
        result = address_space_map_anonymous(
            (struct address_space *)space, options.hint, (size_t)options.length,
            options.protections, (options.flags & AETHER_MAP_FIXED) != 0,
            (options.flags & AETHER_MAP_REPLACE) != 0, &address);
        if (result == AETHER_OK)
            output = (int64_t)address;
    } else if (number == AETHER_SYS_UNMAP) {
        result = address_space_unmap((struct address_space *)space,
                                     arguments[1], (size_t)arguments[2]);
    } else if (number == AETHER_SYS_DISCARD) {
        result =
            arguments[2] > SIZE_MAX || arguments[3] != 0 || arguments[4] != 0 ||
                    arguments[5] != 0
                ? AETHER_INVALID
                : address_space_discard((struct address_space *)space,
                                        arguments[1], (size_t)arguments[2]);
    } else if (number == AETHER_SYS_PROTECT) {
        result =
            arguments[3] > UINT32_MAX || arguments[4] != 0 || arguments[5] != 0
                ? AETHER_INVALID
                : address_space_protect((struct address_space *)space,
                                        arguments[1], (size_t)arguments[2],
                                        (uint32_t)arguments[3]);
    } else if (number != AETHER_SYS_MAP && arguments[5] > UINT32_MAX) {
        result = AETHER_INVALID;
    } else {
        uint64_t memory_handle =
            number == AETHER_SYS_MAP ? options.memory : arguments[2];
        size_t offset = number == AETHER_SYS_MAP ? (size_t)options.offset
                                                 : (size_t)arguments[3];
        size_t length = number == AETHER_SYS_MAP ? (size_t)options.length
                                                 : (size_t)arguments[4];
        uint32_t protections = number == AETHER_SYS_MAP
                                   ? options.protections
                                   : (uint32_t)arguments[5];
        uint32_t rights = AETHER_RIGHT_MAP | AETHER_RIGHT_READ;
        if ((protections & AETHER_PROT_WRITE) != 0 &&
            (options.flags & AETHER_MAP_PRIVATE) == 0)
            rights |= AETHER_RIGHT_WRITE;
        if ((protections & AETHER_PROT_EXECUTE) != 0)
            rights |= AETHER_RIGHT_EXECUTE;
        struct resource *memory;
        result = lookup(memory_handle, AETHER_MEMORY, rights, &memory);
        if (result == AETHER_OK) {
            struct memory *mapped = (struct memory *)memory;
            if ((options.flags & AETHER_MAP_PRIVATE) != 0) {
                if (mapped->kind != MEMORY_PAGED ||
                    (mapped->pager == NULL && !mapped->cow &&
                     !mapped->clone_shared &&
                     (mapped->protections & AETHER_PROT_WRITE) != 0))
                    result = AETHER_NOT_SUPPORTED;
                else {
                    mapped = memory_private(mapped);
                    if (mapped == NULL)
                        result = AETHER_NO_MEMORY;
                }
            }
            /* Shared objects retain their backing across fork, including
             * anonymous objects without a pager. */
            if (result == AETHER_OK &&
                (options.flags & AETHER_MAP_PRIVATE) == 0) {
                uint64_t flags = spin_lock_irqsave(&mapped->lock);
                if (mapped->pager != NULL ||
                    (options.flags & AETHER_MAP_SHARED) != 0)
                    mapped->clone_shared = true;
                spin_unlock_irqrestore(&mapped->lock, flags);
            }
            uint64_t address =
                number == AETHER_SYS_MAP ? options.hint : arguments[1];
            if (result == AETHER_OK) {
                if (number == AETHER_SYS_REMAP)
                    result = address_space_remap((struct address_space *)space,
                                                 address, mapped, offset,
                                                 length, protections);
                else if ((options.flags & AETHER_MAP_REPLACE) != 0)
                    result = address_space_replace(
                        (struct address_space *)space, address, mapped, offset,
                        length, protections);
                else if ((options.flags & AETHER_MAP_FIXED) != 0)
                    result = address_space_map((struct address_space *)space,
                                               address, mapped, offset, length,
                                               protections);
                else
                    result = address_space_map_any(
                        (struct address_space *)space, address, mapped, offset,
                        length, protections, &address);
            }
            if (result == AETHER_OK)
                output = (int64_t)address;
            if (mapped != NULL && &mapped->resource != memory)
                resource_put(&mapped->resource);
            resource_put(memory);
        }
    }
    resource_put(space);
    return result == AETHER_OK && number == AETHER_SYS_MAP ? output : result;
}

static int control_thread(uint64_t number, const uint64_t arguments[6]) {
    if ((number == AETHER_SYS_STOP_THREAD ||
         number == AETHER_SYS_THREAD_INTERRUPT) &&
        (arguments[2] != 0 || arguments[3] != 0 || arguments[4] != 0 ||
         arguments[5] != 0 ||
         (number == AETHER_SYS_THREAD_INTERRUPT && arguments[1] != 0)))
        return AETHER_INVALID;
    uint32_t rights = number == AETHER_SYS_GET_REGISTERS ||
                              number == AETHER_SYS_THREAD_INFO ||
                              number == AETHER_SYS_THREAD_SCHEDULER_INFO
                          ? AETHER_RIGHT_INSPECT
                          : AETHER_RIGHT_MANAGE;
    struct resource *resource;
    int result;
    if ((number == AETHER_SYS_THREAD_INFO ||
         number == AETHER_SYS_THREAD_SCHEDULER ||
         number == AETHER_SYS_THREAD_SCHEDULER_INFO ||
         number == AETHER_SYS_THREAD_INTERRUPT) &&
        arguments[0] == AETHER_CURRENT_THREAD) {
        resource = &thread_current()->resource;
        result = resource_get(resource) ? AETHER_OK : AETHER_LIMIT;
    } else {
        result = lookup(arguments[0], AETHER_THREAD, rights, &resource);
    }
    if (result != AETHER_OK)
        return result;
    struct thread *thread = (struct thread *)resource;
    if (number == AETHER_SYS_GET_REGISTERS ||
        number == AETHER_SYS_SET_REGISTERS) {
        struct aether_registers registers;
        if (number == AETHER_SYS_GET_REGISTERS) {
            result = thread_get_registers(thread, &registers);
            if (result == AETHER_OK)
                result = copy_out(arguments[1], &registers, sizeof(registers));
        } else {
            result = copy_in(&registers, arguments[1], sizeof(registers));
            if (result == AETHER_OK)
                result = thread_set_registers(thread, &registers);
        }
    } else if (number == AETHER_SYS_THREAD_INFO) {
        struct aether_thread_info info;
        result = thread_get_info(thread, &info);
        if (result == AETHER_OK)
            result = copy_out(arguments[1], &info, sizeof(info));
    } else if (number == AETHER_SYS_THREAD_SCHEDULER) {
        if (arguments[1] > UINT32_MAX || arguments[2] > UINT32_MAX ||
            arguments[3] != 0 || arguments[4] != 0 || arguments[5] != 0)
            result = AETHER_INVALID;
        else
            result = scheduler_thread_set_policy(thread, (uint32_t)arguments[1],
                                                 (uint32_t)arguments[2]);
    } else if (number == AETHER_SYS_THREAD_SCHEDULER_INFO) {
        struct aether_thread_scheduler scheduler;
        result = arguments[2] != 0 || arguments[3] != 0 || arguments[4] != 0 ||
                         arguments[5] != 0
                     ? AETHER_INVALID
                     : scheduler_thread_get_policy(thread, &scheduler);
        if (result == AETHER_OK)
            result = copy_out(arguments[1], &scheduler, sizeof(scheduler));
    } else if (number == AETHER_SYS_STOP_THREAD) {
        thread_stop(thread, AETHER_EXIT_TERMINATED, (int64_t)arguments[1]);
    } else if (number == AETHER_SYS_THREAD_INTERRUPT) {
        result = thread_interrupt(thread);
    } else {
        result = number == AETHER_SYS_BLOCK_THREAD ? thread_block(thread)
                                                   : thread_unblock(thread);
    }
    resource_put(resource);
    return result;
}

static int64_t control_program(uint64_t number, const uint64_t arguments[6]) {
    if (arguments[2] != 0 || arguments[3] != 0 || arguments[4] != 0 ||
        arguments[5] != 0)
        return AETHER_INVALID;
    struct resource *anchor;
    uint32_t rights = AETHER_RIGHT_MANAGE | AETHER_RIGHT_GROUP;
    if (number == AETHER_SYS_PROGRAM_INFO)
        rights = AETHER_RIGHT_GROUP | AETHER_RIGHT_INSPECT;
    if (number == AETHER_SYS_PROGRAM_THREAD ||
        number == AETHER_SYS_PROGRAM_THREAD_AT)
        rights |= AETHER_RIGHT_INSPECT | AETHER_RIGHT_DUPLICATE |
                  AETHER_RIGHT_TRANSFER;
    int result;
    if (arguments[0] == AETHER_CURRENT_THREAD) {
        anchor = &thread_current()->resource;
        result = resource_get(anchor) ? AETHER_OK : AETHER_LIMIT;
    } else {
        result = lookup(arguments[0], AETHER_THREAD, rights, &anchor);
    }
    if (result != AETHER_OK)
        return result;
    aether_handle_t handle = 0;
    if (number == AETHER_SYS_STOP_PROGRAM) {
        result = program_stop((struct thread *)anchor, AETHER_EXIT_TERMINATED,
                              (int64_t)arguments[1]);
    } else if (number == AETHER_SYS_PAUSE_PROGRAM ||
               number == AETHER_SYS_RESUME_PROGRAM) {
        result = arguments[1] != 0
                     ? AETHER_INVALID
                     : program_set_paused((struct thread *)anchor,
                                          number == AETHER_SYS_PAUSE_PROGRAM);
    } else if (number == AETHER_SYS_PROGRAM_INFO) {
        struct aether_program_info info;
        result = program_get_info((struct thread *)anchor, &info);
        if (result == AETHER_OK)
            result = copy_out(arguments[1], &info, sizeof(info));
    } else {
        struct thread *thread = number == AETHER_SYS_PROGRAM_THREAD_AT
                                    ? program_thread_at((struct thread *)anchor,
                                                        arguments[1], &result)
                                    : program_thread((struct thread *)anchor,
                                                     arguments[1], &result);
        if (thread != NULL) {
            result = handle_install(
                thread_handle_space(thread_current()), &thread->resource,
                AETHER_RIGHT_MANAGE | AETHER_RIGHT_INSPECT |
                    AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER,
                &handle);
            resource_put(&thread->resource);
        }
    }
    resource_put(anchor);
    return result == AETHER_OK ? (int64_t)handle : result;
}

static int user_log(uint64_t level, uint64_t pointer, uint64_t length,
                    uint64_t flags) {
    if (level > AETHER_LOG_ERROR || length > AETHER_LOG_LIMIT ||
        (flags != 0 && flags != AETHER_LOG_RECORD_ONLY &&
         flags != AETHER_LOG_STREAM))
        return AETHER_INVALID;
    char buffer[AETHER_LOG_LIMIT];
    int result = copy_in(buffer, pointer, (size_t)length);
    if (result == AETHER_OK) {
        if (flags == AETHER_LOG_RECORD_ONLY)
            log_capture(buffer, (size_t)length);
        else if (flags == AETHER_LOG_STREAM)
            log_stream((enum log_level)level, buffer, (size_t)length);
        else
            log_write((enum log_level)level, buffer, (size_t)length);
    }
    return result;
}

/* The calls the scheduler counts as IPC: the ones a program makes to talk to a
 * server. */
static bool is_ipc_syscall(uint64_t number) {
    return (number >= AETHER_SYS_CHANNEL_SEND &&
            number <= AETHER_SYS_WAIT_SOURCES) ||
           number == AETHER_SYS_CHANNEL_STATUS ||
           number == AETHER_SYS_CHANNEL_NOTIFY ||
           (number >= AETHER_SYS_FUTEX_WAIT && number <= AETHER_SYS_FUTEX_WAKE);
}

static int wait_handles(const uint64_t arguments[6], bool programs,
                        const struct aether_futex_wait *words, size_t n_words) {
    const size_t stride = sizeof(struct aether_queue_wait) +
                          sizeof(struct wait_target) +
                          sizeof(struct handle_query) + 2 * sizeof(void *);
    if (arguments[1] > SIZE_MAX / stride)
        return AETHER_INVALID;
    size_t count = (size_t)arguments[1];
    if (!count)
        return wait_sources(NULL, 0, words, n_words, arguments[2]);
    /* Small calls avoid allocation. Larger sets have one temporary
     * allocation, separate from the wait links retained by the scheduler. */
    union {
        struct aether_queue_wait queues[4];
        aether_handle_t programs[4];
    } local;
    struct wait_target small_targets[ARRAY_SIZE(local.queues)];
    struct handle_query small_queries[ARRAY_SIZE(local.queues)];
    struct resource *small_seen[ARRAY_SIZE(local.queues) * 2];
    void *observed = &local;
    struct wait_target *targets = small_targets;
    struct handle_query *queries = small_queries;
    struct resource **seen = small_seen;
    if (count > ARRAY_SIZE(local.queues)) {
        observed = heap_alloc(count * stride);
        if (!observed)
            return AETHER_NO_MEMORY;
        targets = (void *)((struct aether_queue_wait *)observed + count);
        queries = (void *)(targets + count);
        seen = (void *)(queries + count);
    }
    const aether_handle_t *anchors = observed;
    const struct aether_queue_wait *queues = observed;
    size_t bytes = count * (programs ? sizeof(*anchors) : sizeof(*queues));
    int result = copy_in(observed, arguments[0], bytes);
    if (!result) {
        for (size_t i = 0; i < count; ++i)
            queries[i] =
                programs ? (struct handle_query){anchors[i], AETHER_THREAD,
                                                 AETHER_RIGHT_GROUP |
                                                     AETHER_RIGHT_INSPECT,
                                                 NULL}
                         : (struct handle_query){queues[i].queue, AETHER_QUEUE,
                                                 AETHER_RIGHT_READ, NULL};
        result = handle_lookup_many(thread_handle_space(thread_current()),
                                    queries, count);
    }
    if (!result) {
        bool pending = false;
        memset(seen, 0, count * 2 * sizeof(*seen));
        for (size_t i = 0; i < count; ++i) {
            struct resource *resource = queries[i].resource;
            uintptr_t key = (uintptr_t)resource >> 4;
            size_t slot = (key ^ (key >> 9)) % (count * 2);
            while (seen[slot] && seen[slot] != resource)
                slot = (slot + 1) % (count * 2);
            if (seen[slot]) {
                result = AETHER_INVALID;
                break;
            }
            seen[slot] = resource;
            if (programs) {
                struct thread *thread = (struct thread *)resource;
                targets[i] =
                    (struct wait_target){.resource = resource,
                                         .source = program_exit_source(thread)};
                continue;
            }
            struct queue *queue = (struct queue *)resource;
            uint64_t sequence = queues[i].sequence;
            if (sequence == AETHER_QUEUE_WAIT_NEXT) {
                sequence = queue_sequence(queue);
                pending = pending || queue_pending(queue);
            }
            targets[i] =
                (struct wait_target){.resource = resource,
                                     .source = queue_wait_source(queue),
                                     .sequence = sequence};
        }
        if (!result && !pending)
            result = wait_sources(targets, count, words, n_words, arguments[2]);
        for (size_t i = 0; i < count; ++i)
            resource_put(queries[i].resource);
    }
    if (observed != &local)
        (void)heap_free(observed);
    return result;
}

static int wait_many(const uint64_t arguments[6], bool programs) {
    if (arguments[5] || (!arguments[4] && arguments[3]) ||
        arguments[4] > SIZE_MAX / sizeof(struct aether_futex_wait))
        return AETHER_INVALID;
    size_t count = (size_t)arguments[4];
    if (count == 0)
        return wait_handles(arguments, programs, NULL, 0);
    struct aether_futex_wait local[8];
    struct aether_futex_wait *words =
        count <= ARRAY_SIZE(local) ? local : heap_alloc(count * sizeof(*words));
    if (words == NULL)
        return AETHER_NO_MEMORY;
    int result = copy_in(words, arguments[3], count * sizeof(*words));
    if (result == AETHER_OK)
        result = wait_handles(arguments, programs, words, count);
    if (words != local)
        heap_free(words);
    return result;
}

static int wait_thread(const uint64_t arguments[6]) {
    if (arguments[2] || arguments[3] || arguments[4] || arguments[5])
        return AETHER_INVALID;
    struct resource *resource;
    int status =
        lookup(arguments[0], AETHER_THREAD, AETHER_RIGHT_INSPECT, &resource);
    if (status != AETHER_OK)
        return status;
    struct thread *thread = (struct thread *)resource;
    if (thread == thread_current()) {
        status = AETHER_INVALID;
    } else {
        const struct wait_target target = {.resource = resource,
                                           .source = &thread->exited};
        status = wait_current(&target, 1, arguments[1]);
    }
    resource_put(resource);
    return status;
}

int64_t syscall_dispatch(uint64_t number, const uint64_t arguments[6]) {
    if (is_ipc_syscall(number))
        scheduler_note_ipc();
    switch (number) {
    case AETHER_SYS_CHANNEL_STATUS:
    case AETHER_SYS_CHANNEL_CLOSE: {
        if (arguments[1] != 0 || arguments[2] != 0 || arguments[3] != 0 ||
            arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        struct resource *resource;
        int result =
            lookup(arguments[0], AETHER_CHANNEL,
                   number == AETHER_SYS_CHANNEL_CLOSE ? AETHER_RIGHT_MANAGE
                                                      : AETHER_RIGHT_WRITE,
                   &resource);
        if (result == AETHER_OK) {
            if (number == AETHER_SYS_CHANNEL_CLOSE)
                channel_close((struct channel *)resource);
            else
                result = channel_status((struct channel *)resource);
            resource_put(resource);
        }
        return result;
    }
    case AETHER_SYS_FUTEX_GUARD: {
        if (arguments[1] || arguments[2] || arguments[3] || arguments[4] ||
            arguments[5])
            return AETHER_INVALID;
        int error;
        struct resource *guard = futex_guard_create(arguments[0], &error);
        return guard ? install(guard) : error;
    }
    case AETHER_SYS_FUTEX_WAIT:
    case AETHER_SYS_FUTEX_WAKE:
        if (arguments[1] > UINT32_MAX || arguments[3] != 0 ||
            arguments[4] != 0 || arguments[5] != 0 ||
            (number == AETHER_SYS_FUTEX_WAKE && arguments[2] != 0))
            return AETHER_INVALID;
        return number == AETHER_SYS_FUTEX_WAIT
                   ? futex_wait(arguments[0], (uint32_t)arguments[1],
                                arguments[2])
                   : futex_wake(arguments[0], (uint32_t)arguments[1]);
    case AETHER_SYS_CHANNEL_MAP:
    case AETHER_SYS_CHANNEL_NOTIFY: {
        if (arguments[1] != 0 || arguments[2] != 0 || arguments[3] != 0 ||
            arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        struct resource *resource;
        int64_t result =
            lookup(arguments[0], AETHER_CHANNEL, AETHER_RIGHT_WRITE, &resource);
        if (result == AETHER_OK) {
            struct channel *channel = (struct channel *)resource;
            struct thread *current = thread_current();
            const struct ipc_sender sender = {
                .thread = current->identifier,
                .program = thread_program_identifier(current),
                .identity = thread_identity(current),
                .cpu = (uint32_t)arch_cpu_current()->index};
            result = number == AETHER_SYS_CHANNEL_MAP
                         ? channel_map(channel, thread_address_space(current),
                                       &sender)
                         : channel_notify(channel);
            resource_put(resource);
        }
        return result;
    }
    case AETHER_SYS_WAIT_QUEUE: {
        if (arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        struct handle_query queries[] = {
            {arguments[0], AETHER_QUEUE, AETHER_RIGHT_READ, NULL},
            {arguments[3], AETHER_CHANNEL, AETHER_RIGHT_WRITE, NULL}};
        int result = handle_lookup_many(thread_handle_space(thread_current()),
                                        queries, arguments[3] != 0 ? 2 : 1);
        if (result == AETHER_OK) {
            struct queue *queue = (struct queue *)queries[0].resource;
            if (arguments[3] != 0)
                (void)channel_notify((struct channel *)queries[1].resource);
            uint64_t sequence = arguments[1] == AETHER_QUEUE_WAIT_NEXT
                                    ? queue_sequence(queue)
                                    : arguments[1];
            bool pending =
                arguments[1] == AETHER_QUEUE_WAIT_NEXT && queue_pending(queue);
            const struct wait_target target = {.resource = queries[0].resource,
                                               .source =
                                                   queue_wait_source(queue),
                                               .sequence = sequence};
            if (pending)
                result = AETHER_OK;
            else {
                scheduler_ipc_peer(queue_producer_cpu(queue));
                result = wait_current(&target, 1, arguments[2]);
                scheduler_ipc_peer(AETHER_CPU_ANY);
            }
            resource_put(queries[0].resource);
            if (arguments[3] != 0)
                resource_put(queries[1].resource);
        }
        return result;
    }
    case AETHER_SYS_WAIT_PROGRAMS:
    case AETHER_SYS_WAIT_SOURCES:
        return wait_many(arguments, number == AETHER_SYS_WAIT_PROGRAMS);
    case AETHER_SYS_WAIT_THREAD:
        return wait_thread(arguments);
    case AETHER_SYS_QUEUE_WATCH:
    case AETHER_SYS_QUEUE_UNWATCH: {
        if (arguments[3] != 0 || arguments[4] != 0 || arguments[5] != 0 ||
            (number == AETHER_SYS_QUEUE_UNWATCH && arguments[2] != 0))
            return AETHER_INVALID;
        /* Reading the target is what watching it is for, and writing the
         * watcher is what being told is: the telling is a message put in it. */
        struct resource *watcher;
        int result =
            lookup(arguments[0], AETHER_QUEUE, AETHER_RIGHT_WRITE, &watcher);
        if (result != AETHER_OK)
            return result;
        struct resource *target;
        result = lookup(arguments[1], AETHER_QUEUE, AETHER_RIGHT_READ, &target);
        if (result == AETHER_OK) {
            result = number == AETHER_SYS_QUEUE_WATCH
                         ? queue_watch((struct queue *)target,
                                       (struct queue *)watcher, arguments[2])
                         : queue_unwatch((struct queue *)target,
                                         (struct queue *)watcher);
            resource_put(target);
        }
        resource_put(watcher);
        return result;
    }
    case AETHER_SYS_DEVICE_OPEN:
    case AETHER_SYS_DMA_CREATE:
    case AETHER_SYS_DMA_INFO:
    case AETHER_SYS_DMA_RUN:
    case AETHER_SYS_DMA_SYNC: {
        /* Which slots a call uses is the call's, and the slots it does not use
         * are zero. */
        bool shaped;
        if (number == AETHER_SYS_DMA_SYNC) {
            shaped = arguments[4] == 0 && arguments[5] == 0;
        } else if (number == AETHER_SYS_DMA_RUN) {
            shaped = arguments[1] <= UINT32_MAX && arguments[3] <= 1 &&
                     arguments[4] == 0 && arguments[5] == 0;
        } else if (number == AETHER_SYS_DMA_CREATE) {
            shaped = arguments[2] <= AETHER_DMA_ANY_RUNS && arguments[3] == 0 &&
                     arguments[4] == 0 && arguments[5] == 0;
        } else {
            shaped = arguments[2] == 0 && arguments[3] == 0 &&
                     arguments[4] == 0 && arguments[5] == 0;
        }
        if (!shaped)
            return AETHER_INVALID;
        /* Physical addresses are for the driver, not a holder of a copy. */
        uint32_t rights = (number == AETHER_SYS_DMA_INFO ||
                           (number == AETHER_SYS_DMA_RUN && arguments[3] == 0))
                              ? AETHER_RIGHT_INSPECT
                              : AETHER_RIGHT_MANAGE;
        struct resource *resource;
        int64_t result = lookup(arguments[0], AETHER_MEMORY, rights, &resource);
        if (result != AETHER_OK)
            return result;
        struct memory *memory = (struct memory *)resource;
        if (number == AETHER_SYS_DEVICE_OPEN ||
            number == AETHER_SYS_DMA_CREATE) {
            int error = AETHER_INVALID;
            struct memory *created = NULL;
            if (number == AETHER_SYS_DEVICE_OPEN) {
                if (arguments[1] <= UINT32_MAX)
                    created =
                        device_open(memory, (uint32_t)arguments[1], &error);
            } else if (arguments[2] == AETHER_DMA_ANY_RUNS) {
                created = device_dma_create_runs(memory, (size_t)arguments[1],
                                                 &error);
            } else {
                created =
                    device_dma_create(memory, (size_t)arguments[1], &error);
            }
            result = created != NULL ? install(&created->resource) : error;
        } else if (number == AETHER_SYS_DMA_INFO) {
            if (memory->kind != MEMORY_DMA && memory->slice_source == NULL) {
                result = AETHER_WRONG_TYPE;
            } else {
                /* A slice answers its first page's CPU address, which is what
                 * two holders of one slice can compare. */
                struct aether_dma_info info = {memory->slice_source != NULL
                                                   ? memory->physical
                                                   : memory->dma_address,
                                               memory->size};
                result = copy_out(arguments[1], &info, sizeof(info));
            }
        } else if (number == AETHER_SYS_DMA_RUN) {
            /* A run is asked for by position and the walk ends when one is not
             * there, which is the shape a caller wants: it does not have to be
             * told how many there are to read them all. */
            struct aether_dma_run run;
            result = device_dma_run(memory, (uint32_t)arguments[1],
                                    arguments[3] != 0, &run);
            if (result == AETHER_OK)
                result = copy_out(arguments[2], &run, sizeof(run));
        } else {
            result = arguments[3] > UINT32_MAX
                         ? AETHER_INVALID
                         : device_dma_sync(memory, (size_t)arguments[1],
                                           (size_t)arguments[2],
                                           (uint32_t)arguments[3]);
        }
        resource_put(resource);
        return result;
    }
    case AETHER_SYS_DEVICE_ACCESS: {
        if (arguments[1] > 1 || arguments[2] != 0 || arguments[3] != 0 ||
            arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        struct resource *resource;
        int result =
            lookup(arguments[0], AETHER_MEMORY, AETHER_RIGHT_MANAGE, &resource);
        if (result == AETHER_OK) {
            result =
                device_access((struct memory *)resource, arguments[1] != 0);
            resource_put(resource);
        }
        return result;
    }
    case AETHER_SYS_DEVICE_CONSOLE_CLAIM: {
        if (arguments[2] || arguments[3] || arguments[4] || arguments[5])
            return AETHER_INVALID;
        struct resource *authority, *uart;
        int64_t result = lookup(arguments[0], AETHER_MEMORY,
                                AETHER_RIGHT_MANAGE, &authority);
        if (result)
            return result;
        result =
            lookup(arguments[1], AETHER_MEMORY, AETHER_RIGHT_MANAGE, &uart);
        if (!result) {
            result = device_console_claim((struct memory *)authority,
                                          (struct memory *)uart);
            resource_put(uart);
        }
        resource_put(authority);
        return result;
    }
    case AETHER_SYS_DEVICE_IRQ: {
        if (arguments[1] > UINT32_MAX || arguments[2] > UINT32_MAX ||
            arguments[5] || (!arguments[3] && arguments[4]))
            return AETHER_INVALID;
        struct resource *authority, *channel = NULL;
        int result = lookup(arguments[0], AETHER_MEMORY, AETHER_RIGHT_MANAGE,
                            &authority);
        if (result)
            return result;
        if (arguments[3])
            result = lookup(arguments[3], AETHER_CHANNEL, AETHER_RIGHT_WRITE,
                            &channel);
        if (!result)
            result = device_irq((struct memory *)authority,
                                (uint32_t)arguments[1], (uint32_t)arguments[2],
                                (struct channel *)channel, arguments[4]);
        if (channel)
            resource_put(channel);
        resource_put(authority);
        return result;
    }
    case AETHER_SYS_DEVICE_CONFIG: {
        if (arguments[1] > UINT32_MAX || arguments[2] > UINT32_MAX ||
            arguments[3] > UINT32_MAX || arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        struct resource *resource;
        int result =
            lookup(arguments[0], AETHER_MEMORY, AETHER_RIGHT_MANAGE, &resource);
        if (result != AETHER_OK)
            return result;
        uint32_t value = 0;
        result = device_config_read(
            (struct memory *)resource, (uint32_t)arguments[1],
            (uint32_t)arguments[2], (uint32_t)arguments[3], &value);
        resource_put(resource);
        return result == AETHER_OK ? (int64_t)value : result;
    }
    case AETHER_SYS_DEVICE_PCI_CONFIG: {
        if (arguments[1] > UINT32_MAX || arguments[2] > UINT32_MAX ||
            arguments[3] > UINT32_MAX || arguments[4] > 1 ||
            arguments[5] != 0 || (arguments[4] == 0 && arguments[3] != 0))
            return AETHER_INVALID;
        bool write = arguments[4] != 0;
        struct resource *resource;
        int result =
            lookup(arguments[0], AETHER_MEMORY,
                   write ? AETHER_RIGHT_MANAGE : AETHER_RIGHT_READ, &resource);
        if (result != AETHER_OK)
            return result;
        uint32_t value = (uint32_t)arguments[3];
        result = device_config_access((struct memory *)resource,
                                      (uint32_t)arguments[1],
                                      (uint32_t)arguments[2], &value, write);
        resource_put(resource);
        return result == AETHER_OK && !write ? (int64_t)value : result;
    }
    case AETHER_SYS_MEMORY_BUSY:
    case AETHER_SYS_MEMORY_SAME: {
        bool busy = number == AETHER_SYS_MEMORY_BUSY;
        if ((busy && arguments[1]) || arguments[2] || arguments[3] ||
            arguments[4] || arguments[5])
            return AETHER_INVALID;
        struct resource *resource;
        int result = lookup(arguments[0], AETHER_MEMORY,
                            busy ? AETHER_RIGHT_MANAGE : AETHER_RIGHT_INSPECT,
                            &resource);
        if (result != AETHER_OK)
            return result;
        if (busy) {
            /* lookup holds one reference in addition to the queried handle. */
            result = atomic_load_explicit(&resource->references,
                                          memory_order_acquire) > 2;
        } else {
            struct resource *other;
            result = lookup(arguments[1], AETHER_MEMORY, AETHER_RIGHT_INSPECT,
                            &other);
            if (result == AETHER_OK) {
                result = resource == other;
                resource_put(other);
            }
        }
        resource_put(resource);
        return result;
    }
    case AETHER_SYS_DEVICE_GATHER: {
        size_t count = (size_t)arguments[2];
        if (!count ||
            arguments[2] > SIZE_MAX / sizeof(struct aether_device_range) ||
            arguments[3] > UINT32_MAX || arguments[4] > UINT32_MAX ||
            arguments[5])
            return AETHER_INVALID;
        struct resource *resource;
        int error =
            lookup(arguments[0], AETHER_MEMORY, AETHER_RIGHT_MANAGE, &resource);
        if (error != AETHER_OK)
            return error;
        size_t bytes = count * sizeof(struct aether_device_range);
        struct aether_device_range *ranges = heap_alloc(bytes);
        struct memory *slice = NULL;
        error =
            ranges ? copy_in(ranges, arguments[1], bytes) : AETHER_NO_MEMORY;
        if (error == AETHER_OK)
            slice = device_gather((struct memory *)resource, ranges, count,
                                  (uint32_t)arguments[3],
                                  (uint32_t)arguments[4], &error);
        if (ranges)
            heap_free(ranges);
        resource_put(resource);
        return slice ? install(&slice->resource) : error;
    }
    case AETHER_SYS_DEVICE_SLICE: {
        if (arguments[1] > USER_LIMIT || arguments[2] > USER_LIMIT ||
            arguments[3] > UINT32_MAX || arguments[4] > UINT32_MAX ||
            arguments[5] != 0)
            return AETHER_INVALID;
        struct resource *resource;
        int result =
            lookup(arguments[0], AETHER_MEMORY, AETHER_RIGHT_MANAGE, &resource);
        if (result != AETHER_OK)
            return result;
        int error = AETHER_INVALID;
        struct memory *slice =
            device_slice((struct memory *)resource, (size_t)arguments[1],
                         (size_t)arguments[2], (uint32_t)arguments[3],
                         (uint32_t)arguments[4], &error);
        resource_put(resource);
        return slice != NULL ? install(&slice->resource) : error;
    }
    case AETHER_SYS_GET_KERNEL_INFO:
        if (arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        return kernel_info_read(thread_address_space(thread_current()),
                                arguments[0], arguments[1], arguments[2],
                                (size_t)arguments[3]);
    case AETHER_SYS_QUEUE_CREATE: {
        uint64_t capacity = arguments[0];
        if (capacity < 2 || capacity > AETHER_QUEUE_MAX_CAPACITY ||
            (capacity & (capacity - 1)) != 0)
            return AETHER_INVALID;
        struct queue *queue = queue_create((uint32_t)capacity);
        return install(queue != NULL ? queue_resource(queue) : NULL);
    }
    case AETHER_SYS_QUEUE_MAP:
    case AETHER_SYS_QUEUE_CLAIM:
    case AETHER_SYS_CHANNEL_CREATE: {
        if (number == AETHER_SYS_CHANNEL_CREATE &&
            (arguments[2] != 0 || arguments[3] != 0 || arguments[4] != 0 ||
             arguments[5] != 0))
            return AETHER_INVALID;
        if (number == AETHER_SYS_QUEUE_MAP &&
            (arguments[3] != 0 || arguments[4] != 0 || arguments[5] != 0))
            return AETHER_INVALID;
        struct resource *resource;
        uint32_t rights = number == AETHER_SYS_CHANNEL_CREATE
                              ? AETHER_RIGHT_WRITE
                              : AETHER_RIGHT_READ;
        if (number == AETHER_SYS_QUEUE_MAP)
            rights |= AETHER_RIGHT_MAP;
        int64_t result = lookup(arguments[0], AETHER_QUEUE, rights, &resource);
        if (result != AETHER_OK)
            return result;
        struct queue *queue = (struct queue *)resource;
        if (number == AETHER_SYS_QUEUE_MAP) {
            struct resource *space;
            result = select_space(arguments[1], AETHER_ADDRESS_SPACE, &space);
            if (result == AETHER_OK) {
                uint64_t address = arguments[2];
                result = queue_map(queue, (struct address_space *)space,
                                   address, address != 0, &address);
                if (result == AETHER_OK)
                    result = (int64_t)address;
                resource_put(space);
            }
        } else if (number == AETHER_SYS_QUEUE_CLAIM) {
            result = queue_claim(queue, arguments[1],
                                 thread_handle_space(thread_current()));
        } else {
            struct channel *channel =
                channel_create_tagged(queue, arguments[1]);
            result =
                install(channel != NULL ? channel_resource(channel) : NULL);
        }
        resource_put(resource);
        return result;
    }
    case AETHER_SYS_CHANNEL_SEND:
    case AETHER_SYS_CHANNEL_SEND_INLINE: {
        struct aether_message message;
        int result;
        if (number == AETHER_SYS_CHANNEL_SEND_INLINE) {
            if (UNLIKELY(arguments[2] > 24))
                return AETHER_INVALID;
            inline_message(&message, arguments[1], (uint32_t)arguments[2],
                           &arguments[3]);
            result = AETHER_OK;
        } else {
            result = copy_in(&message, arguments[1], sizeof(message));
        }
        if (UNLIKELY(result != AETHER_OK))
            return result;
        struct resource *resource;
        result =
            lookup(arguments[0], AETHER_CHANNEL, AETHER_RIGHT_WRITE, &resource);
        if (LIKELY(result == AETHER_OK)) {
            struct thread *current = thread_current();
            const struct ipc_sender sender = {
                .thread = current->identifier,
                .identity = thread_identity(current),
                .program = thread_program_identifier(current)};
            result =
                channel_send((struct channel *)resource,
                             thread_handle_space(current), &message, &sender);
            resource_put(resource);
        }
        return result;
    }
    case AETHER_SYS_CLOCK:
        if (arguments[0] == AETHER_CLOCK_MONOTONIC)
            return (int64_t)arch_time_ns();
        if (arguments[0] == AETHER_CLOCK_RTC ||
            arguments[0] == AETHER_CLOCK_REALTIME) {
            uint64_t nanoseconds;
            if (!clock_realtime_ns(&nanoseconds))
                return AETHER_NOT_SUPPORTED;
            return (int64_t)(arguments[0] == AETHER_CLOCK_RTC
                                 ? nanoseconds / UINT64_C(1000000000)
                                 : nanoseconds);
        }
        return AETHER_INVALID;
    case AETHER_SYS_HANDLE_SPACE_CREATE: {
        struct handle_space *space = handle_space_create();
        return install(space != NULL ? handle_space_resource(space) : NULL);
    }
    case AETHER_SYS_ADDRESS_SPACE_CREATE: {
        struct address_space *space = address_space_create();
        return install(space != NULL ? address_space_resource(space) : NULL);
    }
    case AETHER_SYS_MEMORY_CREATE: {
        if (arguments[1] > UINT32_MAX || arguments[0] == 0 ||
            arguments[0] > USER_LIMIT ||
            (arguments[2] & ~(uint64_t)AETHER_MEMORY_SHARED) != 0 ||
            !memory_protections_valid((uint32_t)arguments[1]))
            return AETHER_INVALID;
        struct memory *memory =
            memory_create((size_t)arguments[0], (uint32_t)arguments[1]);
        if (memory != NULL)
            memory->clone_shared = (arguments[2] & AETHER_MEMORY_SHARED) != 0;
        return install(memory != NULL ? &memory->resource : NULL);
    }
    case AETHER_SYS_MEMORY_SEAL: {
        struct resource *resource;
        int result =
            lookup(arguments[0], AETHER_MEMORY,
                   AETHER_RIGHT_MANAGE | AETHER_RIGHT_EXECUTE, &resource);
        if (result == AETHER_OK) {
            result = memory_seal((struct memory *)resource);
            resource_put(resource);
        }
        return result;
    }
    case AETHER_SYS_MEMORY_RESIZE: {
        /* The same rights sealing asks for: both say what the object is to be
         * from now on, and neither is something the holder of a mapping of it
         * may decide. */
        if (arguments[1] == 0 || arguments[1] > USER_LIMIT)
            return AETHER_INVALID;
        struct resource *resource;
        int result =
            lookup(arguments[0], AETHER_MEMORY,
                   AETHER_RIGHT_MANAGE | AETHER_RIGHT_EXECUTE, &resource);
        if (result == AETHER_OK) {
            result =
                memory_resize((struct memory *)resource, (size_t)arguments[1]);
            resource_put(resource);
        }
        return result;
    }
    case AETHER_SYS_MEMORY_COPY: {
        if (arguments[5] != 0 || arguments[4] == 0 || arguments[4] > USER_LIMIT)
            return AETHER_INVALID;
        struct resource *source;
        int result =
            lookup(arguments[0], AETHER_MEMORY, AETHER_RIGHT_READ, &source);
        if (result != AETHER_OK)
            return result;
        struct resource *destination;
        result = lookup(arguments[2], AETHER_MEMORY, AETHER_RIGHT_WRITE,
                        &destination);
        if (result == AETHER_OK) {
            result = memory_copy((struct memory *)source, arguments[1],
                                 (struct memory *)destination, arguments[3],
                                 (size_t)arguments[4]);
            resource_put(destination);
        }
        resource_put(source);
        return result;
    }
    case AETHER_SYS_MEMORY_READ:
    case AETHER_SYS_MEMORY_WRITE: {
        if (arguments[4] != 0 || arguments[5] != 0 || arguments[3] == 0 ||
            arguments[3] > USER_LIMIT || arguments[2] == 0 ||
            arguments[2] >= USER_LIMIT ||
            arguments[3] > USER_LIMIT - arguments[2])
            return AETHER_INVALID;
        bool write = number == AETHER_SYS_MEMORY_WRITE;
        struct resource *resource;
        int result =
            lookup(arguments[0], AETHER_MEMORY,
                   write ? AETHER_RIGHT_WRITE : AETHER_RIGHT_READ, &resource);
        if (result != AETHER_OK)
            return result;
        struct memory *memory = (struct memory *)resource;
        uint32_t permission = write ? AETHER_PROT_WRITE : AETHER_PROT_READ;
        if (memory->kind != MEMORY_PAGED ||
            (memory->protections & permission) == 0) {
            result = AETHER_DENIED;
        } else if (arguments[1] > memory->size ||
                   arguments[3] > memory->size - arguments[1]) {
            result = AETHER_INVALID;
        } else {
            uint8_t bytes[PAGE_SIZE];
            size_t done = 0;
            while (done < arguments[3]) {
                size_t within = (size_t)((arguments[1] + done) % PAGE_SIZE);
                size_t count = MIN((size_t)arguments[3] - done,
                                   (size_t)PAGE_SIZE - within);
                if (write) {
                    result = copy_in(bytes, arguments[2] + done, count);
                    if (result == AETHER_OK)
                        result = memory_write_fragment(
                            memory, (size_t)((arguments[1] + done) / PAGE_SIZE),
                            within, bytes, count);
                } else {
                    result = memory_read_fragment(
                        memory, (size_t)((arguments[1] + done) / PAGE_SIZE),
                        within, bytes, count);
                    if (result == AETHER_OK)
                        result = copy_out(arguments[2] + done, bytes, count);
                }
                if (result != AETHER_OK)
                    break;
                done += count;
            }
        }
        resource_put(resource);
        return result;
    }
    case AETHER_SYS_MEMORY_VIEW: {
        if (arguments[3] == 0 || arguments[3] > USER_LIMIT ||
            arguments[4] >= PAGE_SIZE || arguments[2] == 0 ||
            arguments[5] > UINT32_MAX ||
            !memory_protections_valid((uint32_t)arguments[5]))
            return AETHER_INVALID;
        struct resource *source;
        int result =
            lookup(arguments[0], AETHER_MEMORY, AETHER_RIGHT_READ, &source);
        if (result != AETHER_OK)
            return result;
        struct memory *original = (struct memory *)source;
        if (original->kind != MEMORY_PAGED || original->pager != NULL ||
            original->backing != NULL ||
            (original->protections & AETHER_PROT_WRITE) != 0 ||
            arguments[1] > original->size ||
            arguments[2] > original->size - arguments[1] ||
            arguments[4] > arguments[3] ||
            arguments[2] > arguments[3] - arguments[4]) {
            resource_put(source);
            return AETHER_INVALID;
        }
        struct memory *view = memory_view(
            original, (size_t)arguments[1], (size_t)arguments[2],
            (size_t)arguments[3], (size_t)arguments[4], (uint32_t)arguments[5]);
        resource_put(source);
        return install(view != NULL ? &view->resource : NULL);
    }
    case AETHER_SYS_MEMORY_PAGER: {
        struct resource *memory;
        int result = lookup(arguments[0], AETHER_MEMORY,
                            AETHER_RIGHT_MANAGE | AETHER_RIGHT_WRITE, &memory);
        if (result != AETHER_OK)
            return result;
        struct resource *channel;
        result =
            lookup(arguments[1], AETHER_CHANNEL, AETHER_RIGHT_WRITE, &channel);
        if (result == AETHER_OK) {
            result = memory_set_pager((struct memory *)memory,
                                      (struct channel *)channel, arguments[2]);
            resource_put(channel);
        }
        resource_put(memory);
        return result;
    }
    case AETHER_SYS_MEMORY_READY: {
        if (arguments[2] == 0)
            return AETHER_INVALID;
        struct resource *memory;
        int result =
            lookup(arguments[0], AETHER_MEMORY, AETHER_RIGHT_WRITE, &memory);
        if (result == AETHER_OK) {
            memory_supply((struct memory *)memory, (size_t)arguments[1],
                          (size_t)arguments[2]);
            resource_put(memory);
        }
        return result;
    }
    case AETHER_SYS_PROGRAM_NEXT: {
        if (arguments[2] || arguments[3] || arguments[4] || arguments[5])
            return AETHER_INVALID;
        struct aether_program_sample sample;
        int status = program_next(arguments[0], &sample);
        return status ? status
                      : copy_out(arguments[1], &sample, sizeof(sample));
    }
    case AETHER_SYS_PROGRAM_CONTROL:
        if (arguments[1] > UINT32_MAX || arguments[3] || arguments[4] ||
            arguments[5])
            return AETHER_INVALID;
        return program_control(arguments[0], (uint32_t)arguments[1],
                               (int64_t)arguments[2]);
    case AETHER_SYS_PROGRAM_REPLACE:
        return replace_program(arguments);
    case AETHER_SYS_THREAD_CREATE:
        return create_thread(arguments[0]);
    case AETHER_SYS_STOP_PROGRAM:
    case AETHER_SYS_PROGRAM_THREAD:
    case AETHER_SYS_PROGRAM_THREAD_AT:
    case AETHER_SYS_PROGRAM_INFO:
    case AETHER_SYS_PAUSE_PROGRAM:
    case AETHER_SYS_RESUME_PROGRAM:
        return control_program(number, arguments);
    case AETHER_SYS_THREAD_CLONE:
        return clone_thread(arguments);
    case AETHER_SYS_DESTROY_HANDLE:
        return handle_close(thread_handle_space(thread_current()),
                            arguments[0]);
    case AETHER_SYS_DUPLICATE_HANDLE:
        return duplicate(arguments);
    case AETHER_SYS_MAP:
    case AETHER_SYS_UNMAP:
    case AETHER_SYS_DISCARD:
    case AETHER_SYS_PROTECT:
    case AETHER_SYS_REMAP:
        return mapping(number, arguments);
    case AETHER_SYS_MINCORE:
        if (arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        return mincore(arguments[0], arguments[1], arguments[2], arguments[3]);
    case AETHER_SYS_GET_REGISTERS:
    case AETHER_SYS_SET_REGISTERS:
    case AETHER_SYS_THREAD_INFO:
    case AETHER_SYS_THREAD_SCHEDULER:
    case AETHER_SYS_THREAD_SCHEDULER_INFO:
    case AETHER_SYS_BLOCK_THREAD:
    case AETHER_SYS_UNBLOCK_THREAD:
    case AETHER_SYS_STOP_THREAD:
    case AETHER_SYS_THREAD_INTERRUPT:
        return control_thread(number, arguments);
    case AETHER_SYS_THREAD_SET_TLS:
        if (arguments[1] != 0 || arguments[2] != 0 || arguments[3] != 0 ||
            arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        return thread_set_tls(arguments[0]);
    case AETHER_SYS_THREAD_POINTER:
        if (arguments[0] > AETHER_THREAD_WRITE_AUX || arguments[2] != 0 ||
            arguments[3] != 0 || arguments[4] != 0 || arguments[5] != 0 ||
            ((arguments[0] & 1) == 0 && arguments[1] != 0))
            return AETHER_INVALID;
        return arch_thread_pointer(thread_current(), (uint32_t)arguments[0],
                                   arguments[1]);
#if defined(__x86_64__)
    case AETHER_SYS_FAULT_CONFIGURE:
        if (arguments[3] != 0 || arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        return thread_fault_configure(arguments[0], arguments[1], arguments[2]);
#endif
    case AETHER_SYS_INTERRUPT_CONFIGURE:
        if (arguments[2] != 0 || arguments[3] != 0 || arguments[4] != 0 ||
            arguments[5] != 0)
            return AETHER_INVALID;
        return thread_interrupt_configure(arguments[0], arguments[1]);
    case AETHER_SYS_SYNC_CODE:
        for (size_t index = 0; index < 6; ++index)
            if (arguments[index] != 0)
                return AETHER_INVALID;
        arch_user_sync_code(NULL);
        return AETHER_OK;
    case AETHER_SYS_CONTEXT_RESTORE: {
        if (arguments[1] != 0 || arguments[2] != 0 || arguments[3] != 0 ||
            arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        struct aether_registers registers;
        int result = copy_in(&registers, arguments[0], sizeof(registers));
        return result == AETHER_OK ? thread_context_restore(&registers)
                                   : result;
    }
    case AETHER_SYS_THREAD_EXIT:
        thread_stop(thread_current(), AETHER_EXIT_NORMAL,
                    (int64_t)arguments[0]);
        return AETHER_OK;
    case AETHER_SYS_PROGRAM_EXIT:
        if (arguments[1] != 0 || arguments[2] != 0 || arguments[3] != 0 ||
            arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        program_exit_current(AETHER_EXIT_NORMAL, (int64_t)arguments[0]);
        return AETHER_OK;
    case AETHER_SYS_YIELD:
        scheduler_yield();
        return AETHER_OK;
    case AETHER_SYS_LOG_PRINT:
        return user_log(arguments[0], arguments[1], arguments[2], arguments[3]);
    case AETHER_SYS_LOG_PANIC:
        (void)user_log(AETHER_LOG_ERROR, arguments[0], arguments[1], 0);
        thread_panic_current(AETHER_FAULT);
        return AETHER_OK;
    case AETHER_SYS_SYSTEM_SHUTDOWN:
        if (arguments[0] != 0 || arguments[1] != 0 || arguments[2] != 0 ||
            arguments[3] != 0 || arguments[4] != 0 || arguments[5] != 0)
            return AETHER_INVALID;
        if (!program_is_bootstrap(thread_current()))
            return AETHER_DENIED;
        arch_shutdown();
    default:
        return AETHER_NOT_SUPPORTED;
    }
}
