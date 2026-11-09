#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../drivers/gpu/nvidia-open/adapter.c"

static size_t steps, fail_step, allocations, coarse, fine, console_holds;
static size_t starts, stops, disabled, notices;
static bool adapter_active, thread_active, use_altstack = true;
static atomic_uint interrupts, locked_halves, unlocked_halves, polls;
static atomic_bool attached;
static struct nvidia_thread *worker;
static struct nvidia_device device;
static nvidia_stack_t main_stack;
static _Thread_local unsigned int phase;

static bool fail(void) { return ++steps == fail_step; }

void *ucalloc(size_t count, size_t size) {
    if (fail())
        return NULL;
    void *pointer = calloc(count, size);
    assert(pointer != NULL);
    ++allocations;
    return pointer;
}
void ufree(void *pointer) {
    if (pointer != NULL) {
        assert(allocations != 0);
        --allocations;
        free(pointer);
    }
}
int nv_printf(NvU32 level, const char *format, ...) {
    assert(level == NV_DBG_ERRORS && format != NULL);
    return 0;
}
void ulock_init(struct ulock *lock) { atomic_init(&lock->word, 0); }
void ulock_lock(struct ulock *lock) {
    assert(atomic_exchange(&lock->word, 1) == 0);
}
void ulock_unlock(struct ulock *lock) {
    assert(atomic_exchange(&lock->word, 0) == 1);
}

int nvidia_console_hold(void) {
    if (fail())
        return AETHER_TIMED_OUT;
    assert(console_holds == 0);
    ++console_holds;
    return AETHER_OK;
}
void nvidia_console_release(void) { assert(console_holds-- == 1); }

NV_STATUS rm_ref_dynamic_power(nvidia_stack_t *stack, nv_state_t *nv,
                               nv_dynamic_power_mode_t mode) {
    assert(stack == device.stack && nv == &device.nv);
    if (mode == NV_DYNAMIC_PM_COARSE) {
        if (fail())
            return NV_ERR_OPERATING_SYSTEM;
        assert(coarse == 0 && fine == 0);
        ++coarse;
    } else {
        assert(coarse == 1 && fine == 0 && adapter_active);
    }
    ++fine;
    return NV_OK;
}
void rm_unref_dynamic_power(nvidia_stack_t *stack, nv_state_t *nv,
                            nv_dynamic_power_mode_t mode) {
    assert(stack == device.stack && nv == &device.nv);
    assert(coarse == 1 && fine == 1);
    --fine;
    if (mode == NV_DYNAMIC_PM_COARSE) {
        assert(!adapter_active && !thread_active && nv->queue == NULL);
        --coarse;
    }
}
NV_STATUS nvidia_work_queue_create(struct os_work_queue **out) {
    assert(*out == NULL && coarse == 1);
    *out = ucalloc(1, 1);
    return *out != NULL ? NV_OK : NV_ERR_NO_MEMORY;
}
void nvidia_work_queue_destroy(struct os_work_queue *queue) {
    assert(!thread_active && queue != NULL && device.nv.queue == NULL);
    ufree(queue);
}
NV_STATUS nvidia_stack_create(nvidia_stack_t **out) {
    *out = NULL;
    if (use_altstack) {
        *out = ucalloc(1, sizeof(**out));
        if (*out == NULL)
            return NV_ERR_NO_MEMORY;
    }
    return NV_OK;
}

static void *thread_entry(void *argument) {
    struct nvidia_thread *thread = argument;
    thread->run(thread->argument);
    return NULL;
}
NV_STATUS nvidia_thread_start(struct nvidia_thread *thread, void (*run)(void *),
                              void *argument) {
    assert(!thread_active);
    if (fail())
        return NV_ERR_NO_MEMORY;
    *thread = (struct nvidia_thread){.run = run, .argument = argument};
    thread->stack = ucalloc(1, sizeof(pthread_t));
    if (thread->stack == NULL)
        return NV_ERR_NO_MEMORY;
    thread_active = true;
    worker = thread;
    assert(pthread_create(thread->stack, NULL, thread_entry, thread) == 0);
    ++starts;
    return NV_OK;
}
void nvidia_thread_join(struct nvidia_thread *thread) {
    assert(thread_active && worker == thread);
    assert(atomic_load(&((struct nvidia_adapter *)thread->argument)->stopping));
    assert(pthread_join(*(pthread_t *)thread->stack, NULL) == 0);
    ufree(thread->stack);
    thread_active = false;
    worker = NULL;
    ++stops;
}
void nvidia_wait(atomic_uint *sequence, unsigned int expected,
                 uint64_t deadline) {
    (void)sequence;
    (void)expected;
    assert(deadline != UINT64_MAX);
    struct timespec delay = {.tv_nsec = 100000};
    nanosleep(&delay, NULL);
}
void nvidia_wake(atomic_uint *sequence) { atomic_fetch_add(sequence, 1); }
int64_t aether_clock(enum aether_clock clock) {
    assert(clock == AETHER_CLOCK_MONOTONIC);
    struct timespec time;
    assert(clock_gettime(CLOCK_MONOTONIC, &time) == 0);
    return (int64_t)time.tv_sec * INT64_C(1000000000) + time.tv_nsec;
}
static void interrupt_check(nvidia_stack_t *stack, nv_state_t *nv) {
    assert(nv == &device.nv && nv->queue != NULL && nv->priv != NULL);
    assert((stack != NULL) == use_altstack);
    assert(!use_altstack || stack != device.stack);
}
NV_STATUS rm_gpu_handle_mmu_faults(nvidia_stack_t *stack, nv_state_t *nv,
                                   NvU32 *faults) {
    interrupt_check(stack, nv);
    /* Reached with a GPU that is half built, or freed by a failed attach. */
    assert(atomic_load(&attached));
    *faults = phase % 3U != 2U;
    return NV_OK;
}
NvBool rm_isr(nvidia_stack_t *stack, nv_state_t *nv, NvU32 *bottom) {
    interrupt_check(stack, nv);
    atomic_fetch_add(&polls, 1);
    *bottom = atomic_load(&attached) && phase % 3U == 0U;
    if (phase % 3U == 2U) {
        ++phase;
        atomic_fetch_add(&interrupts, 1);
    }
    return NV_TRUE;
}
void rm_isr_bh(nvidia_stack_t *stack, nv_state_t *nv) {
    interrupt_check(stack, nv);
    assert(phase++ % 3U == 0U);
    atomic_fetch_add(&locked_halves, 1);
    atomic_fetch_add(&interrupts, 1);
}
void rm_isr_bh_unlocked(nvidia_stack_t *stack, nv_state_t *nv) {
    interrupt_check(stack, nv);
    assert(phase++ % 3U == 1U);
    atomic_fetch_add(&unlocked_halves, 1);
    atomic_fetch_add(&interrupts, 1);
}

