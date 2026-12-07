#include "work.h"
#include "state.h"

#include <aether/syscall.h>

#define POSIX_WORK_STACK (512U * 1024U)

enum worker_state { WORKER_IDLE, WORKER_POSTED, WORKER_RUNNING, WORKER_STOP };

struct posix_worker {
    _Atomic uint32_t state;
    _Atomic bool sleeping;
    struct posix_work work;
    aether_handle_t thread;
    aether_handle_t memory;
    uintptr_t stack;
};

/* The extra slot accepts connections before they have a process record. */
static struct posix_worker workers[POSIX_WORK_DISPATCHER_SLOT];
static _Atomic uintptr_t worker_stacks[POSIX_WORK_DISPATCHER_SLOT];
static void (*run_work)(const struct posix_work *);
static void (*work_done)(size_t);

static const uint32_t *state_word(struct posix_worker *worker) {
    return (const uint32_t *)&worker->state;
}

static void worker_main(uint64_t argument) {
    struct posix_worker *worker = (void *)(uintptr_t)argument;
    for (;;) {
        uint32_t state =
            atomic_load_explicit(&worker->state, memory_order_acquire);
        if (state == WORKER_STOP)
            aether_thread_exit(0);
        if (state == WORKER_POSTED) {
            struct posix_work work = worker->work;
            atomic_store_explicit(&worker->state, WORKER_RUNNING,
                                  memory_order_relaxed);
            run_work(&work);
            atomic_store_explicit(&worker->state, WORKER_IDLE,
                                  memory_order_release);
            work_done((size_t)(worker - workers));
            continue;
        }
        if (state == WORKER_IDLE) {
            /* Order both sides of the sleep handshake so posting and parking
             * cannot each miss the other's store. */
            atomic_store_explicit(&worker->sleeping, true,
                                  memory_order_seq_cst);
            if (atomic_load_explicit(&worker->state, memory_order_seq_cst) ==
                WORKER_IDLE)
                (void)aether_futex_wait(state_word(worker), WORKER_IDLE,
                                        UINT64_MAX);
            atomic_store_explicit(&worker->sleeping, false,
                                  memory_order_relaxed);
        }
    }
}

void posix_work_init(void (*run)(const struct posix_work *),
                     void (*done)(size_t)) {
    run_work = run;
    work_done = done;
}

static void worker_release(struct posix_worker *worker) {
    atomic_store_explicit(&worker_stacks[worker - workers], 0,
                          memory_order_relaxed);
    if (worker->thread != 0)
        (void)aether_destroy_handle(worker->thread);
    if (worker->stack != 0)
        (void)aether_unmap(0, worker->stack, POSIX_WORK_STACK);
    if (worker->memory != 0)
        (void)aether_destroy_handle(worker->memory);
    *worker = (struct posix_worker){0};
}

bool posix_work_prepare(size_t slot) {
    if (slot >= POSIX_WORK_DISPATCHER_SLOT)
        return false;
    struct posix_worker *worker = &workers[slot];
    if (worker->thread != 0) {
        if (atomic_load_explicit(&worker->state, memory_order_acquire) !=
            WORKER_STOP)
            return atomic_load_explicit(&worker->state, memory_order_acquire) ==
                   WORKER_IDLE;
        struct aether_thread_info info;
        if (aether_thread_info(worker->thread, &info) != AETHER_OK ||
            info.state != AETHER_THREAD_DEAD)
            return false;
        worker_release(worker);
    }
    int64_t handle = aether_memory_create(POSIX_WORK_STACK,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return false;
    worker->memory = (uint64_t)handle;
    int64_t mapping = aether_map_any(0, worker->memory, 0, POSIX_WORK_STACK,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapping < 0) {
        worker_release(worker);
        return false;
    }
    worker->stack = (uintptr_t)mapping;
    atomic_store_explicit(&worker_stacks[slot], worker->stack,
                          memory_order_relaxed);
    struct aether_thread_options options = {
        .address_space = AETHER_CURRENT_SPACE,
        .handle_space = AETHER_CURRENT_SPACE,
        .entry = (uintptr_t)worker_main,
        .stack = aether_thread_entry_stack(worker->stack + POSIX_WORK_STACK),
        .argument = (uintptr_t)worker,
        .cpu = AETHER_CPU_ANY,
        .reserved = AETHER_THREAD_SERVICE};
    handle = aether_thread_create(&options);
    if (handle < 0) {
        worker_release(worker);
        return false;
    }
    worker->thread = (uint64_t)handle;
    if (aether_unblock_thread(worker->thread) != AETHER_OK) {
        /* Retire normally; a failed start must not unmap a live stack. */
        atomic_store_explicit(&worker->state, WORKER_STOP,
                              memory_order_release);
        (void)aether_stop_thread(worker->thread, 0);
        return false;
    }
    return true;
}

bool posix_work_try_post(size_t slot, uintptr_t argument, uint32_t kind) {
    if (!posix_work_prepare(slot))
        return false;
    struct posix_worker *worker = &workers[slot];
    if (atomic_load_explicit(&worker->state, memory_order_acquire) !=
        WORKER_IDLE)
        return false;
    worker->work = (struct posix_work){.argument = argument, .kind = kind};
    atomic_store_explicit(&worker->state, WORKER_POSTED, memory_order_seq_cst);
    if (atomic_load_explicit(&worker->sleeping, memory_order_seq_cst))
        (void)aether_futex_wake(state_word(worker), 1);
    return true;
}

void posix_work_retire(size_t slot) {
    if (slot >= POSIX_PROCESS_LIMIT)
        return;
    struct posix_worker *worker = &workers[slot];
    if (worker->thread == 0)
        return;
    uint32_t expected = WORKER_IDLE;
    if (atomic_compare_exchange_strong_explicit(
            &worker->state, &expected, WORKER_STOP, memory_order_acq_rel,
            memory_order_acquire))
        (void)aether_futex_wake(state_word(worker), 1);
    if (atomic_load_explicit(&worker->state, memory_order_acquire) !=
        WORKER_STOP)
        return;
    struct aether_thread_info info;
    if (aether_thread_info(worker->thread, &info) == AETHER_OK &&
        info.state == AETHER_THREAD_DEAD)
        worker_release(worker);
}

size_t posix_work_current_slot(void) {
    uintptr_t here = (uintptr_t)&here;
    for (size_t index = 0; index < POSIX_WORK_DISPATCHER_SLOT; ++index) {
        uintptr_t stack =
            atomic_load_explicit(&worker_stacks[index], memory_order_relaxed);
        if (stack != 0 && here >= stack && here - stack < POSIX_WORK_STACK)
            return index;
    }
    return POSIX_WORK_DISPATCHER_SLOT;
}
