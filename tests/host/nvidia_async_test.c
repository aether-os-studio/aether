#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "../../drivers/gpu/nvidia-open/thread.c"
#include "../../drivers/gpu/nvidia-open/work.c"
#include "../../drivers/gpu/nvidia-open/timer.c"
#include "../../drivers/gpu/nvidia-open/kms-timer.c"
#include "../../drivers/gpu/nvidia-open/kms.c"

/* No device file is waiting for NVKMS in these tests. */
void nvidia_modeset_ready(struct cdev_file *file, bool available) {
    (void)file, (void)available;
}

static atomic_size_t allocations;
static atomic_int fail_after = -1;
static bool fail_create, fail_unblock, altstack = true;
static atomic_uint_fast64_t next_thread = 2;

struct host_thread {
    pthread_t pthread;
    struct aether_thread_options options;
    atomic_uint state;
    uint64_t identifier;
    bool started;
};

static _Thread_local struct host_thread *current_thread;

void *umalloc(size_t size) {
    int remaining = atomic_load(&fail_after);
    if (remaining >= 0) {
        if (atomic_fetch_sub(&fail_after, 1) == 0)
            return NULL;
    }
    void *memory = malloc(size);
    assert(memory != NULL);
    atomic_fetch_add(&allocations, 1);
    return memory;
}

void *ucalloc(size_t count, size_t size) {
    assert(size == 0 || count <= SIZE_MAX / size);
    void *memory = umalloc(count * size);
    if (memory != NULL)
        memset(memory, 0, count * size);
    return memory;
}

void ufree(void *memory) {
    if (memory != NULL) {
        assert(atomic_fetch_sub(&allocations, 1) != 0);
        free(memory);
    }
}

static void host_exit(void *argument) {
    struct host_thread *thread = argument;
    atomic_store(&thread->state, AETHER_THREAD_DEAD);
}

static void *host_main(void *argument) {
    struct host_thread *thread = argument;
    current_thread = thread;
    pthread_cleanup_push(host_exit, thread);
    ((void (*)(void *))(uintptr_t)thread->options.entry)(
        (void *)(uintptr_t)thread->options.argument);
    pthread_cleanup_pop(1);
    return NULL;
}

int64_t aether_thread_create(const struct aether_thread_options *options) {
    if (fail_create)
        return AETHER_NO_MEMORY;
    assert(options->address_space == AETHER_CURRENT_SPACE);
    assert(options->handle_space == AETHER_CURRENT_SPACE);
    assert(options->cpu == AETHER_CPU_ANY);
    assert(options->stack % 16 == 8);
    struct host_thread *thread = calloc(1, sizeof(*thread));
    assert(thread != NULL);
    thread->options = *options;
    thread->identifier = atomic_fetch_add(&next_thread, 1);
    atomic_init(&thread->state, AETHER_THREAD_BLOCKED);
    return (intptr_t)thread;
}

uint64_t aether_thread_entry_stack(uint64_t top) {
    return (top & ~UINT64_C(15)) - 8;
}

int aether_unblock_thread(aether_handle_t handle) {
    if (fail_unblock)
        return AETHER_INVALID;
    struct host_thread *thread = (void *)(uintptr_t)handle;
    thread->started = true;
    atomic_store(&thread->state, AETHER_THREAD_RUNNING);
    assert(pthread_create(&thread->pthread, NULL, host_main, thread) == 0);
    return AETHER_OK;
}

int aether_stop_thread(aether_handle_t handle, int64_t code) {
    (void)code;
    struct host_thread *thread = (void *)(uintptr_t)handle;
    assert(!thread->started);
    atomic_store(&thread->state, AETHER_THREAD_DEAD);
    return AETHER_OK;
}

int aether_thread_info(aether_handle_t handle,
                       struct aether_thread_info *info) {
    struct host_thread *thread = handle == AETHER_CURRENT_THREAD
                                     ? current_thread
                                     : (void *)(uintptr_t)handle;
    *info = (struct aether_thread_info){
        .identifier = thread != NULL ? thread->identifier : 1,
        .state = thread != NULL ? atomic_load(&thread->state)
                                : AETHER_THREAD_RUNNING};
    return AETHER_OK;
}

