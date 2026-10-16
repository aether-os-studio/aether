#include <kernel/scheduler.h>
#include <kernel/thread.h>
#include <kernel/cpu.h>
#include <arch/thread.h>
#include <kernel/wait.h>
#include <kernel/log.h>

#define BLOCK_TIMEOUT_NS UINT64_C(1000000000)

/* What one ready thread is worth to a processor even when nothing is known
 * about it, in the same units as the measured term below. */
#define SCHED_WEIGHT_FLOOR UINT64_C(4096)

/* The most IPC calls one turn is allowed to contribute. */
#define SCHED_IPC_TURN_LIMIT 255U

/* The averages below decay by a quarter on every turn, which is what makes them
 * a measurement of the thread as it is now rather than as it began. */
#define SCHED_AVERAGE_NEW 1
#define SCHED_AVERAGE_OLD 3

static atomic_uint placement_cursor;

static void balance(struct cpu *cpu);
static bool migrate(struct thread *thread, struct cpu *destination);

static void queue_append(struct run_queue *queue, struct thread *thread,
                         unsigned int level) {
    thread->queue_next = NULL;
    thread->queue_previous = queue->tail[level];
    if (queue->tail[level] != NULL)
        queue->tail[level]->queue_next = thread;
    else
        queue->head[level] = thread;
    queue->tail[level] = thread;
}

static void queue_remove(struct run_queue *queue, struct thread *thread,
                         unsigned int level) {
    if (thread->queue_previous != NULL)
        thread->queue_previous->queue_next = thread->queue_next;
    else
        queue->head[level] = thread->queue_next;
    if (thread->queue_next != NULL)
        thread->queue_next->queue_previous = thread->queue_previous;
    else
        queue->tail[level] = thread->queue_previous;
    thread->queue_next = NULL;
    thread->queue_previous = NULL;
}

/* Which level a thread has earned. */
static unsigned int classify(const struct thread *thread) {
    uint64_t rate = thread->ipc_rate >> 8;
    if (rate >= 4)
        return 0;
    if (rate >= 2)
        return 1;
    if (rate >= 1)
        return 2;
    return 3;
}

static uint64_t slice_ns(unsigned int level) {
    if (level == 0)
        return SCHED_SLICE_URGENT_NS;
    return level <= 2 ? SCHED_SLICE_NORMAL_NS : SCHED_SLICE_BATCH_NS;
}

/* Where a thread starts before it has done anything to be measured on. */
#define SCHED_INITIAL_IPC_RATE 2U

void scheduler_thread_init(struct thread *thread) {
    thread->wait_poll = false;
    thread->demand_ns = 0;
    thread->ipc_rate = (uint64_t)SCHED_INITIAL_IPC_RATE << 8;
    thread->ipc_turn = 0;
    thread->ipc_calls = 0;
    thread->queued_ns = 0;
    thread->weight = SCHED_WEIGHT_FLOOR;
    thread->level = classify(thread);
}

/* What a thread costs the processor it is on, as the balancer counts it. */
static uint64_t thread_weight(const struct thread *thread) {
    return (thread->demand_ns >> 8) + SCHED_WEIGHT_FLOOR;
}

static void account_turn(struct thread *thread, uint64_t run_ns) {
    thread->demand_ns = (thread->demand_ns * SCHED_AVERAGE_OLD + run_ns) /
                        (SCHED_AVERAGE_OLD + SCHED_AVERAGE_NEW);
    uint64_t calls = thread->ipc_turn;
    if (calls > SCHED_IPC_TURN_LIMIT)
        calls = SCHED_IPC_TURN_LIMIT;
    /* Round up so low IPC rates reach classification thresholds. */
    thread->ipc_rate = (thread->ipc_rate * SCHED_AVERAGE_OLD + (calls << 8) +
                        SCHED_AVERAGE_OLD) /
                       (SCHED_AVERAGE_OLD + SCHED_AVERAGE_NEW);
    thread->ipc_calls += thread->ipc_turn;
    program_account(thread, run_ns, thread->ipc_turn);
    thread->ipc_turn = 0;
}

/* Put a thread on the back of the queue for its level. */
static void queue_insert(struct run_queue *queue, struct thread *thread,
                         bool counted) {
    if (counted)
        atomic_fetch_sub_explicit(&queue->weight, thread->weight,
                                  memory_order_relaxed);
    else
        atomic_fetch_add_explicit(&queue->load, 1, memory_order_relaxed);
    unsigned int level = classify(thread);
    thread->level = level;
    thread->queued_ns = arch_time_ns();
    thread->weight = thread_weight(thread);
    queue_append(queue, thread, level);
    atomic_fetch_add_explicit(&queue->weight, thread->weight,
                              memory_order_relaxed);
    atomic_store_explicit(&thread->state, AETHER_THREAD_READY,
                          memory_order_release);
}

