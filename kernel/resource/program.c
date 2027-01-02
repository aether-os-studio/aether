#include <kernel/thread.h>
#include <kernel/wait.h>
#include <kernel/scheduler.h>
#include <kernel/cpu.h>
#include <kernel/heap.h>
#include <aether/syscall.h>

#define ABORT_BATCH 32

struct program {
    struct program *next;
    struct address_space *space;
    struct handle_space *handles;
    struct thread *threads;
    size_t members;
    size_t references;
    uint64_t identifier, parent;
    struct aether_identity identity;
    int64_t exit_code;
    uint32_t exit_reason;
    bool aborted;
    bool bootstrap;
    atomic_bool paused;
    atomic_uint_fast64_t runtime_ns;
    atomic_uint_fast64_t ipc_calls;
    atomic_uint *placement;
    struct wait_source exited;
    _Atomic uint64_t exit_sequence;
    _Atomic uint32_t dead;
};

static struct program *programs;
static struct program_snapshot *snapshots;
static struct spinlock program_lock;
static uint64_t next_identifier = 1;

static void unlink_program(struct program *program) {
    struct program **link = &programs;
    while (*link != program)
        link = &(*link)->next;
    *link = program->next;
}

int program_attach(struct thread *thread, struct address_space *space,
                   struct handle_space *handles,
                   const struct aether_identity *identity) {
    struct thread *creator = thread_current();
    struct aether_identity inherited = thread_identity(creator);
    if (identity && (inherited.uid || identity->uid == AETHER_ID_UNCHANGED ||
                     identity->gid == AETHER_ID_UNCHANGED))
        return AETHER_DENIED;
    struct aether_identity assigned = identity ? *identity : inherited;
    uint64_t flags = spin_lock_irqsave(&program_lock);
    for (struct program_snapshot *snapshot = snapshots; snapshot != NULL;
         snapshot = snapshot->next) {
        if (snapshot->space == space || snapshot->handles == handles) {
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_BUSY;
        }
    }
    struct program *program = programs;
    while (program != NULL) {
        if (program->space == space || program->handles == handles) {
            if (program->identity.uid != assigned.uid ||
                program->identity.gid != assigned.gid) {
                spin_unlock_irqrestore(&program_lock, flags);
                return AETHER_DENIED;
            }
            if (program->space == space && program->handles == handles)
                break;
        }
        program = program->next;
    }
    if (program != NULL && program->aborted) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_CLOSED;
    }
    if (program != NULL && program->references == SIZE_MAX) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_LIMIT;
    }
    if (program == NULL) {
        if (next_identifier == UINT64_MAX) {
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_LIMIT;
        }
        program = heap_alloc(sizeof(*program));
        if (program == NULL) {
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_NO_MEMORY;
        }
        program->placement =
            heap_alloc(cpu_count() * sizeof(*program->placement));
        if (program->placement == NULL) {
            (void)heap_free(program);
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_NO_MEMORY;
        }
        if (!resource_get(address_space_resource(space))) {
            (void)heap_free(program->placement);
            (void)heap_free(program);
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_LIMIT;
        }
        if (!resource_get(handle_space_resource(handles))) {
            resource_put(address_space_resource(space));
            (void)heap_free(program->placement);
            (void)heap_free(program);
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_LIMIT;
        }
        program->space = space;
        program->bootstrap = false;
        atomic_init(&program->paused, false);
        atomic_init(&program->exit_sequence, 0);
        atomic_init(&program->dead, 0);
        program->exited.sequence = &program->exit_sequence;
        program->exited.closed = &program->dead;
        atomic_init(&program->runtime_ns, 0);
        atomic_init(&program->ipc_calls, 0);
        for (size_t index = 0; index < cpu_count(); ++index)
            atomic_init(&program->placement[index], 0);
        program->handles = handles;
        program->identity = assigned;
        program->parent = creator ? thread_program_identifier(creator) : 0;
        program->identifier = next_identifier++;
        program->next = programs;
        programs = program;
    }
    thread->program = program;
    thread->group = program;
    ++program->references;
    /* The thread was placed before this program was known, which is what makes
     * the count here the first one rather than a correction: a program's
     * threads are spread as they arrive, and this is the arrival. */
    atomic_fetch_add_explicit(
        &program->placement
             [atomic_load_explicit(&thread->cpu, memory_order_relaxed)->index],
        1, memory_order_relaxed);
    thread->program_next = program->threads;
    if (program->threads != NULL)
        program->threads->program_previous = thread;
    program->threads = thread;
    ++program->members;
    spin_unlock_irqrestore(&program_lock, flags);
    return AETHER_OK;
}