NvBool rm_init_adapter(nvidia_stack_t *stack, nv_state_t *nv) {
    assert(stack == device.stack && nv == &device.nv && coarse == 1 &&
           fine == 1);
    assert(console_holds == 1 && thread_active && !adapter_active);
    /* The poll has to be running, as Linux's interrupt handler is. */
    while (atomic_load(&polls) < 3)
        sched_yield();
    if (fail())
        return NV_FALSE;
    adapter_active = true;
    atomic_store(&attached, true);
    return NV_TRUE;
}
const NvU8 *rm_get_gpu_uuid_raw(nvidia_stack_t *stack, nv_state_t *nv) {
    assert(stack == device.stack && nv == &device.nv && adapter_active);
    return NULL;
}
void rm_request_dnotifier_state(nvidia_stack_t *stack, nv_state_t *nv) {
    assert(stack == device.stack && nv == &device.nv && adapter_active);
    assert(nv->flags & NV_FLAG_INITIALIZED);
    ++notices;
}
void rm_disable_adapter(nvidia_stack_t *stack, nv_state_t *nv) {
    assert(stack == device.stack && nv == &device.nv && adapter_active &&
           thread_active);
    assert(coarse == 1 && fine == 1 && console_holds == 0);
    ++disabled;
}
void rm_shutdown_adapter(nvidia_stack_t *stack, nv_state_t *nv) {
    assert(stack == device.stack && nv == &device.nv && adapter_active &&
           !thread_active);
    assert(disabled != 0 && nv->queue == NULL && console_holds == 0);
    adapter_active = false;
}
_Noreturn void aether_log_panic(const char *message, size_t length) {
    fprintf(stderr, "unexpected panic: %.*s\n", (int)length, message);
    abort();
}

static void reset(void) {
    assert(allocations == 0 && coarse == 0 && fine == 0 && console_holds == 0);
    assert(!adapter_active && !thread_active && device.adapter == NULL &&
           device.adapter_users == 0);
    assert(device.nv.queue == NULL && !(device.nv.flags & NV_FLAG_INITIALIZED));
    assert(starts == stops);
    steps = fail_step = starts = stops = disabled = notices = 0;
    atomic_store(&interrupts, 0);
    atomic_store(&polls, 0);
    atomic_store(&attached, false);
    atomic_store(&locked_halves, 0);
    atomic_store(&unlocked_halves, 0);
}

int main(void) {
    device.listed = true;
    device.nv.priv = &device;
    device.stack = &main_stack;
    ulock_init(&device.adapter_lock);
    assert(nvidia_adapter_open(NULL) == NV_ERR_INVALID_ARGUMENT);
    reset();
    assert(nvidia_adapter_open(&device) == NV_OK);
    size_t stages = steps;
    /* The console is RM's only while it sets BAR1 up, or the log stops here. */
    assert(device.adapter_users == 1 && console_holds == 0);
    /* Both kinds of bottom half run once the GPU is up. */
    while (atomic_load(&interrupts) < 3)
        sched_yield();
    assert(nvidia_adapter_open(&device) == NV_OK && steps == stages);
    nvidia_adapter_close(&device);
    assert(device.adapter_users == 1 && adapter_active && notices == 1 &&
           disabled == 0);
    device.adapter_users = SIZE_MAX;
    assert(nvidia_adapter_open(&device) == NV_ERR_NO_MEMORY);
    device.adapter_users = 1;
    nvidia_adapter_close(&device);
    assert(disabled == 1 && atomic_load(&locked_halves) != 0 &&
           atomic_load(&unlocked_halves) != 0);
    reset();
    for (size_t i = 1; i <= stages; ++i) {
        fail_step = i;
        assert(nvidia_adapter_open(&device) != NV_OK);
        reset();
    }
    use_altstack = false;
    device.stack = NULL;
    assert(nvidia_adapter_open(&device) == NV_OK);
    nvidia_adapter_close(&device);
    reset();
    device.listed = false;
    assert(nvidia_adapter_open(&device) == NV_ERR_INVALID_ARGUMENT);
    puts("NVIDIA adapter: initialization rollback, shared opens, interrupt "
         "halves and ordered shutdown passed");
    return 0;
}