/* The other half: a thread that stops being runnable here. */
static void queue_release(struct run_queue *queue, struct thread *thread) {
    atomic_fetch_sub_explicit(&queue->load, 1, memory_order_relaxed);
    atomic_fetch_sub_explicit(&queue->weight, thread->weight,
                              memory_order_relaxed);
}

static struct thread *runnable_head(struct run_queue *queue,
                                    unsigned int level) {
    struct thread *thread = queue->head[level];
    while (thread != NULL && program_paused(thread))
        thread = thread->queue_next;
    return thread;
}

static bool any_runnable(struct run_queue *queue) {
    for (unsigned int level = 0; level < SCHED_LEVELS; ++level) {
        if (runnable_head(queue, level) != NULL)
            return true;
    }
    return false;
}

/* How much work a processor is carrying: every thread assigned to it, including
 * the one it is running. */
static uint64_t cpu_load(struct cpu *cpu) {
    uint64_t flags = spin_lock_irqsave(&cpu->run_queue.lock);
    uint64_t weight =
        atomic_load_explicit(&cpu->run_queue.weight, memory_order_relaxed);
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    return weight;
}

static bool cpu_online(size_t index) {
    struct cpu *cpu = cpu_get(index);
    return cpu != NULL && atomic_load_explicit(
                              &cpu->state, memory_order_acquire) == CPU_ONLINE;
}

/* Place a thread that has just been created. */
struct cpu *scheduler_choose_cpu(uint32_t affinity) {
    if (affinity != AETHER_CPU_ANY) {
        struct cpu *cpu = cpu_get(affinity);
        return cpu != NULL &&
                       atomic_load_explicit(&cpu->state,
                                            memory_order_acquire) == CPU_ONLINE
                   ? cpu
                   : NULL;
    }
    unsigned int begin =
        atomic_fetch_add_explicit(&placement_cursor, 1, memory_order_relaxed);
    struct cpu *best = NULL;
    uint64_t best_load = UINT64_MAX;
    for (size_t offset = 0; offset < cpu_count(); ++offset) {
        size_t index = ((size_t)begin + offset) % cpu_count();
        if (!cpu_online(index))
            continue;
        uint64_t load = cpu_load(cpu_get(index));
        if (load < best_load) {
            best_load = load;
            best = cpu_get(index);
        }
    }
    return best;
}

/* Re-place a thread now that its program is known, and count it where it ends
 * up. */
void scheduler_place_thread(struct thread *thread) {
    struct cpu *current =
        atomic_load_explicit(&thread->cpu, memory_order_acquire);
    if (current == NULL || thread->affinity != AETHER_CPU_ANY ||
        thread->group == NULL)
        return;
    size_t mine = program_placement(thread->group, current->index);
    /* The thread is already counted where it is, so what the program has there
     * without it is one less than the count says. */
    size_t here = mine != 0 ? mine - 1 : 0;
    struct cpu *best = NULL;
    size_t best_share = 0;
    uint64_t best_load = 0;
    for (size_t index = 0; index < cpu_count(); ++index) {
        if (!cpu_online(index) || index == current->index)
            continue;
        size_t share = program_placement(thread->group, index);
        /* Only a processor the program is *less* represented on is a place to
         * move to: equal representation is not a reason to move, and moving
         * costs the thread the caches it would have shared. */
        if (share >= here)
            continue;
        uint64_t load = cpu_load(cpu_get(index));
        if (best == NULL || share < best_share ||
            (share == best_share && load < best_load)) {
            best = cpu_get(index);
            best_share = share;
            best_load = load;
        }
    }
    if (best == NULL)
        return;
    program_placement_move(thread, current->index, best->index);
    atomic_store_explicit(&thread->cpu, best, memory_order_release);
}

static struct cpu *lock_thread(struct thread *thread, uint64_t *flags) {
    for (;;) {
        struct cpu *cpu =
            atomic_load_explicit(&thread->cpu, memory_order_acquire);
        *flags = spin_lock_irqsave(&cpu->run_queue.lock);
        if (cpu == atomic_load_explicit(&thread->cpu, memory_order_relaxed))
            return cpu;
        spin_unlock_irqrestore(&cpu->run_queue.lock, *flags);
    }
}

static void kick_cpu(struct cpu *cpu) {
    if (cpu != arch_cpu_current()) {
        /* Pair with the idle CPU's polling flag. If it stops polling before
         * seeing this request, we must observe that and send the IPI. */
        atomic_store_explicit(&cpu->need_reschedule, true,
                              memory_order_seq_cst);
        if (ARCH_IDLE_POLL_NS == 0 ||
            !atomic_load_explicit(&cpu->idle_polling, memory_order_seq_cst))
            (void)arch_ipi_send(cpu->hardware_id, IPI_RESCHEDULE);
        return;
    }
    atomic_store_explicit(&cpu->need_reschedule, true, memory_order_release);
}

