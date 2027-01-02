#include <kernel/thread.h>
#include <kernel/scheduler.h>
#include <kernel/heap.h>
#include <kernel/clone.h>
#include <arch/thread.h>

static atomic_uint_fast64_t next_identifier = 1;
static const _Atomic uint32_t exit_source_closed;

static void last_thread_capability(struct resource *resource) {
    thread_stop((struct thread *)resource, AETHER_EXIT_HANDLE_CLOSED, 0);
}

static void destroy_thread(struct resource *resource) {
    struct thread *thread = (struct thread *)resource;
    arch_thread_destroy(thread);
    program_detach(thread);
    program_release(thread);
}

static const struct resource_ops thread_ops = {last_thread_capability,
                                               destroy_thread};

static struct thread *allocate_thread(const struct aether_registers *registers,
                                      uint32_t affinity, uint32_t flags,
                                      int *error) {
    *error = AETHER_INVALID;
    if (!arch_registers_valid(registers))
        return NULL;
    bool service = (flags & AETHER_THREAD_SERVICE) != 0;
    struct cpu *cpu = scheduler_choose_cpu(affinity);
    if (cpu == NULL)
        return NULL;
    struct thread *thread = heap_alloc(sizeof(*thread));
    if (thread == NULL) {
        *error = AETHER_NO_MEMORY;
        return NULL;
    }
    thread->registers = *registers;
    resource_init(&thread->resource, AETHER_THREAD, &thread_ops);
    atomic_init(&thread->state, AETHER_THREAD_BLOCKED);
    atomic_init(&thread->exit_sequence, 0);
    thread->exited.sequence = &thread->exit_sequence;
    thread->exited.closed = &exit_source_closed;
    atomic_init(&thread->interrupt_pending, false);
    atomic_init(&thread->cpu, cpu);
    thread->affinity = affinity;
    thread->service = service;
    thread->switching = false;
    scheduler_thread_init(thread);
    uint64_t identifier =
        atomic_load_explicit(&next_identifier, memory_order_relaxed);
    do {
        if (identifier == UINT64_MAX) {
            (void)heap_free(thread);
            *error = AETHER_LIMIT;
            return NULL;
        }
    } while (!atomic_compare_exchange_weak_explicit(
        &next_identifier, &identifier, identifier + 1, memory_order_relaxed,
        memory_order_relaxed));
    thread->identifier = identifier;
    if (!arch_thread_create(thread)) {
        (void)heap_free(thread);
        *error = AETHER_NO_MEMORY;
        return NULL;
    }
    *error = AETHER_OK;
    return thread;
}

struct thread *thread_create(struct address_space *space,
                             struct handle_space *handles,
                             const struct aether_thread_options *options,
                             int *error) {
    *error = AETHER_INVALID;
    if ((options->reserved &
         ~(AETHER_THREAD_SERVICE | AETHER_THREAD_IDENTITY)) != 0)
        return NULL;
    struct aether_registers registers = {0};
    arch_thread_initialize(&registers, options);
    struct thread *thread =
        allocate_thread(&registers, options->cpu, options->reserved, error);
    if (thread == NULL)
        return NULL;
    *error = program_attach(
        thread, space, handles,
        options->reserved & AETHER_THREAD_IDENTITY ? &options->identity : NULL);
    if (*error != AETHER_OK) {
        resource_put(&thread->resource);
        return NULL;
    }
    /* The processor was picked before the program was known, and a thread is
     * placed for the program it belongs to: see scheduler_place_thread. */
    scheduler_place_thread(thread);
    return thread;
}

struct thread *thread_clone(struct thread *source, int *error) {
    struct aether_registers registers;
    *error = thread_snapshot_begin(source, &registers);
    if (*error != AETHER_OK)
        return NULL;
    struct program_snapshot snapshot = {0};
    *error = program_snapshot_begin(source, &snapshot);
    if (*error != AETHER_OK) {
        (void)thread_snapshot_end(source);
        return NULL;
    }
    struct resource_clone clone = {0};
    struct address_space *space =
        address_space_clone(snapshot.space, &clone, error);
    struct handle_space *handles = NULL;
    struct thread *thread = NULL;
    if (space != NULL) {
        handles = handle_space_create();
        *error = handles != NULL ? AETHER_OK : AETHER_NO_MEMORY;
    }
    if (*error == AETHER_OK)
        thread =
            allocate_thread(&registers, source->affinity,
                            source->service ? AETHER_THREAD_SERVICE : 0, error);
    if (*error == AETHER_OK)
        *error =
            resource_clone_bind(&clone, &source->resource, &thread->resource);
    if (*error == AETHER_OK)
        *error = handle_space_clone(snapshot.handles, handles, &clone);
    if (*error == AETHER_OK)
        *error = program_attach(thread, space, handles, NULL);
    if (*error == AETHER_OK) {
        struct aether_thread_scheduler scheduling;
        *error = scheduler_thread_get_policy(source, &scheduling);
        if (*error == AETHER_OK)
            *error = scheduler_thread_set_policy(thread, scheduling.policy,
                                                 scheduling.priority);
    }
    if (*error == AETHER_OK) {
        if (source == thread_current())
            arch_thread_frame_result(thread, AETHER_THREAD_CLONED);
        scheduler_place_thread(thread);
    }
    program_snapshot_end(&snapshot);
    int alive = thread_snapshot_end(source);
    if (*error == AETHER_OK)
        *error = alive;
    if (*error != AETHER_OK && thread != NULL) {
        thread_stop(thread, AETHER_EXIT_NORMAL, 0);
        resource_put(&thread->resource);
        thread = NULL;
    }
    resource_clone_dispose(&clone);
    if (handles != NULL)
        resource_put(handle_space_resource(handles));
    if (space != NULL)
        resource_put(address_space_resource(space));
    return thread;
}