int aether_destroy_handle(aether_handle_t handle) {
    struct host_thread *thread = (void *)(uintptr_t)handle;
    assert(atomic_load(&thread->state) == AETHER_THREAD_DEAD);
    if (thread->started)
        assert(pthread_join(thread->pthread, NULL) == 0);
    free(thread);
    return AETHER_OK;
}

_Noreturn void aether_thread_exit(int64_t code) {
    (void)code;
    pthread_exit(NULL);
}

int aether_yield(void) { return sched_yield(); }
void aether_cpu_relax(void) { sched_yield(); }
uint32_t aether_online_cpus(void) { return 2; }

int64_t aether_clock(enum aether_clock clock) {
    assert(clock == AETHER_CLOCK_MONOTONIC);
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (int64_t)now.tv_sec * INT64_C(1000000000) + now.tv_nsec;
}

int aether_futex_wait(const uint32_t *word, uint32_t expected,
                      uint64_t deadline) {
    struct timespec timeout = {.tv_sec = (time_t)(deadline / 1000000000),
                               .tv_nsec = (long)(deadline % 1000000000)};
    if (syscall(SYS_futex, word, FUTEX_WAIT_BITSET_PRIVATE, expected,
                deadline == UINT64_MAX ? NULL : &timeout, NULL,
                FUTEX_BITSET_MATCH_ANY) == 0)
        return AETHER_OK;
    if (errno == EAGAIN)
        return AETHER_BUSY;
    if (errno == ETIMEDOUT)
        return AETHER_TIMED_OUT;
    if (errno == EINTR)
        return AETHER_INTERRUPTED;
    abort();
}

int64_t aether_futex_wake(const uint32_t *word, uint32_t count) {
    long result =
        syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE,
                count > INT_MAX ? INT_MAX : (int)count, NULL, NULL, 0);
    assert(result >= 0);
    return result;
}

void aether_log_panic(const char *message, size_t length) {
    fwrite(message, 1, length, stderr);
    abort();
}

NvBool rm_is_altstack_in_use(void) { return altstack; }

static void check_stack(nvidia_stack_t *stack) {
    if (altstack) {
        assert(stack != NULL && stack->size == sizeof(stack->stack));
        assert(stack->top == stack->stack + stack->size);
        assert((uintptr_t)stack->top % 16 == 0);
    } else
        assert(stack == NULL);
}

struct event {
    atomic_uint calls, release;
    bool blocking, rearm;
    nv_nano_timer_t *timer;
    struct os_work_queue *queue;
    struct event *child;
};

static void event_wait(struct event *event) {
    while (event->blocking && !atomic_load(&event->release))
        nvidia_wait(&event->release, 0, UINT64_MAX);
}

static void event_release(struct event *event) {
    atomic_store(&event->release, 1);
    nvidia_wake(&event->release);
}

static void wait_calls(struct event *event, unsigned int count) {
    while (atomic_load(&event->calls) < count)
        sched_yield();
}

void rm_execute_work_item(nvidia_stack_t *stack, void *data) {
    check_stack(stack);
    struct event *event = data;
    atomic_fetch_add(&event->calls, 1);
    event_wait(event);
    assert(os_flush_work_queue(event->queue, false) == NV_ERR_ILLEGAL_ACTION);
    if (event->child != NULL) {
        assert(os_is_queue_flush_ongoing(event->queue));
        assert(os_queue_work_item(event->queue, event->child) == NV_OK);
    }
}

NV_STATUS rm_run_nano_timer_callback(nvidia_stack_t *stack, nv_state_t *nv,
                                     void *data) {
    check_stack(stack);
    struct event *event = data;
    unsigned int calls = atomic_fetch_add(&event->calls, 1) + 1;
    event_wait(event);
    if (event->rearm && calls < 3)
        nv_start_nano_timer(nv, event->timer, 0);
    return NV_OK;
}