bool scheduler_program_quiescent(const struct thread *anchor) {
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct run_queue *queue = &cpu_get(index)->run_queue;
        uint64_t flags = spin_lock_irqsave(&queue->lock);
        bool active =
            queue->current != NULL && queue->current->group == anchor->group;
        spin_unlock_irqrestore(&queue->lock, flags);
        if (active)
            return false;
    }
    return true;
}

void scheduler_kick_all(void) {
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *cpu = cpu_get(index);
        if (atomic_load_explicit(&cpu->state, memory_order_acquire) ==
            CPU_ONLINE)
            kick_cpu(cpu);
    }
}

bool scheduler_thread_active(struct thread *thread) {
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    bool active = cpu->run_queue.current == thread;
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    return active;
}

struct thread *thread_current(void) {
    return arch_cpu_current()->run_queue.current;
}

bool scheduler_can_poll(const struct wait_source *source) {
    struct cpu *cpu = arch_cpu_current();
    if (atomic_load_explicit(&cpu->need_reschedule, memory_order_relaxed))
        return false;
    if (atomic_load_explicit(&cpu->run_queue.load, memory_order_relaxed) <= 1)
        return true;
    /* Local work can wait for the bounded poll if the notifier was remote. */
    unsigned int notifier =
        atomic_load_explicit(&source->notifier_cpu, memory_order_relaxed);
    return notifier != 0 && notifier != cpu->index + 1;
}

/* An IPC call is what this scheduler is measuring, and the syscalls that are
 * one are the ones a program uses to talk to a server -- a send, a wait for an
 * answer, the futex pair a library builds its own locks on. */
void scheduler_note_ipc(void) {
    struct thread *thread = thread_current();
    if (thread != NULL && thread->ipc_turn < UINT32_MAX)
        ++thread->ipc_turn;
}

void scheduler_tick(void) {
    struct cpu *cpu = arch_cpu_current();
    uint64_t now = arch_time_ns();
    wait_expire(now);
    struct run_queue *queue = &cpu->run_queue;
    /* A tick is a chance to take the processor away from a thread that has had
     * its turn, and nothing more than that. */
    struct thread *current = queue->current;
    if (current != NULL && now - current->started_ns >= queue->current_slice_ns)
        atomic_store_explicit(&cpu->need_reschedule, true,
                              memory_order_release);
    /* The tick is also the only clock the balancer has. */
    balance(cpu);
}

void scheduler_yield(void) {
    atomic_store_explicit(&arch_cpu_current()->need_reschedule, true,
                          memory_order_release);
}

int thread_get_info(struct thread *thread, struct aether_thread_info *info) {
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    uint64_t runtime = thread->runtime_ns;
    if (state == AETHER_THREAD_RUNNING || state == AETHER_THREAD_BLOCKING ||
        state == AETHER_THREAD_STOPPING)
        runtime += arch_time_ns() - thread->started_ns;
    *info = (struct aether_thread_info){.identifier = thread->identifier,
                                        .runtime_ns = runtime,
                                        .switches = thread->switches,
                                        .exit_code = thread->exit_code,
                                        .fault_address = thread->fault_address,
                                        .syndrome = thread->syndrome,
                                        .state = state,
                                        .cpu = (uint32_t)cpu->index,
                                        .exit_reason = thread->exit_reason};
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    return AETHER_OK;
}

int thread_set_tls(uint64_t pointer) {
    return arch_thread_set_tls(thread_current(), pointer);
}

int thread_get_registers(struct thread *thread,
                         struct aether_registers *registers) {
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    int result = AETHER_BUSY;
    if (state == AETHER_THREAD_BLOCKED || state == AETHER_THREAD_DEAD) {
        *registers = thread->registers;
        result = AETHER_OK;
    }
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    return result;
}

int thread_set_registers(struct thread *thread,
                         const struct aether_registers *registers) {
    if (!arch_registers_valid(registers))
        return AETHER_INVALID;
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    int result = state == AETHER_THREAD_DEAD || state == AETHER_THREAD_STOPPING
                     ? AETHER_CLOSED
                     : AETHER_BUSY;
    if (state == AETHER_THREAD_BLOCKED && !thread->snapshot_active) {
        thread->registers = *registers;
        result = AETHER_OK;
    }
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    return result;
}