/* The loader has already built the page tables, capability table, stack
 * and bootstrap. No image parsing, paths or descriptor semantics in the
 * kernel. Claims on the new spaces are serialized with attach and clone. */
int program_replace(struct address_space *space, struct handle_space *handles,
                    const struct aether_thread_options *options) {
    struct aether_registers registers = {0};
    arch_thread_initialize(&registers, options);
    if (!arch_registers_valid(&registers))
        return AETHER_INVALID;
    struct thread *thread = thread_current();
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = thread->program;
    int status = AETHER_BUSY;
    if (!program || program->aborted) {
        status = AETHER_CLOSED;
        goto fail;
    }
    if (program->members != 1 || program_paused(thread))
        goto fail;
    for (struct program_snapshot *s = snapshots; s; s = s->next)
        if (s->program == program || s->space == space || s->handles == handles)
            goto fail;
    for (struct program *p = programs; p; p = p->next)
        if (p->space == space || p->handles == handles)
            goto fail;

    struct address_space *old_space = program->space;
    struct handle_space *old_handles = program->handles;
    /* Activation acquires its reference before changing the hardware root.
     * The program still owns the previous spaces until after the swap. */
    if (!address_space_activate(space)) {
        status = AETHER_LIMIT;
        goto fail;
    }
    program->space = space;
    program->handles = handles;
    spin_unlock_irqrestore(&program_lock, flags);

    (void)thread_interrupt_configure(0, 0);
    (void)thread_fault_configure(0, 0, 0);
    thread->registers = registers;
    thread->restore_pending = true;
    arch_thread_clear_io(thread);
    /* Dropping a handle can run a finalizer, including a program operation. */
    resource_put(handle_space_resource(old_handles));
    resource_put(address_space_resource(old_space));
    return AETHER_OK;
fail:
    spin_unlock_irqrestore(&program_lock, flags);
    return status;
}

int program_snapshot_begin(struct thread *thread,
                           struct program_snapshot *snapshot) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *source = thread->program;
    int result = AETHER_OK;
    if (source == NULL || source->aborted)
        result = AETHER_CLOSED;
    else if (source->references == SIZE_MAX)
        result = AETHER_LIMIT;
    if (result == AETHER_OK) {
        for (struct program *program = programs; program != NULL;
             program = program->next) {
            if (program != source && (program->space == source->space ||
                                      program->handles == source->handles)) {
                result = AETHER_BUSY;
                break;
            }
        }
    }
    if (result == AETHER_OK) {
        for (struct program_snapshot *other = snapshots; other != NULL;
             other = other->next) {
            if (other->space == source->space ||
                other->handles == source->handles) {
                result = AETHER_BUSY;
                break;
            }
        }
    }
    if (result == AETHER_OK) {
        if (!resource_get(address_space_resource(source->space))) {
            result = AETHER_LIMIT;
        } else if (!resource_get(handle_space_resource(source->handles))) {
            resource_put(address_space_resource(source->space));
            result = AETHER_LIMIT;
        } else {
            *snapshot = (struct program_snapshot){
                .next = snapshots,
                .space = source->space,
                .handles = source->handles,
                .program = source,
                .was_paused = atomic_load_explicit(&source->paused,
                                                   memory_order_relaxed)};
            ++source->references;
            atomic_store_explicit(&source->paused, true, memory_order_release);
            snapshots = snapshot;
        }
    }
    spin_unlock_irqrestore(&program_lock, flags);
    if (result == AETHER_OK) {
        /* The snapshot blocks new threads from attaching. */
        scheduler_kick_all();
        uint64_t deadline = arch_time_ns() + UINT64_C(100000000);
        while (!scheduler_program_quiescent(thread)) {
            if (arch_time_ns() >= deadline) {
                program_snapshot_end(snapshot);
                return AETHER_BUSY;
            }
            arch_relax();
        }
    }
    return result;
}

