#include "rm.h"
#include "async.h"
#include "console.h"
#include "thread.h"
#include <aether/umalloc.h>
#include <os-interface.h>

struct nvidia_adapter {
    struct nvidia_device *device;
    struct nvidia_thread thread;
    nvidia_stack_t *stack;
    atomic_bool stopping;
    /* RM init finished: the GPU object behind `nv` is alive. */
    atomic_bool attached;
    atomic_uint changed;
};

static void interrupt_main(void *argument) {
    struct nvidia_adapter *adapter = argument;
    nv_state_t *nv = &adapter->device->nv;
    while (!atomic_load_explicit(&adapter->stopping, memory_order_acquire)) {
        unsigned int sequence = atomic_load(&adapter->changed);
        NvU32 faults = 0, bottom_half = 0;
        /* Unlike rm_isr this has no init guard, and polling reaches it where
         * no interrupt would: a failed attach leaves pGpu freed but set. */
        if (atomic_load_explicit(&adapter->attached, memory_order_acquire))
            (void)rm_gpu_handle_mmu_faults(adapter->stack, nv, &faults);
        (void)rm_isr(adapter->stack, nv, &bottom_half);
        if (bottom_half)
            rm_isr_bh(adapter->stack, nv);
        else if (faults != 0)
            rm_isr_bh_unlocked(adapter->stack, nv);
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now < 0) {
            static const char message[] = "nvidia-open: interrupt clock failed";
            aether_log_panic(message, sizeof(message) - 1U);
        }
        // shortcut: poll until native device IRQ subscriptions are available.
        uint64_t deadline = (uint64_t)now > INT64_MAX - UINT64_C(1000000)
                                ? INT64_MAX
                                : (uint64_t)now + UINT64_C(1000000);
        nvidia_wait(&adapter->changed, sequence, deadline);
    }
}

static void stop_interrupts(struct nvidia_adapter *adapter) {
    atomic_store_explicit(&adapter->stopping, true, memory_order_release);
    nvidia_wake(&adapter->changed);
    nvidia_thread_join(&adapter->thread);
}

NV_STATUS nvidia_adapter_open(struct nvidia_device *device) {
    if (device == NULL || !device->listed)
        return NV_ERR_INVALID_ARGUMENT;
    ulock_lock(&device->adapter_lock);
    NV_STATUS status = NV_ERR_NO_MEMORY;
    if (device->adapter_users != 0) {
        if (device->adapter_users != SIZE_MAX) {
            ++device->adapter_users;
            status = NV_OK;
        }
        goto done;
    }
    struct nvidia_adapter *adapter = ucalloc(1, sizeof(*adapter));
    if (adapter == NULL)
        goto done;
    adapter->device = device;
    atomic_init(&adapter->stopping, false);
    atomic_init(&adapter->attached, false);
    atomic_init(&adapter->changed, 0);
    /* Console writes through BAR1 must not race RM setting BAR1 up. Only that:
     * afterwards RM keeps the console mapped, and holding on would freeze a
     * panel this GPU drives on whatever it last showed. */
    int result = nvidia_console_hold();
    if (result != AETHER_OK) {
        status = NV_ERR_OPERATING_SYSTEM;
        goto free_adapter;
    }
    nv_state_t *nv = &device->nv;
    status = rm_ref_dynamic_power(device->stack, nv, NV_DYNAMIC_PM_COARSE);
    if (status != NV_OK)
        goto release_console;
    status = nvidia_work_queue_create(&nv->queue);
    if (status != NV_OK)
        goto release_power;
    status = nvidia_stack_create(&adapter->stack);
    if (status != NV_OK)
        goto destroy_queue;
    status = nvidia_thread_start(&adapter->thread, interrupt_main, adapter);
    if (status != NV_OK)
        goto free_stack;
    if (!rm_init_adapter(device->stack, nv)) {
        status = NV_ERR_OPERATING_SYSTEM;
        stop_interrupts(adapter);
        goto free_stack;
    }
    (void)rm_get_gpu_uuid_raw(device->stack, nv);
    nv->flags |= NV_FLAG_INITIALIZED;
    atomic_store_explicit(&adapter->attached, true, memory_order_release);
    rm_request_dnotifier_state(device->stack, nv);
    rm_unref_dynamic_power(device->stack, nv, NV_DYNAMIC_PM_FINE);
    device->adapter = adapter;
    device->adapter_users = 1;
    nvidia_console_release();
    status = NV_OK;
    goto done;
free_stack:
    ufree(adapter->stack);
destroy_queue: {
    struct os_work_queue *queue = nv->queue;
    nv->queue = NULL;
    nvidia_work_queue_destroy(queue);
}
release_power:
    rm_unref_dynamic_power(device->stack, nv, NV_DYNAMIC_PM_COARSE);
release_console:
    nvidia_console_release();
free_adapter:
    ufree(adapter);
done:
    ulock_unlock(&device->adapter_lock);
    if (status != NV_OK)
        (void)nv_printf(NV_DBG_ERRORS, "NVRM: adapter open failed: 0x%x\n",
                        status);
    return status;
}

void nvidia_adapter_close(struct nvidia_device *device) {
    if (device == NULL)
        return;
    ulock_lock(&device->adapter_lock);
    if (device->adapter_users == 0) {
        static const char message[] =
            "nvidia-open: closing an unopened adapter";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    if (--device->adapter_users == 0) {
        struct nvidia_adapter *adapter = device->adapter;
        nv_state_t *nv = &device->nv;
        if (rm_ref_dynamic_power(device->stack, nv, NV_DYNAMIC_PM_FINE) !=
            NV_OK) {
            static const char message[] =
                "nvidia-open: adapter shutdown power failed";
            aether_log_panic(message, sizeof(message) - 1U);
        }
        rm_disable_adapter(device->stack, nv);
        stop_interrupts(adapter);
        struct os_work_queue *queue = nv->queue;
        nv->queue = NULL;
        nvidia_work_queue_destroy(queue);
        rm_shutdown_adapter(device->stack, nv);
        nv->flags &= ~NV_FLAG_INITIALIZED;
        rm_unref_dynamic_power(device->stack, nv, NV_DYNAMIC_PM_COARSE);
        ufree(adapter->stack);
        ufree(adapter);
        device->adapter = NULL;
    }
    ulock_unlock(&device->adapter_lock);
}