int thread_snapshot_begin(struct thread *thread,
                          struct aether_registers *registers) {
    uint64_t wait_flags = wait_lock();
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    int result = AETHER_BUSY;
    if (state == AETHER_THREAD_DEAD || state == AETHER_THREAD_STOPPING ||
        !resource_has_capabilities(&thread->resource)) {
        result = AETHER_CLOSED;
    } else if (state == AETHER_THREAD_BLOCKED && thread->wait == NULL &&
               !thread->snapshot_active) {
        thread->snapshot_active = true;
        *registers = thread->registers;
        result = AETHER_OK;
    }
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    wait_unlock(wait_flags);
    return result;
}

int thread_snapshot_end(struct thread *thread) {
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    int result = atomic_load_explicit(&thread->state, memory_order_relaxed) ==
                             AETHER_THREAD_BLOCKED &&
                         resource_has_capabilities(&thread->resource)
                     ? AETHER_OK
                     : AETHER_CLOSED;
    thread->snapshot_active = false;
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    return result;
}

/* Whether a processor should stop what it is doing for a thread that has just
 * become runnable on it. */
static bool outranks(const struct thread *running, unsigned int level) {
    return running == NULL || level < running->level;
}

int thread_unblock(struct thread *thread) {
    uint64_t wait_flags = wait_lock();
    bool waiting = wait_cancel_locked(thread);
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    struct run_queue *queue = &cpu->run_queue;
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    int result = AETHER_OK;
    bool kick = false;
    if (state == AETHER_THREAD_DEAD || state == AETHER_THREAD_STOPPING ||
        !resource_has_capabilities(&thread->resource)) {
        result = AETHER_CLOSED;
    } else if (thread->snapshot_active) {
        result = AETHER_BUSY;
    } else if (state == AETHER_THREAD_BLOCKING) {
        if (waiting)
            atomic_store_explicit(&thread->state, AETHER_THREAD_RUNNING,
                                  memory_order_release);
        else
            result = AETHER_BUSY;
    } else if (state == AETHER_THREAD_BLOCKED) {
        if (!resource_get(&thread->resource)) {
            result = AETHER_LIMIT;
        } else {
            queue_insert(queue, thread, false);
            kick = outranks(queue->current, thread->level);
        }
    }
    spin_unlock_irqrestore(&queue->lock, flags);
    wait_unlock(wait_flags);
    if (kick)
        kick_cpu(cpu);
    return result;
}

int thread_interrupt(struct thread *thread) {
    uint64_t wait_flags = wait_lock();
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    int result = AETHER_OK;
    if (state == AETHER_THREAD_DEAD || state == AETHER_THREAD_STOPPING ||
        !resource_has_capabilities(&thread->resource))
        result = AETHER_CLOSED;
    else if (thread->snapshot_active)
        result = AETHER_BUSY;
    else if (thread->interrupt_entry == 0)
        result = AETHER_NOT_SUPPORTED;
    else {
        atomic_store_explicit(&thread->interrupt_pending, true,
                              memory_order_release);
        thread->interrupt_wait_pending = true;
    }
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    if (result == AETHER_OK)
        wait_interrupt_locked(thread);
    wait_unlock(wait_flags);
    if (result == AETHER_OK)
        kick_cpu(cpu);
    return result;
}

int thread_block(struct thread *thread) {
    uint64_t wait_flags = wait_lock();
    (void)wait_cancel_locked(thread);
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    struct run_queue *queue = &cpu->run_queue;
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    bool release = false;
    bool kick = false;
    int result = AETHER_OK;
    if (state == AETHER_THREAD_DEAD || state == AETHER_THREAD_STOPPING) {
        result = AETHER_CLOSED;
    } else if (state == AETHER_THREAD_READY) {
        queue_remove(queue, thread, thread->level);
        queue_release(queue, thread);
        atomic_store_explicit(&thread->state, AETHER_THREAD_BLOCKED,
                              memory_order_release);
        release = true;
    } else if (state == AETHER_THREAD_RUNNING ||
               state == AETHER_THREAD_BLOCKING) {
        atomic_store_explicit(&thread->state, AETHER_THREAD_BLOCKING,
                              memory_order_release);
        kick = true;
    }
    spin_unlock_irqrestore(&queue->lock, flags);
    wait_unlock(wait_flags);
    if (release)
        resource_put(&thread->resource);
    if (kick)
        kick_cpu(cpu);
    if (result != AETHER_OK || !kick || thread == thread_current())
        return result;
    uint64_t started = arch_time_ns();
    while (
        (state = atomic_load_explicit(&thread->state, memory_order_acquire)) ==
        AETHER_THREAD_BLOCKING) {
        if (arch_time_ns() - started >= BLOCK_TIMEOUT_NS)
            return AETHER_BUSY;
        arch_relax();
    }
    return state == AETHER_THREAD_BLOCKED ? AETHER_OK : AETHER_CLOSED;
}