void program_snapshot_end(struct program_snapshot *snapshot) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program_snapshot **link = &snapshots;
    while (*link != NULL && *link != snapshot)
        link = &(*link)->next;
    if (*link == NULL) {
        spin_unlock_irqrestore(&program_lock, flags);
        return;
    }
    *link = snapshot->next;
    struct program *program = snapshot->program;
    atomic_store_explicit(&program->paused, snapshot->was_paused,
                          memory_order_release);
    bool empty = --program->references == 0;
    spin_unlock_irqrestore(&program_lock, flags);
    scheduler_kick_all();
    resource_put(address_space_resource(snapshot->space));
    resource_put(handle_space_resource(snapshot->handles));
    if (empty) {
        (void)heap_free(program->placement);
        (void)heap_free(program);
    }
    *snapshot = (struct program_snapshot){0};
}

void program_detach(struct thread *thread) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = thread->program;
    if (program == NULL) {
        spin_unlock_irqrestore(&program_lock, flags);
        return;
    }
    struct cpu *cpu = atomic_load_explicit(&thread->cpu, memory_order_relaxed);
    if (cpu != NULL && cpu->index < cpu_count())
        atomic_fetch_sub_explicit(&program->placement[cpu->index], 1,
                                  memory_order_relaxed);
    if (thread->program_previous != NULL)
        thread->program_previous->program_next = thread->program_next;
    else
        program->threads = thread->program_next;
    if (thread->program_next != NULL)
        thread->program_next->program_previous = thread->program_previous;
    thread->program = NULL;
    thread->program_next = NULL;
    thread->program_previous = NULL;
    --program->members;
    struct address_space *space = NULL;
    struct handle_space *handles = NULL;
    if (program->members == 0) {
        unlink_program(program);
        space = program->space;
        handles = program->handles;
        program->space = NULL;
        program->handles = NULL;
        if (!program->aborted) {
            program->exit_reason = thread->exit_reason;
            program->exit_code = thread->exit_code;
        }
    }
    spin_unlock_irqrestore(&program_lock, flags);
    if (space != NULL) {
        atomic_store_explicit(&program->dead, 1, memory_order_seq_cst);
        wait_notify(&program->exited);
        resource_put(address_space_resource(space));
    }
    if (handles != NULL)
        resource_put(handle_space_resource(handles));
}

void program_release(struct thread *thread) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = thread->group;
    thread->group = NULL;
    bool empty = program != NULL && --program->references == 0;
    spin_unlock_irqrestore(&program_lock, flags);
    if (empty) {
        (void)heap_free(program->placement);
        (void)heap_free(program);
    }
}

/* What the scheduler asks a program about itself. */
uint64_t program_runtime_ns(const struct program *program) {
    return program != NULL ? atomic_load_explicit(&program->runtime_ns,
                                                  memory_order_relaxed)
                           : 0;
}

uint64_t program_ipc_calls(const struct program *program) {
    return program != NULL
               ? atomic_load_explicit(&program->ipc_calls, memory_order_relaxed)
               : 0;
}

size_t program_placement(const struct program *program, size_t cpu) {
    if (program == NULL || cpu >= cpu_count())
        return 0;
    return atomic_load_explicit(&program->placement[cpu], memory_order_relaxed);
}

/* Charge a thread's finished turn to the program it belongs to, which is what
 * makes the program's own load add up rather than having to be derived from a
 * list walk that would need a lock the scheduler cannot take. */
void program_account(struct thread *thread, uint64_t runtime_ns,
                     uint64_t ipc_calls) {
    struct program *program = thread->group;
    if (program == NULL)
        return;
    atomic_fetch_add_explicit(&program->runtime_ns, runtime_ns,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&program->ipc_calls, ipc_calls,
                              memory_order_relaxed);
}

/* Move a thread's place in its program's per-processor count. */
void program_placement_move(struct thread *thread, size_t from, size_t to) {
    struct program *program = thread->group;
    if (program == NULL || from == to)
        return;
    if (from < cpu_count())
        atomic_fetch_sub_explicit(&program->placement[from], 1,
                                  memory_order_relaxed);
    if (to < cpu_count())
        atomic_fetch_add_explicit(&program->placement[to], 1,
                                  memory_order_relaxed);
}

