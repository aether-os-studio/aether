#include "rm.h"
#include "async.h"
#include "thread.h"
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <nvlink_export.h>
#include <os-interface.h>

enum {
    PCI_COMMAND = 4,
    PCI_COMMAND_MEMORY = 1U << 1,
    PCI_COMMAND_MASTER = 1U << 2,
    PCI_COMMAND_INTX_DISABLE = 1U << 10,
    PCI_BAR_BASE = 0x10,
    PCI_BAR_COUNT = 6
};

static struct ulock module_lock = ULOCK_INITIALIZER;
static struct ulock devices_lock = ULOCK_INITIALIZER;
static size_t module_users;
static nv_state_t control;
static nvidia_stack_t *module_stack;
static struct nvidia_device *devices;

static void flush_work(void) {
    if (os_flush_work_queue(NULL, NV_TRUE) != NV_OK) {
        static const char message[] = "nvidia-open: RM work drain failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
}

static void stop_nvlink(void) {
    if (nvlink_lib_unload() != NVL_SUCCESS) {
        static const char message[] = "nvidia-open: NVLink unload failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
}

NV_STATUS nvidia_rm_module_get(void) {
    NV_STATUS status = NV_ERR_NO_MEMORY;
    ulock_lock(&module_lock);
    if (module_users != 0) {
        if (module_users != SIZE_MAX) {
            ++module_users;
            status = NV_OK;
        }
        goto done;
    }
    memset(&control, 0, sizeof(control));
    control.flags = NV_FLAG_CONTROL;
    status = nvidia_stack_create(&module_stack);
    if (status != NV_OK)
        goto done;
    status = nvidia_work_init();
    if (status != NV_OK)
        goto free_stack;
    status = nvidia_timers_init(&control);
    if (status != NV_OK)
        goto stop_work;
    status = NV_ERR_OPERATING_SYSTEM;
    if (nvlink_lib_initialize() != NVL_SUCCESS)
        goto stop_timers;
    if (!rm_init_rm(module_stack))
        goto unload_nvlink;
    if (!rm_init_event_locks(module_stack, &control)) {
        status = NV_ERR_NO_MEMORY;
        nv_stop_snapshot_timer();
        flush_work();
        rm_shutdown_rm(module_stack);
        goto unload_nvlink;
    }
    module_users = 1;
    status = NV_OK;
    goto done;
unload_nvlink:
    stop_nvlink();
stop_timers:
    nvidia_timers_shutdown();
stop_work:
    nvidia_work_shutdown();
free_stack:
    ufree(module_stack);
    module_stack = NULL;
done:
    ulock_unlock(&module_lock);
    return status;
}

void nvidia_rm_module_put(void) {
    ulock_lock(&module_lock);
    if (--module_users == 0) {
        nv_stop_snapshot_timer();
        flush_work();
        rm_destroy_event_locks(module_stack, &control);
        rm_shutdown_rm(module_stack);
        stop_nvlink();
        nvidia_timers_shutdown();
        nvidia_work_shutdown();
        ufree(module_stack);
        module_stack = NULL;
        memset(&control, 0, sizeof(control));
    }
    ulock_unlock(&module_lock);
}

nv_state_t *NV_API_CALL nv_get_ctl_state(void) { return &control; }

nv_state_t *NV_API_CALL nv_get_adapter_state(NvU32 domain, NvU8 bus,
                                             NvU8 slot) {
    nv_state_t *found = NULL;
    ulock_lock(&devices_lock);
    for (struct nvidia_device *device = devices; device != NULL;
         device = device->next) {
        nv_state_t *nv = &device->nv;
        if (nv->pci_info.domain == domain && nv->pci_info.bus == bus &&
            nv->pci_info.slot == slot) {
            found = nv;
            break;
        }
    }
    ulock_unlock(&devices_lock);
    return found;
}

static void destroy_device(struct nvidia_device *device) {
    if (device == NULL)
        return;
    nv_state_t *nv = &device->nv;
    if (device->adapter_users != 0) {
        static const char message[] = "nvidia-open: removing an open adapter";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    if (device->listed) {
        rm_notify_gpu_removal(device->stack, nv);
        flush_work();
        ulock_lock(&devices_lock);
        struct nvidia_device **link = &devices;
        while (*link != device)
            link = &(*link)->next;
        *link = device->next;
        ulock_unlock(&devices_lock);
    }
    if (device->private_state)
        rm_free_private_state(device->stack, nv);
    if (device->event_locks)
        rm_destroy_event_locks(device->stack, nv);
    if (device->module)
        nvidia_rm_module_put();
    ufree(device->stack);
    if (device->configured && aether_pci_write(device->bus.device, PCI_COMMAND,
                                               2, device->command) != AETHER_OK)
        (void)nv_printf(NV_DBG_ERRORS, "NVRM: failed to restore PCI command\n");
    nvidia_bus_close(&device->bus);
    ufree(device);
}

struct nvidia_device *nvidia_rm_get(NvU32 gpu_id) {
    struct nvidia_device *found = NULL;
    ulock_lock(&devices_lock);
    for (struct nvidia_device *device = devices; device != NULL;
         device = device->next) {
        if (device->nv.gpu_id != gpu_id || device->closing)
            continue;
        size_t users = atomic_load(&device->references);
        do {
            if (users == SIZE_MAX)
                goto done;
        } while (!atomic_compare_exchange_weak(&device->references, &users,
                                               users + 1));
        found = device;
        break;
    }
done:
    ulock_unlock(&devices_lock);
    return found;
}

void nvidia_rm_put(struct nvidia_device *device) {
    if (device == NULL)
        return;
    size_t users =
        atomic_fetch_sub_explicit(&device->references, 1, memory_order_acq_rel);
    if (users == 0) {
        static const char message[] = "nvidia-open: device reference underflow";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    if (users == 1)
        destroy_device(device);
}

void nvidia_rm_close(struct nvidia_device *device) {
    if (device == NULL)
        return;
    ulock_lock(&devices_lock);
    if (device->closing) {
        ulock_unlock(&devices_lock);
        return;
    }
    device->closing = true;
    ulock_unlock(&devices_lock);
    nvidia_rm_put(device);
}

NvU32 nvidia_rm_enumerate(nv_gpu_info_t *info) {
    if (info == NULL)
        return 0;
    NvU32 count = 0;
    ulock_lock(&devices_lock);
    for (struct nvidia_device *device = devices; device != NULL;
         device = device->next) {
        if (device->closing)
            continue;
        if (count == NV_MAX_GPUS) {
            count = 0;
            break;
        }
        nv_state_t *nv = &device->nv;
        info[count++] =
            (nv_gpu_info_t){.gpu_id = nv->gpu_id,
                            .pci_info = {.domain = nv->pci_info.domain,
                                         .bus = nv->pci_info.bus,
                                         .slot = nv->pci_info.slot,
                                         .function = nv->pci_info.function},
                            .os_device_ptr = &device->bus};
    }
    ulock_unlock(&devices_lock);
    return count;
}

static NV_STATUS native_status(int status) {
    return status == AETHER_NO_MEMORY       ? NV_ERR_NO_MEMORY
           : status == AETHER_NOT_FOUND     ? NV_ERR_NOT_SUPPORTED
           : status == AETHER_NOT_SUPPORTED ? NV_ERR_NOT_SUPPORTED
           : status == AETHER_INVALID       ? NV_ERR_INVALID_ARGUMENT
                                            : NV_ERR_OPERATING_SYSTEM;
}

static NV_STATUS apertures(struct nvidia_device *device) {
    nv_state_t *nv = &device->nv;
    size_t index = 0;
    for (unsigned int bar = 0; bar < PCI_BAR_COUNT; ++bar) {
        for (struct nvidia_region *region = device->bus.regions; region != NULL;
             region = region->next) {
            if (region->info.pci_bar != bar ||
                region->info.resource != AETHER_DEVICE_RESOURCE_MMIO)
                continue;
            if (index == sizeof(nv->bars) / sizeof(*nv->bars))
                return NV_ERR_NOT_SUPPORTED;
            nv_aperture_t *aperture = &nv->bars[index++];
            aperture->cpu_address = region->info.address;
            aperture->size = region->info.size;
            aperture->offset = PCI_BAR_BASE + 4U * bar;
        }
    }
    if (index <= NV_GPU_BAR_INDEX_FB || nv->bars[0].offset != PCI_BAR_BASE ||
        nv->bars[NV_GPU_BAR_INDEX_FB].size == 0 || nv->bars[0].size == 0 ||
        nv->bars[0].size > SIZE_MAX)
        return NV_ERR_INVALID_ARGUMENT;
    nv->regs = &nv->bars[NV_GPU_BAR_INDEX_REGS];
    nv->fb = &nv->bars[NV_GPU_BAR_INDEX_FB];
    /* RM maps the registers itself, in RmSetupRegisters. */
    return NV_OK;
}

NV_STATUS nvidia_rm_open(struct nvidia_device **out, aether_handle_t authority,
                         const struct aether_device_info *info) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *out = NULL;
    if (authority == 0 || info == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    struct nvidia_device *device = ucalloc(1, sizeof(*device));
    if (device == NULL)
        return NV_ERR_NO_MEMORY;
    ulock_init(&device->adapter_lock);
    atomic_init(&device->references, 1);
    int result = nvidia_bus_open(&device->bus, authority, info);
    NV_STATUS status = native_status(result);
    if (result != AETHER_OK)
        goto failed;
    int64_t revision = aether_pci_read(device->bus.device, 8, 4);
    int64_t subsystem = aether_pci_read(device->bus.device, 0x2c, 4);
    int64_t command = aether_pci_read(device->bus.device, PCI_COMMAND, 2);
    if (revision < 0 || subsystem < 0 || command < 0) {
        status = NV_ERR_OPERATING_SYSTEM;
        goto failed;
    }
    if (!rm_is_supported_pci_device(
            (NvU8)((uint64_t)revision >> 24), (NvU8)((uint64_t)revision >> 16),
            info->pci_vendor, info->pci_device, (NvU16)subsystem,
            (NvU16)((uint64_t)subsystem >> 16), NV_TRUE)) {
        status = NV_ERR_NOT_SUPPORTED;
        goto failed;
    }
    nv_state_t *nv = &device->nv;
    nv->pci_info.domain = info->pci_segment;
    nv->pci_info.bus = info->pci_bus;
    nv->pci_info.slot = info->pci_slot;
    nv->pci_info.function = info->pci_function;
    nv->pci_info.vendor_id = info->pci_vendor;
    nv->pci_info.device_id = info->pci_device;
    nv->subsystem_vendor = (NvU16)subsystem;
    nv->subsystem_id = (NvU16)((uint64_t)subsystem >> 16);
    nv->os_state = &device->bus;
    nv->handle = &device->bus;
    nv->cpu_numa_node_id = -1;
    nv->dma_mask = UINT64_MAX;
    device->dma =
        (struct nv_dma_device){.bus = &device->bus, .mask = UINT64_MAX};
    nv->dma_dev = &device->dma;
    device->command = (NvU16)command;
    device->configured = true;
    if (aether_pci_write(device->bus.device, PCI_COMMAND, 2,
                         (NvU32)command | PCI_COMMAND_MEMORY |
                             PCI_COMMAND_MASTER | PCI_COMMAND_INTX_DISABLE) !=
        AETHER_OK) {
        status = NV_ERR_OPERATING_SYSTEM;
        goto failed;
    }
    status = nvidia_rm_module_get();
    if (status != NV_OK)
        goto failed;
    device->module = true;
    status = nvidia_stack_create(&device->stack);
    if (status != NV_OK)
        goto failed;
    if (!rm_wait_for_bar_firewall(device->stack, nv->pci_info.domain,
                                  nv->pci_info.bus, nv->pci_info.slot,
                                  nv->pci_info.function, nv->pci_info.device_id,
                                  nv->subsystem_id)) {
        status = NV_ERR_TIMEOUT_RETRY;
        goto failed;
    }
    status = apertures(device);
    if (status != NV_OK)
        goto failed;
    status = NV_ERR_NO_MEMORY;
    if (!rm_init_event_locks(device->stack, nv))
        goto failed;
    device->event_locks = true;
    status = rm_is_supported_device(device->stack, nv);
    if (status != NV_OK)
        goto failed;
    status = NV_ERR_OPERATING_SYSTEM;
    if (!rm_init_private_state(device->stack, nv))
        goto failed;
    device->private_state = true;
    rm_set_rm_firmware_requested(device->stack, nv);
    ulock_lock(&devices_lock);
    device->next = devices;
    devices = device;
    device->listed = true;
    ulock_unlock(&devices_lock);
    rm_notify_gpu_addition(device->stack, nv);
    *out = device;
    return NV_OK;
failed:
    (void)nv_printf(NV_DBG_ERRORS, "NVRM: probe failed: 0x%x\n", status);
    nvidia_rm_close(device);
    return status;
}