void thread_stop(struct thread *thread, enum aether_exit_reason reason,
                 int64_t code) {
    uint64_t wait_flags = wait_lock();
    (void)wait_cancel_locked(thread);
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    struct run_queue *queue = &cpu->run_queue;
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    bool detach = false;
    bool release = false;
    bool kick = false;
    if (state != AETHER_THREAD_DEAD && state != AETHER_THREAD_STOPPING) {
        thread->exit_code = code;
        thread->exit_reason = (uint32_t)reason;
        if (state == AETHER_THREAD_READY || state == AETHER_THREAD_BLOCKED) {
            if (state == AETHER_THREAD_READY) {
                queue_remove(queue, thread, thread->level);
                queue_release(queue, thread);
                release = true;
            }
            atomic_store_explicit(&thread->state, AETHER_THREAD_DEAD,
                                  memory_order_release);
            detach = true;
        } else {
            atomic_store_explicit(&thread->state, AETHER_THREAD_STOPPING,
                                  memory_order_release);
            kick = true;
        }
    }
    spin_unlock_irqrestore(&queue->lock, flags);
    wait_unlock(wait_flags);
    if (kick)
        kick_cpu(cpu);
    if (detach)
        program_detach(thread);
    if (release)
        resource_put(&thread->resource);
}

int scheduler_wait_begin(struct thread *thread, bool poll) {
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    int result = AETHER_CLOSED;
    /* A thread that has been asked to park -- which is how a server holds a
     * program still while it works on that program's memory, as fork and exec
     * do -- is still running until it reaches the scheduler, and a wait it
     * enters in that gap is that park happening: it is exactly where the thread
     * stops. */
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    if ((state == AETHER_THREAD_RUNNING || state == AETHER_THREAD_BLOCKING) &&
        resource_has_capabilities(&thread->resource)) {
        if (UNLIKELY(thread->interrupt_wait_pending)) {
            thread->interrupt_wait_pending = false;
            result = AETHER_INTERRUPTED;
        } else {
            thread->wait_poll = poll;
            atomic_store_explicit(&thread->state, AETHER_THREAD_BLOCKING,
                                  memory_order_release);
            result = AETHER_OK;
        }
    }
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    if (result == AETHER_OK)
        kick_cpu(cpu);
    return result;
}

void scheduler_wait_cancel(struct thread *thread, int result) {
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    if (state == AETHER_THREAD_BLOCKING) {
        thread->wait_result = result;
        thread->wait_result_pending = true;
    } else if (state == AETHER_THREAD_BLOCKED) {
        if (!thread->wait_keeps_registers)
            arch_thread_result(&thread->registers, result);
    }
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
}

void scheduler_wait_wake(struct thread *thread, int result) {
    uint64_t flags;
    struct cpu *cpu = lock_thread(thread, &flags);
    unsigned int state =
        atomic_load_explicit(&thread->state, memory_order_relaxed);
    bool kick = false;
    bool colocate = false;
    struct cpu *here = arch_cpu_current();
    struct thread *caller = thread_current();
    if (resource_has_capabilities(&thread->resource)) {
        if (state == AETHER_THREAD_BLOCKING) {
            /* The waiter had not reached the scheduler yet, so it is still on a
             * processor and still the thread that processor is running; it is
             * told the answer and left to carry on, which costs no switch at
             * all. */
            thread->wait_result = result;
            thread->wait_result_pending = true;
            atomic_store_explicit(&thread->state, AETHER_THREAD_RUNNING,
                                  memory_order_release);
        } else if (state == AETHER_THREAD_BLOCKED &&
                   resource_get(&thread->resource)) {
            if (!thread->wait_keeps_registers)
                arch_thread_result(&thread->registers, result);
            queue_insert(&cpu->run_queue, thread, false);
            kick = outranks(cpu->run_queue.current, thread->level);
            /* A queue handover within one program can avoid a remote wake when
             * both CPUs have only this pair of runnable threads. */
            colocate = thread->wait_poll && cpu != here && caller != NULL &&
                       caller->group == thread->group &&
                       thread->affinity == AETHER_CPU_ANY &&
                       cpu->run_queue.current == NULL &&
                       atomic_load_explicit(&cpu->run_queue.load,
                                            memory_order_relaxed) == 1 &&
                       atomic_load_explicit(&here->run_queue.load,
                                            memory_order_relaxed) == 1;
        }
    }
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    if (colocate && migrate(thread, here)) {
        if (outranks(caller, thread->level))
            kick_cpu(here);
    } else if (kick)
        kick_cpu(cpu);
}