uint64_t thread_program_identifier(const struct thread *thread) {
    return thread->group != NULL ? thread->group->identifier : 0;
}

struct aether_identity thread_identity(const struct thread *thread) {
    return thread && thread->group ? thread->group->identity
                                   : (struct aether_identity){0};
}

static void describe_program(struct program *program,
                             struct aether_program_info *info) {
    *info = (struct aether_program_info){
        .identifier = program->identifier,
        .members = program->members,
        .identity = program->identity,
        .state = program->members == 0 ? AETHER_PROGRAM_DEAD
                 : program->aborted    ? AETHER_PROGRAM_STOPPING
                                       : AETHER_PROGRAM_RUNNING};
    if (info->state == AETHER_PROGRAM_RUNNING &&
        atomic_load_explicit(&program->paused, memory_order_acquire)) {
        info->state = AETHER_PROGRAM_PAUSED;
        for (struct thread *thread = program->threads; thread != NULL;
             thread = thread->program_next) {
            if (scheduler_thread_active(thread)) {
                info->state = AETHER_PROGRAM_PAUSING;
                break;
            }
        }
    }
    if (info->state == AETHER_PROGRAM_DEAD) {
        info->exit_reason = program->exit_reason;
        info->exit_code = program->exit_code;
    }
}

int program_get_info(struct thread *anchor, struct aether_program_info *info) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    if (program == NULL) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_CLOSED;
    }
    describe_program(program, info);
    spin_unlock_irqrestore(&program_lock, flags);
    return AETHER_OK;
}

int program_next(uint64_t after, struct aether_program_sample *sample) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *next = NULL;
    for (struct program *p = programs; p && p->identifier > after; p = p->next)
        next = p;
    if (next) {
        describe_program(next, &sample->info);
        sample->parent = next->parent;
        sample->runtime_ns = program_runtime_ns(next);
    }
    spin_unlock_irqrestore(&program_lock, flags);
    return next ? AETHER_OK : AETHER_NOT_FOUND;
}

int program_control(uint64_t id, uint32_t action, int64_t code) {
    if (action > AETHER_PROGRAM_RESUME)
        return AETHER_INVALID;
    struct thread *caller = thread_current();
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *p = programs;
    while (p && p->identifier > id)
        p = p->next;

    int status = AETHER_NOT_FOUND;
    struct thread *anchor = NULL;
    if (p && p->identifier == id && !p->aborted) {
        struct program *source = caller->group;
        if (!source->identity.uid ||
            (p->identity.uid == source->identity.uid &&
             (p == source || p->parent == source->identifier ||
              (p->parent && p->parent == source->parent)))) {
            anchor = p->threads;
            if (resource_get(&anchor->resource))
                status = AETHER_OK;
            else
                status = AETHER_LIMIT;
        } else {
            status = AETHER_DENIED;
        }
    }
    spin_unlock_irqrestore(&program_lock, flags);
    if (status)
        return status;
    if (action == AETHER_PROGRAM_TERMINATE)
        status = program_stop(anchor, AETHER_EXIT_TERMINATED, code);
    else if (action != AETHER_PROGRAM_CHECK)
        status = program_set_paused(anchor, action == AETHER_PROGRAM_PAUSE);
    resource_put(&anchor->resource);
    return status;
}

/* The anchor's group outlives the last thread until all its resource
 * references are released, including those held by an active wait. */
struct wait_source *program_exit_source(const struct thread *anchor) {
    return &anchor->group->exited;
}

bool program_paused(const struct thread *thread) {
    return thread->group != NULL &&
           atomic_load_explicit(&thread->group->paused, memory_order_acquire);
}

void program_mark_bootstrap(struct thread *thread) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    if (thread->group != NULL)
        thread->group->bootstrap = true;
    spin_unlock_irqrestore(&program_lock, flags);
}

bool program_is_bootstrap(const struct thread *thread) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    bool bootstrap = thread->group != NULL && thread->group->bootstrap;
    spin_unlock_irqrestore(&program_lock, flags);
    return bootstrap;
}