static struct event rc_event;
static atomic_uint rc_status;

NV_STATUS rm_run_rc_callback(nvidia_stack_t *stack, nv_state_t *nv) {
    check_stack(stack);
    assert(nv->rc_timer_enabled);
    atomic_fetch_add(&rc_event.calls, 1);
    event_wait(&rc_event);
    return atomic_load(&rc_status);
}

struct flush {
    struct os_work_queue *queue;
    NvBool unload;
    atomic_bool done;
};

static void *flush_main(void *argument) {
    struct flush *flush = argument;
    assert(os_flush_work_queue(flush->queue, flush->unload) == NV_OK);
    atomic_store(&flush->done, true);
    return NULL;
}

static void allocation_failures(void) {
    for (int failure = 0; failure < 3; ++failure) {
        atomic_store(&fail_after, failure);
        struct os_work_queue *queue = (void *)1;
        assert(nvidia_work_queue_create(&queue) == NV_ERR_NO_MEMORY);
        assert(queue == NULL && atomic_load(&allocations) == 0);
        atomic_store(&fail_after, failure);
        nv_state_t control = {0};
        assert(nvidia_timers_init(&control) == NV_ERR_NO_MEMORY);
        assert(timers == NULL && atomic_load(&allocations) == 0);
    }
    atomic_store(&fail_after, -1);
    for (unsigned int failure = 0; failure < 2; ++failure) {
        fail_create = failure == 0;
        fail_unblock = failure == 1;
        struct os_work_queue *queue;
        assert(nvidia_work_queue_create(&queue) != NV_OK);
        assert(queue == NULL && atomic_load(&allocations) == 0);
    }
    fail_create = fail_unblock = false;
}

static void native_work(void *data) {
    struct event *event = data;
    atomic_fetch_add(&event->calls, 1);
}

static void work_queues(void) {
    assert(os_queue_work_item(NULL, NULL) == NV_ERR_NOT_READY);
    assert(nvidia_work_init() == NV_OK);
    assert(nvidia_work_init() == NV_ERR_INVALID_STATE);
    struct os_work_queue *queue;
    assert(nvidia_work_queue_create(&queue) == NV_OK);
    struct event native = {0};
    assert(nvidia_work_submit(queue, native_work, &native) == NV_OK);
    assert(os_flush_work_queue(queue, false) == NV_OK);
    assert(atomic_load(&native.calls) == 1);
    struct event child = {.queue = queue};
    struct event parent = {.queue = queue, .child = &child, .blocking = true};
    assert(os_queue_work_item(queue, &parent) == NV_OK);
    wait_calls(&parent, 1);
    struct flush flushes[2] = {{.queue = queue, .unload = true},
                               {.queue = queue, .unload = true}};
    pthread_t threads[2];
    for (size_t i = 0; i < 2; ++i)
        assert(pthread_create(&threads[i], NULL, flush_main, &flushes[i]) == 0);
    for (;;) {
        ulock_lock(&queue->lock);
        bool flushing = queue->unload_flushes == 2;
        ulock_unlock(&queue->lock);
        if (flushing)
            break;
        sched_yield();
    }
    assert(os_is_queue_flush_ongoing(queue));
    event_release(&parent);
    for (size_t i = 0; i < 2; ++i)
        assert(pthread_join(threads[i], NULL) == 0);
    assert(atomic_load(&child.calls) == 1);
    assert(!os_is_queue_flush_ongoing(queue));
    atomic_store(&fail_after, 0);
    assert(os_queue_work_item(queue, &child) == NV_ERR_NO_MEMORY);
    atomic_store(&fail_after, -1);
    struct event items[256] = {0};
    for (size_t i = 0; i < 256; ++i) {
        items[i].queue = queue;
        assert(os_queue_work_item(queue, &items[i]) == NV_OK);
    }
    nvidia_work_queue_destroy(queue);
    for (size_t i = 0; i < 256; ++i)
        assert(atomic_load(&items[i].calls) == 1);
    struct event global = {0};
    assert(os_queue_work_item(NULL, &global) == NV_OK);
    assert(os_flush_work_queue(NULL, false) == NV_OK);
    assert(atomic_load(&global.calls) == 1);
    nvidia_work_shutdown();
    assert(atomic_load(&allocations) == 0);
}