void thread_fault_current(uint64_t syndrome, uint64_t address, uint64_t pc,
                          int64_t status) {
    struct thread *thread = thread_current();
    struct cpu *cpu = arch_cpu_current();
    uint64_t flags = spin_lock_irqsave(&cpu->run_queue.lock);
    thread->syndrome = syndrome;
    thread->fault_address = address;
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    log_printf(LOG_INFO,
               "fault: thread %lu at %lx, pc %lx, syndrome %lx"
               " status %d\n",
               (unsigned long)thread->identifier, (unsigned long)address,
               (unsigned long)pc, (unsigned long)syndrome, (int)status);
    thread_stop(thread, AETHER_EXIT_FAULT, status);
}

/* Move one thread from where it is to another processor, if it is still there
 * to be moved. */
static bool migrate(struct thread *thread, struct cpu *destination) {
    struct cpu *source =
        atomic_load_explicit(&thread->cpu, memory_order_acquire);
    if (source == NULL || source == destination ||
        source->index == destination->index)
        return false;
    struct cpu *first =
        source->index < destination->index ? source : destination;
    struct cpu *second =
        source->index < destination->index ? destination : source;
    uint64_t first_flags = spin_lock_irqsave(&first->run_queue.lock);
    uint64_t second_flags = spin_lock_irqsave(&second->run_queue.lock);
    bool moved = false;
    if (atomic_load_explicit(&thread->cpu, memory_order_relaxed) == source &&
        atomic_load_explicit(&thread->state, memory_order_relaxed) ==
            AETHER_THREAD_READY) {
        queue_remove(&source->run_queue, thread, thread->level);
        queue_release(&source->run_queue, thread);
        program_placement_move(thread, source->index, destination->index);
        atomic_store_explicit(&thread->cpu, destination, memory_order_release);
        queue_insert(&destination->run_queue, thread, false);
        moved = true;
    }
    bool kick = moved && destination->run_queue.current == NULL;
    spin_unlock_irqrestore(&second->run_queue.lock, second_flags);
    spin_unlock_irqrestore(&first->run_queue.lock, first_flags);
    if (kick)
        kick_cpu(destination);
    return moved;
}

/* Take a thread off an overloaded processor. */
static struct thread *choose_victim(struct cpu *cpu) {
    struct run_queue *queue = &cpu->run_queue;
    for (unsigned int level = SCHED_LEVELS; level-- > 0;) {
        struct thread *thread = queue->tail[level];
        while (thread != NULL &&
               (thread->affinity != AETHER_CPU_ANY || program_paused(thread)))
            thread = thread->queue_previous;
        if (thread != NULL)
            return thread;
    }
    return NULL;
}

/* Take work from whoever has the most of it, for a processor that has none. */
static bool steal_work(struct cpu *destination) {
    struct cpu *busiest = NULL;
    uint64_t busiest_load = 0;
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *source = cpu_get(index);
        if (source == destination ||
            atomic_load_explicit(&source->state, memory_order_acquire) !=
                CPU_ONLINE)
            continue;
        uint64_t load = cpu_load(source);
        if (load > busiest_load) {
            busiest_load = load;
            busiest = source;
        }
    }
    if (busiest == NULL)
        return false;
    uint64_t flags = spin_lock_irqsave(&busiest->run_queue.lock);
    struct thread *thread = choose_victim(busiest);
    spin_unlock_irqrestore(&busiest->run_queue.lock, flags);
    return thread != NULL && migrate(thread, destination);
}

/* Give work away, for a processor that has more than its share. */
static void balance(struct cpu *cpu) {
    struct run_queue *queue = &cpu->run_queue;
    uint64_t now = arch_time_ns();
    if (now - queue->balanced_ns < SCHED_BALANCE_NS)
        return;
    queue->balanced_ns = now;

    size_t online = 0;
    uint64_t total = 0;
    size_t least_index = SIZE_MAX;
    uint64_t least_load = UINT64_MAX;
    for (size_t index = 0; index < cpu_count(); ++index) {
        if (!cpu_online(index))
            continue;
        uint64_t load = cpu_load(cpu_get(index));
        total += load;
        ++online;
        if (load < least_load) {
            least_load = load;
            least_index = index;
        }
    }
    if (online < 2 || least_index == SIZE_MAX)
        return;
    uint64_t average = total / online;
    uint64_t mine = cpu_load(cpu);
    if (mine * 100 <= (average + average * SCHED_BALANCE_SLACK / 100 + 1) * 100)
        return;
    if (least_index == cpu->index)
        return;

    uint64_t flags = spin_lock_irqsave(&queue->lock);
    struct thread *thread = choose_victim(cpu);
    spin_unlock_irqrestore(&queue->lock, flags);
    if (thread == NULL)
        return;
    /* Among the processors that would take the thread, the one where its own
     * program is least represented is the one that gives the program the most
     * of the machine; among those, the emptiest. */
    struct cpu *destination = cpu_get(least_index);
    size_t best_share = program_placement(thread->group, least_index);
    uint64_t best_load = least_load;
    for (size_t index = 0; index < cpu_count(); ++index) {
        if (!cpu_online(index) || index == cpu->index || index == least_index)
            continue;
        uint64_t load = cpu_load(cpu_get(index));
        if (load > least_load + least_load * SCHED_BALANCE_SLACK / 100 + 1)
            continue;
        size_t share = program_placement(thread->group, index);
        if (share < best_share || (share == best_share && load < best_load)) {
            best_share = share;
            best_load = load;
            destination = cpu_get(index);
        }
    }
    (void)migrate(thread, destination);
}