int program_set_paused(struct thread *anchor, bool paused) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    if (program == NULL || program->members == 0 || program->aborted) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_CLOSED;
    }
    for (struct program_snapshot *snapshot = snapshots; snapshot != NULL;
         snapshot = snapshot->next) {
        if (snapshot->program == program) {
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_BUSY;
        }
    }
    atomic_store_explicit(&program->paused, paused, memory_order_release);
    spin_unlock_irqrestore(&program_lock, flags);
    scheduler_kick_all();
    return AETHER_OK;
}

struct address_space *thread_address_space(const struct thread *thread) {
    return thread->program != NULL ? thread->program->space : NULL;
}

struct handle_space *thread_handle_space(const struct thread *thread) {
    return thread->program != NULL ? thread->program->handles : NULL;
}

struct thread *program_thread(struct thread *anchor, uint64_t identifier,
                              int *error) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    struct thread *selected = NULL;
    *error = program == NULL || program->members == 0 || program->aborted
                 ? AETHER_CLOSED
                 : AETHER_NOT_FOUND;
    if (*error == AETHER_NOT_FOUND) {
        for (struct thread *thread = program->threads; thread != NULL;
             thread = thread->program_next) {
            if (thread->identifier == identifier) {
                unsigned int state =
                    atomic_load_explicit(&thread->state, memory_order_acquire);
                if (state == AETHER_THREAD_DEAD ||
                    state == AETHER_THREAD_STOPPING)
                    *error = AETHER_CLOSED;
                else if (!resource_get(&thread->resource))
                    *error = AETHER_LIMIT;
                else {
                    selected = thread;
                    *error = AETHER_OK;
                }
                break;
            }
        }
    }
    spin_unlock_irqrestore(&program_lock, flags);
    return selected;
}

struct thread *program_thread_at(struct thread *anchor, uint64_t index,
                                 int *error) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    struct thread *selected = NULL;
    *error = program == NULL || program->members == 0 || program->aborted
                 ? AETHER_CLOSED
                 : AETHER_NOT_FOUND;
    if (*error == AETHER_NOT_FOUND) {
        for (struct thread *thread = program->threads; thread != NULL;
             thread = thread->program_next) {
            unsigned int state =
                atomic_load_explicit(&thread->state, memory_order_acquire);
            if (state == AETHER_THREAD_DEAD || state == AETHER_THREAD_STOPPING)
                continue;
            if (index-- != 0)
                continue;
            if (!resource_get(&thread->resource))
                *error = AETHER_LIMIT;
            else {
                selected = thread;
                *error = AETHER_OK;
            }
            break;
        }
    }
    spin_unlock_irqrestore(&program_lock, flags);
    return selected;
}

int program_stop(struct thread *anchor, enum aether_exit_reason reason,
                 int64_t code) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    if (program == NULL || program->members == 0) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_CLOSED;
    }
    if (!program->aborted) {
        program->exit_reason = reason;
        program->exit_code = code;
    }
    reason = program->exit_reason;
    code = program->exit_code;
    program->aborted = true;
    spin_unlock_irqrestore(&program_lock, flags);
    int result = AETHER_OK;
    for (;;) {
        struct thread *targets[ABORT_BATCH];
        size_t count = 0;
        flags = spin_lock_irqsave(&program_lock);
        for (struct thread *thread = program->threads;
             thread != NULL && count < ABORT_BATCH;
             thread = thread->program_next) {
            if (!thread->abort_notified) {
                if (resource_get(&thread->resource)) {
                    thread->abort_notified = true;
                    targets[count++] = thread;
                } else {
                    result = AETHER_LIMIT;
                    break;
                }
            }
        }
        spin_unlock_irqrestore(&program_lock, flags);
        if (count == 0)
            break;
        for (size_t index = 0; index < count; ++index) {
            thread_stop(targets[index], reason, code);
            resource_put(&targets[index]->resource);
        }
    }
    return result;
}

void program_exit_current(enum aether_exit_reason reason, int64_t code) {
    (void)program_stop(thread_current(), reason, code);
}

void thread_panic_current(int64_t code) {
    program_exit_current(AETHER_EXIT_PANIC, code);
}