struct cancellation {
    nv_state_t *nv;
    nv_nano_timer_t *timer;
    atomic_bool done;
};

static void *cancel_main(void *argument) {
    struct cancellation *cancel = argument;
    nv_cancel_nano_timer(cancel->nv, cancel->timer);
    atomic_store(&cancel->done, true);
    return NULL;
}

static void nano_timers(nv_state_t *nv) {
    struct event events[80] = {0};
    for (size_t i = 0; i < 80; ++i) {
        nv_create_nano_timer(nv, &events[i], &events[i].timer);
        assert(events[i].timer != NULL);
        nv_start_nano_timer(nv, events[i].timer, UINT64_MAX);
    }
    for (size_t i = 0; i < 80; ++i) {
        assert(atomic_load(&events[i].calls) == 0);
        nv_start_nano_timer(nv, events[i].timer, 0);
        wait_calls(&events[i], 1);
        nv_destroy_nano_timer(nv, events[i].timer);
    }
    struct event rearm = {.rearm = true};
    nv_create_nano_timer(nv, &rearm, &rearm.timer);
    nv_start_nano_timer(nv, rearm.timer, 0);
    wait_calls(&rearm, 3);
    nv_cancel_nano_timer(nv, rearm.timer);
    assert(atomic_load(&rearm.calls) == 3);
    nv_destroy_nano_timer(nv, rearm.timer);

    struct event blocked = {.blocking = true, .rearm = true};
    nv_create_nano_timer(nv, &blocked, &blocked.timer);
    nv_start_nano_timer(nv, blocked.timer, 0);
    wait_calls(&blocked, 1);
    struct cancellation cancel = {.nv = nv, .timer = blocked.timer};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, cancel_main, &cancel) == 0);
    for (;;) {
        ulock_lock(&timers->lock);
        bool cancelling = blocked.timer->cancelling;
        ulock_unlock(&timers->lock);
        if (cancelling)
            break;
        sched_yield();
    }
    assert(!atomic_load(&cancel.done));
    event_release(&blocked);
    assert(pthread_join(thread, NULL) == 0);
    assert(atomic_load(&blocked.calls) == 1);
    assert(!blocked.timer->armed && !blocked.timer->running);
    nv_destroy_nano_timer(nv, blocked.timer);
}

static void snapshot_callback(void *context) {
    struct event *event = context;
    atomic_fetch_add(&event->calls, 1);
    event_wait(event);
}

static void periodic_timers(nv_state_t *nv) {
    struct event snapshot = {0};
    nv->profiler_context = &snapshot;
    nv_start_snapshot_timer(snapshot_callback);
    nv_flush_snapshot_timer();
    wait_calls(&snapshot, 2);
    nv_stop_snapshot_timer();
    unsigned int count = atomic_load(&snapshot.calls);
    nv_flush_snapshot_timer();
    assert(atomic_load(&snapshot.calls) == count);
    assert(!timers->snapshot.armed && !timers->snapshot.running);
    assert(nv_stop_rc_timer(nv) == -1);
    atomic_store(&rc_status, NV_ERR_INVALID_STATE);
    assert(nv_start_rc_timer(nv) == 0);
    assert(nv_start_rc_timer(nv) == -1);
    wait_calls(&rc_event, 1);
    assert(nv_stop_rc_timer(nv) == 0 && !nv->rc_timer_enabled);
    assert(nv_stop_rc_timer(nv) == -1);
}