static struct thread *pick_thread(struct cpu *cpu, uint64_t now) {
    struct run_queue *queue = &cpu->run_queue;
    struct thread *chosen = NULL;
    unsigned int chosen_level = SCHED_LEVELS;
    struct thread *aged = NULL;
    unsigned int aged_level = SCHED_LEVELS;
    for (unsigned int level = 0; level < SCHED_LEVELS; ++level) {
        struct thread *thread = runnable_head(queue, level);
        if (thread == NULL)
            continue;
        if (chosen == NULL) {
            chosen = thread;
            chosen_level = level;
        }
        /* A thread that has waited past the boost window is taken now, at
         * whatever level it is waiting in. */
        if (now - thread->queued_ns >= SCHED_BOOST_NS &&
            (aged == NULL || thread->queued_ns < aged->queued_ns)) {
            aged = thread;
            aged_level = level;
        }
    }
    struct thread *thread = aged != NULL ? aged : chosen;
    unsigned int level = aged != NULL ? aged_level : chosen_level;
    if (thread == NULL)
        return NULL;
    queue_remove(queue, thread, level);
    queue->current = thread;
    /* Short aging slices preserve IPC responsiveness. */
    queue->current_slice_ns =
        aged != NULL ? SCHED_SLICE_URGENT_NS : slice_ns(level);
    thread->level = level;
    thread->started_ns = now;
    thread->ipc_turn = 0;
    ++thread->switches;
    ++queue->switches;
    atomic_store_explicit(&thread->state, AETHER_THREAD_RUNNING,
                          memory_order_release);
    return thread;
}

static struct thread *activate_thread(struct cpu *cpu, struct thread *thread) {
    while (thread != NULL &&
           (!address_space_activate(thread_address_space(thread)) ||
            !thread_interrupt_prepare(thread, &thread->registers))) {
        uint64_t flags = spin_lock_irqsave(&cpu->run_queue.lock);
        struct thread *rejected = thread;
        if (atomic_load_explicit(&rejected->state, memory_order_relaxed) !=
            AETHER_THREAD_STOPPING) {
            rejected->exit_reason = AETHER_EXIT_FAULT;
            rejected->exit_code = AETHER_LIMIT;
        }
        atomic_store_explicit(&rejected->state, AETHER_THREAD_DEAD,
                              memory_order_release);
        queue_release(&cpu->run_queue, rejected);
        cpu->run_queue.current = NULL;
        thread = pick_thread(cpu, arch_time_ns());
        spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
        program_detach(rejected);
        resource_put(&rejected->resource);
    }
    /* Keep the active space during the bounded idle poll. If work arrives,
     * a thread in the same space can resume without two CR3 switches. */
    if (thread == NULL && ARCH_IDLE_POLL_NS == 0)
        (void)address_space_activate(NULL);
    arch_thread_activate(thread);
    return thread;
}

void scheduler_idle(void) {
    struct cpu *cpu = arch_cpu_current();
    uint64_t saved = arch_irq_save();
    atomic_store_explicit(&cpu->idle_polling, false, memory_order_seq_cst);
    uint64_t flags = spin_lock_irqsave(&cpu->run_queue.lock);
    atomic_store_explicit(&cpu->need_reschedule, false, memory_order_relaxed);
    struct thread *thread = pick_thread(cpu, arch_time_ns());
    spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    if (thread == NULL && steal_work(cpu)) {
        flags = spin_lock_irqsave(&cpu->run_queue.lock);
        thread = pick_thread(cpu, arch_time_ns());
        spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    }
    if (thread == NULL && ARCH_IDLE_POLL_NS != 0 && cpu->idle_poll_until != 0) {
        /* A short IPC wait often ends before entering and leaving HLT would
         * complete. */
        atomic_store_explicit(&cpu->idle_polling, true, memory_order_seq_cst);
        while (atomic_load_explicit(&cpu->run_queue.load,
                                    memory_order_acquire) == 0 &&
               !atomic_load_explicit(&cpu->need_reschedule,
                                     memory_order_seq_cst) &&
               arch_time_ns() < cpu->idle_poll_until)
            arch_relax();
        atomic_store_explicit(&cpu->idle_polling, false, memory_order_seq_cst);
        flags = spin_lock_irqsave(&cpu->run_queue.lock);
        atomic_store_explicit(&cpu->need_reschedule, false,
                              memory_order_relaxed);
        thread = pick_thread(cpu, arch_time_ns());
        spin_unlock_irqrestore(&cpu->run_queue.lock, flags);
    }
    thread = activate_thread(cpu, thread);
    if (thread != NULL) {
        arch_thread_enter(&thread->registers);
    }
    /* Release the space before a sustained idle interval. */
    (void)address_space_activate(NULL);
    arch_wait();
    arch_irq_restore(saved);
}