static struct event kms_null_event;
static nvkms_timer_handle_t *kms_self_timer;
static struct nvidia_device kms_test_device;
static size_t rm_module_refs, external_clients;
static bool fail_rm_module, fail_kms_table, fail_kms_load, fail_kms_open,
    fail_adapter, fail_external, fail_kms_ioctl, kms_loaded;
static struct nvkms_per_open *kms_closing_open;

NV_STATUS nvidia_rm_module_get(void) {
    if (fail_rm_module)
        return NV_ERR_OPERATING_SYSTEM;
    ++rm_module_refs;
    return NV_OK;
}
void nvidia_rm_module_put(void) {
    assert(rm_module_refs != 0 && !kms_loaded);
    --rm_module_refs;
}
struct nvidia_device *nvidia_rm_get(NvU32 gpu_id) {
    if (gpu_id != kms_test_device.nv.gpu_id || kms_test_device.closing)
        return NULL;
    atomic_fetch_add(&kms_test_device.references, 1);
    return &kms_test_device;
}
void nvidia_rm_put(struct nvidia_device *device) {
    assert(device == &kms_test_device);
    assert(atomic_fetch_sub(&device->references, 1) > 1);
}
NvU32 nvidia_rm_enumerate(nv_gpu_info_t *info) {
    assert(info != NULL);
    info[0].gpu_id = kms_test_device.nv.gpu_id;
    return 1;
}
NV_STATUS nvidia_adapter_open(struct nvidia_device *device) {
    assert(device == &kms_test_device && rm_module_refs != 0);
    if (fail_adapter)
        return NV_ERR_OPERATING_SYSTEM;
    ++device->adapter_users;
    return NV_OK;
}
void nvidia_adapter_close(struct nvidia_device *device) {
    assert(device == &kms_test_device && device->adapter_users != 0);
    --device->adapter_users;
}
void rm_kernel_rmapi_op(nvidia_stack_t *stack, void *operation) {
    check_stack(stack);
    assert(kms_loaded && !ulock_try(&nvidia_kms_lock));
    ++*(unsigned int *)operation;
}
NV_STATUS rm_set_external_kernel_client_count(nvidia_stack_t *stack,
                                              nv_state_t *nv, NvBool add) {
    check_stack(stack);
    assert(nv == &kms_test_device.nv && !ulock_try(&nvidia_kms_lock));
    if (fail_external)
        return NV_ERR_OPERATING_SYSTEM;
    if (add)
        ++external_clients;
    else {
        assert(external_clients != 0);
        --external_clients;
    }
    return NV_OK;
}
NvBool
nvKmsKapiGetFunctionsTableInternal(struct NvKmsKapiFunctionsTable *table) {
    assert(!strcmp(table->versionString, AETHER_NVIDIA_VERSION));
    return !fail_kms_table;
}
NvBool nvKmsModuleLoad(void) {
    assert(!kms_loaded && rm_module_refs != 0 && kms_events != NULL &&
           kms_timers != NULL);
    if (fail_kms_load)
        return NV_FALSE;
    kms_loaded = true;
    return NV_TRUE;
}
void nvKmsModuleUnload(void) {
    assert(kms_loaded && kms_opens == 0 && kms_gpus == NULL);
    kms_loaded = false;
}
NvU32 os_get_current_process(void) { return 111; }
void *nvKmsOpen(NvU32 pid, enum NvKmsClientType type,
                nvkms_per_open_handle_t *open) {
    assert(pid == 111 && type == NVKMS_CLIENT_KERNEL_SPACE && open != NULL);
    assert(!ulock_try(&nvidia_kms_lock));
    return fail_kms_open ? NULL : umalloc(1);
}
void nvKmsClose(void *data) {
    assert(!ulock_try(&nvidia_kms_lock));
    if (kms_closing_open != NULL)
        nvkms_event_queue_changed(kms_closing_open, NV_TRUE);
    ufree(data);
}
NvBool nvKmsIoctl(void *data, NvU32 command, NvU64 address, size_t size) {
    assert(!ulock_try(&nvidia_kms_lock) && data != NULL);
    assert(command == 1 && address != 0 && size == sizeof(unsigned int));
    if (fail_kms_ioctl)
        return NV_FALSE;
    ++*(unsigned int *)(uintptr_t)address;
    return NV_TRUE;
}
void nvKmsKapiHandleEventQueueChange(struct NvKmsKapiDevice *device) {
    assert(ulock_try(&nvidia_kms_lock));
    ulock_unlock(&nvidia_kms_lock);
    unsigned int value = 0;
    (void)nvkms_ioctl_from_kapi(device->open, 1, &value, sizeof(value));
    atomic_fetch_add(&device->events, 1);
}

static void kms_service_clean(void) {
    assert(atomic_load(&allocations) == 0 && rm_module_refs == 0 &&
           !kms_loaded);
    assert(kms_users == 0 && kms_opens == 0 && kms_gpus == NULL &&
           kms_events == NULL);
}

static void kms_service_tests(void) {
    const struct NvKmsKapiFunctionsTable *table;
    assert(nvidia_kms_get(NULL) == NV_ERR_INVALID_ARGUMENT);
    for (int failure = 0;; ++failure) {
        atomic_store(&fail_after, failure);
        NV_STATUS status = nvidia_kms_get(&table);
        if (status == NV_OK) {
            nvidia_kms_put();
            kms_service_clean();
            break;
        }
        assert(table == NULL);
        kms_service_clean();
    }
    atomic_store(&fail_after, -1);
    bool *failures[] = {&fail_rm_module, &fail_kms_table, &fail_kms_load};
    for (size_t i = 0; i < sizeof(failures) / sizeof(*failures); ++i) {
        *failures[i] = true;
        assert(nvidia_kms_get(&table) != NV_OK && table == NULL);
        *failures[i] = false;
        kms_service_clean();
    }
    assert(nvidia_kms_get(&table) == NV_OK && table == &kms_functions);
    assert(nvidia_kms_get(&table) == NV_OK && kms_users == 2);
    nvidia_kms_put();
    size_t baseline = atomic_load(&allocations);
    ulock_lock(&nvidia_kms_lock);
    unsigned int operation = 0;
    nvkms_call_rm(&operation);
    assert(operation == 1);
    atomic_init(&kms_test_device.references, 1);
    kms_test_device.nv.gpu_id = 100;
    assert(!nvkms_open_gpu(101, NV_TRUE));
    atomic_store(&fail_after, 0);
    assert(!nvkms_open_gpu(100, NV_TRUE));
    atomic_store(&fail_after, -1);
    fail_adapter = true;
    assert(!nvkms_open_gpu(100, NV_TRUE));
    fail_adapter = false;
    fail_external = true;
    assert(!nvkms_open_gpu(100, NV_FALSE));
    fail_external = false;
    assert(atomic_load(&kms_test_device.references) == 1 &&
           kms_test_device.adapter_users == 0);
    assert(nvkms_open_gpu(100, NV_FALSE) && external_clients == 1);
    assert(nvkms_open_gpu(100, NV_TRUE));
    assert(kms_test_device.adapter_users == 2 &&
           atomic_load(&kms_test_device.references) == 2);
    kms_test_device.closing = true;
    assert(!nvkms_open_gpu(100, NV_TRUE));
    nvkms_close_gpu(100, NV_FALSE);
    nvkms_close_gpu(100, NV_TRUE);
    kms_test_device.closing = false;
    assert(kms_gpus == NULL && external_clients == 0 &&
           kms_test_device.adapter_users == 0);
    assert(atomic_load(&kms_test_device.references) == 1);
    ulock_unlock(&nvidia_kms_lock);

    struct NvKmsKapiDevice device = {0};
    assert(nvkms_open_from_kapi(NULL) == NULL);
    fail_kms_open = true;
    assert(nvkms_open_from_kapi(&device) == NULL);
    fail_kms_open = false;
    struct nvkms_per_open *open = nvkms_open_from_kapi(&device);
    assert(open != NULL && kms_opens == 1);
    device.open = open;
    assert(nvkms_ioctl_from_kapi(open, 1, &operation, sizeof(operation)));
    assert(nvkms_ioctl_from_kapi_try_pmlock(open, 1, &operation,
                                            sizeof(operation)));
    assert(operation == 3);
    assert(!nvkms_ioctl_from_kapi(NULL, 1, &operation, sizeof(operation)));
    assert(!nvkms_ioctl_from_kapi(open, 1, NULL, sizeof(operation)));
    fail_kms_ioctl = true;
    assert(!nvkms_ioctl_from_kapi(open, 1, &operation, sizeof(operation)));
    fail_kms_ioctl = false;
    ulock_lock(&nvidia_kms_lock);
    nvkms_event_queue_changed(open, NV_FALSE);
    nvkms_event_queue_changed(open, NV_TRUE);
    nvkms_event_queue_changed(open, NV_TRUE);
    ulock_unlock(&nvidia_kms_lock);
    assert(os_flush_work_queue(kms_events, NV_FALSE) == NV_OK);
    assert(atomic_load(&device.events) == 1);
    kms_closing_open = open;
    nvkms_close_from_kapi(open);
    kms_closing_open = NULL;
    assert(atomic_load(&device.events) == 1);
    assert(kms_opens == 0 && atomic_load(&allocations) == baseline);
    nvidia_kms_put();
    kms_service_clean();
}