void scheduler_exception(struct arch_frame *frame) {
    struct cpu *cpu = arch_cpu_current();
    struct run_queue *queue = &cpu->run_queue;
    /* This runs at the end of every syscall and of every interrupt that
     * returned to a program, and almost every one of them has nothing for the
     * scheduler to do: the thread is running, nothing is pending on it, and no
     * other processor has asked this one to look at its queue again. */
    struct thread *running = queue->current;
    if (running != NULL &&
        atomic_load_explicit(&running->state, memory_order_relaxed) ==
            AETHER_THREAD_RUNNING &&
        !running->wait_result_pending && !running->restore_pending &&
        !atomic_load_explicit(&cpu->need_reschedule, memory_order_acquire) &&
        !atomic_load_explicit(&running->interrupt_pending,
                              memory_order_acquire))
        return;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&queue->lock);
        struct thread *previous = queue->current;
        if (previous == NULL) {
            spin_unlock_irqrestore(&queue->lock, flags);
            return;
        }
        if (previous->wait_result_pending) {
            if (!previous->wait_keeps_registers)
                arch_frame_result(frame, previous->wait_result);
            previous->wait_result_pending = false;
        }
        if (previous->restore_pending) {
            arch_thread_restore(&previous->registers, frame);
            previous->restore_pending = false;
        }
        unsigned int state =
            atomic_load_explicit(&previous->state, memory_order_relaxed);
        bool reschedule = atomic_exchange_explicit(&cpu->need_reschedule, false,
                                                   memory_order_acq_rel);
        /* A thread that has used its slice, or that was woken by something more
         * urgent than itself, gives the processor up -- but only to somebody.
         */
        if (state == AETHER_THREAD_RUNNING && !program_paused(previous) &&
            (!reschedule || !any_runnable(queue))) {
            spin_unlock_irqrestore(&queue->lock, flags);
            if (atomic_load_explicit(&previous->interrupt_pending,
                                     memory_order_acquire)) {
                arch_thread_save(&previous->registers, frame);
                if (!thread_interrupt_prepare(previous, &previous->registers))
                    continue;
                arch_thread_restore(&previous->registers, frame);
            }
            return;
        }
        arch_thread_save(&previous->registers, frame);
        uint64_t now = arch_time_ns();
        uint64_t run = now - previous->started_ns;
        previous->runtime_ns += run;
        account_turn(previous, run);
        queue->current = NULL;
        bool release = state != AETHER_THREAD_RUNNING;
        bool dead = state == AETHER_THREAD_STOPPING;
        if (!release) {
            queue_insert(queue, previous, true);
        } else {
            queue_release(queue, previous);
            atomic_store_explicit(&previous->state,
                                  dead ? AETHER_THREAD_DEAD
                                       : AETHER_THREAD_BLOCKED,
                                  memory_order_release);
        }
        struct thread *next = pick_thread(cpu, now);
        /* Queue waits often end with an IPC reply. Futex and timer waits
         * should sleep immediately instead of occupying a CPU with polling. */
        cpu->idle_poll_until = ARCH_IDLE_POLL_NS != 0 && next == NULL &&
                                       state == AETHER_THREAD_BLOCKING &&
                                       previous->wait_poll
                                   ? now + ARCH_IDLE_POLL_NS
                                   : 0;
        if (cpu->idle_poll_until != 0)
            atomic_store_explicit(&cpu->idle_polling, true,
                                  memory_order_seq_cst);
        spin_unlock_irqrestore(&queue->lock, flags);
        next = activate_thread(cpu, next);
        if (next != NULL)
            arch_thread_restore(&next->registers, frame);
        else
            arch_thread_idle_frame(frame);
        if (dead)
            program_detach(previous);
        if (release)
            resource_put(&previous->resource);
        return;
    }
}