static void kms_callback(void *data, NvU32 value) {
    assert(!ulock_try(&nvidia_kms_lock));
    struct event *event = data != NULL ? data : &kms_null_event;
    if (value == 1) {
        nvkms_free_timer(kms_self_timer);
        kms_self_timer = NULL;
    } else {
        assert(value == 0);
    }
    atomic_fetch_add(&event->calls, 1);
}

static void kms_timer_tests(void) {
    assert(nvkms_alloc_timer(kms_callback, NULL, 0, 0) == NULL);
    for (int failure = 0; failure < 2; ++failure) {
        atomic_store(&fail_after, failure);
        assert(nvidia_kms_timers_init() == NV_ERR_NO_MEMORY);
        assert(kms_timers == NULL && atomic_load(&allocations) == 0);
    }
    atomic_store(&fail_after, -1);
    for (unsigned int failure = 0; failure < 2; ++failure) {
        fail_create = failure == 0;
        fail_unblock = failure == 1;
        assert(nvidia_kms_timers_init() != NV_OK);
        assert(kms_timers == NULL && atomic_load(&allocations) == 0);
    }
    fail_create = fail_unblock = false;
    assert(nvidia_kms_timers_init() == NV_OK);
    assert(nvidia_kms_timers_init() == NV_ERR_INVALID_STATE);
    size_t baseline = atomic_load(&allocations);
    assert(nvkms_alloc_timer(NULL, NULL, 0, 0) == NULL);
    atomic_store(&fail_after, 0);
    assert(nvkms_alloc_ref_ptr(NULL) == NULL);
    atomic_store(&fail_after, 0);
    assert(nvkms_alloc_timer(kms_callback, NULL, 0, 0) == NULL);
    atomic_store(&fail_after, -1);

    ulock_lock(&nvidia_kms_lock);
    struct event cancelled = {0};
    nvkms_timer_handle_t *timer =
        nvkms_alloc_timer(kms_callback, &cancelled, 0, 0);
    assert(timer != NULL);
    for (unsigned int i = 0; i < 100; ++i)
        sched_yield();
    nvkms_free_timer(timer);
    ulock_unlock(&nvidia_kms_lock);
    assert(atomic_load(&cancelled.calls) == 0);

    struct event self = {0};
    ulock_lock(&nvidia_kms_lock);
    kms_self_timer = nvkms_alloc_timer(kms_callback, &self, 1, 0);
    assert(kms_self_timer != NULL);
    ulock_unlock(&nvidia_kms_lock);
    wait_calls(&self, 1);
    ulock_lock(&nvidia_kms_lock);
    assert(kms_self_timer == NULL);
    assert(atomic_load(&allocations) == baseline);
    timer = nvkms_alloc_timer(kms_callback, NULL, 0, 0);
    assert(timer != NULL);
    ulock_unlock(&nvidia_kms_lock);
    wait_calls(&kms_null_event, 1);
    ulock_lock(&nvidia_kms_lock);
    nvkms_free_timer(timer);
    ulock_unlock(&nvidia_kms_lock);

    struct event invalidated = {0}, sentinel = {0}, valid = {0};
    ulock_lock(&nvidia_kms_lock);
    struct nvkms_ref_ptr *reference = nvkms_alloc_ref_ptr(&invalidated);
    assert(reference != NULL);
    atomic_store(&fail_after, 0);
    assert(!nvkms_alloc_timer_with_ref_ptr(kms_callback, reference, 0, 0));
    assert(atomic_load(&reference->users) == 1);
    atomic_store(&fail_after, -1);
    assert(nvkms_alloc_timer_with_ref_ptr(kms_callback, reference, 0, 0));
    assert(atomic_load(&reference->users) == 2);
    nvkms_free_ref_ptr(reference);
    timer = nvkms_alloc_timer(kms_callback, &sentinel, 0, 0);
    assert(timer != NULL);
    ulock_unlock(&nvidia_kms_lock);
    wait_calls(&sentinel, 1);
    ulock_lock(&nvidia_kms_lock);
    nvkms_free_timer(timer);
    assert(atomic_load(&invalidated.calls) == 0);
    assert(atomic_load(&allocations) == baseline);
    reference = nvkms_alloc_ref_ptr(&valid);
    assert(nvkms_alloc_timer_with_ref_ptr(kms_callback, reference, 0, 1000));
    ulock_unlock(&nvidia_kms_lock);
    wait_calls(&valid, 1);
    ulock_lock(&nvidia_kms_lock);
    assert(atomic_load(&reference->users) == 1);
    nvkms_free_ref_ptr(reference);
    assert(atomic_load(&allocations) == baseline);
    reference = nvkms_alloc_ref_ptr(&invalidated);
    assert(
        nvkms_alloc_timer_with_ref_ptr(kms_callback, reference, 0, UINT64_MAX));
    nvkms_free_ref_ptr(reference);
    timer = nvkms_alloc_timer(kms_callback, &cancelled, 0, UINT64_MAX);
    assert(timer != NULL && timer->deadline == INT64_MAX);
    ulock_unlock(&nvidia_kms_lock);
    nvidia_kms_timers_shutdown();
    assert(atomic_load(&invalidated.calls) == 0 &&
           atomic_load(&cancelled.calls) == 0);
    assert(kms_timers == NULL && atomic_load(&allocations) == 0);
    nvidia_kms_timers_shutdown();
}

int main(void) {
    allocation_failures();
    work_queues();
    altstack = false;
    work_queues();
    nv_state_t nv = {0};
    assert(nvidia_timers_init(NULL) == NV_ERR_INVALID_ARGUMENT);
    assert(nvidia_timers_init(&nv) == NV_OK);
    assert(nvidia_timers_init(&nv) == NV_ERR_INVALID_STATE);
    nano_timers(&nv);
    periodic_timers(&nv);
    assert(nv_start_rc_timer(&nv) == 0);
    nvidia_timers_shutdown();
    assert(!nv.rc_timer_enabled && atomic_load(&allocations) == 0);
    altstack = true;
    assert(nvidia_timers_init(&nv) == NV_OK);
    nano_timers(&nv);
    nvidia_timers_shutdown();
    assert(atomic_load(&allocations) == 0);
    kms_timer_tests();
    kms_service_tests();
    puts("nvidia: work barriers, timer cancellation and thread cleanup passed");
    return 0;
}
