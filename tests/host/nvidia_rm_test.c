#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/gpu/nvidia-open/rm.c"

static size_t allocations, steps, fail_step, bus_count, private_count,
    notifications;
static size_t rm_starts, rm_stops;
static bool work_active, timers_active, nvlink_active, rm_active;
static bool use_altstack = true, extra_bar, missing_bar, empty_fb;
static NvU32 commands[2] = {1, 1};

static bool fail(void) { return ++steps == fail_step; }

void *umalloc(size_t size) {
    if (fail())
        return NULL;
    void *pointer = malloc(size);
    assert(pointer != NULL);
    ++allocations;
    return pointer;
}

void *ucalloc(size_t count, size_t size) {
    assert(count == 1);
    void *pointer = umalloc(size);
    if (pointer != NULL)
        memset(pointer, 0, size);
    return pointer;
}

void ufree(void *pointer) {
    if (pointer != NULL) {
        assert(allocations != 0);
        --allocations;
        free(pointer);
    }
}

void ulock_init(struct ulock *lock) { atomic_init(&lock->word, 0); }

void ulock_lock(struct ulock *lock) {
    assert(atomic_exchange(&lock->word, 1) == 0);
}

void ulock_unlock(struct ulock *lock) {
    assert(atomic_exchange(&lock->word, 0) == 1);
}

int nv_printf(NvU32 level, const char *format, ...) {
    assert(level == NV_DBG_ERRORS && format != NULL);
    return 0;
}

_Noreturn void aether_log_panic(const char *message, size_t size) {
    fprintf(stderr, "unexpected panic: %.*s\n", (int)size, message);
    abort();
}

int nvidia_bus_open(struct nvidia_bus *bus, aether_handle_t authority,
                    const struct aether_device_info *info) {
    assert(authority == 123 && info->index < 2);
    if (fail())
        return AETHER_FAULT;
    bus->pci = *info;
    bus->page = 4096;
    const unsigned int bars[] = {3, 0, 5, 1};
    for (size_t i = 0; i < sizeof(bars) / sizeof(*bars); ++i) {
        struct nvidia_region *region = ucalloc(1, sizeof(*region));
        if (region == NULL) {
            nvidia_bus_close(bus);
            return AETHER_NO_MEMORY;
        }
        region->info = *info;
        region->info.pci_bar =
            (uint8_t)(missing_bar && bars[i] == 0 ? 2 : bars[i]);
        region->info.resource = bars[i] == 5 && !extra_bar
                                    ? AETHER_DEVICE_RESOURCE_IOPORT
                                    : AETHER_DEVICE_RESOURCE_MMIO;
        region->info.address = 0x10000000U + bars[i] * 0x100000U;
        region->info.size = empty_fb && bars[i] == 1 ? 0 : 0x10000U;
        region->next = bus->regions;
        bus->regions = region;
    }
    bus->device = info->index + 1U;
    ++bus_count;
    return AETHER_OK;
}

void nvidia_bus_close(struct nvidia_bus *bus) {
    while (bus->regions != NULL) {
        struct nvidia_region *region = bus->regions;
        bus->regions = region->next;
        ufree(region);
    }
    ufree(bus->mappings);
    if (bus->device != 0) {
        assert(bus_count != 0);
        --bus_count;
    }
    memset(bus, 0, sizeof(*bus));
}

int nvidia_bus_map(struct nvidia_bus *bus, uint64_t physical, size_t size,
                   void **out) {
    assert(physical == 0x10000000U && size == 0x10000U);
    assert(bus->mappings == NULL);
    *out = umalloc(64);
    if (*out == NULL)
        return AETHER_NO_MEMORY;
    bus->mappings = *out;
    return AETHER_OK;
}

int64_t aether_pci_read(aether_handle_t device, uint32_t offset,
                        uint32_t width) {
    assert(device >= 1 && device <= 2);
    if (fail())
        return AETHER_FAULT;
    if (offset == 8 && width == 4)
        return 0x030000a1;
    if (offset == 0x2c && width == 4)
        return 0xabcd10de;
    assert(offset == PCI_COMMAND && width == 2);
    return commands[device - 1U];
}

int aether_pci_write(aether_handle_t device, uint32_t offset, uint32_t width,
                     uint32_t value) {
    assert(device >= 1 && device <= 2 && offset == PCI_COMMAND && width == 2);
    if (fail())
        return AETHER_FAULT;
    commands[device - 1U] = value;
    return AETHER_OK;
}

NV_STATUS nvidia_stack_create(nvidia_stack_t **out) {
    *out = NULL;
    if (use_altstack) {
        *out = umalloc(sizeof(**out));
        if (*out == NULL)
            return NV_ERR_NO_MEMORY;
    }
    return NV_OK;
}

NV_STATUS nvidia_work_init(void) {
    assert(!work_active);
    if (fail())
        return NV_ERR_NO_MEMORY;
    work_active = true;
    return NV_OK;
}

void nvidia_work_shutdown(void) {
    assert(work_active && !rm_active && !timers_active && !nvlink_active);
    work_active = false;
}

NV_STATUS nvidia_timers_init(nv_state_t *nv) {
    assert(work_active && !timers_active && nv == nv_get_ctl_state());
    if (fail())
        return NV_ERR_NO_MEMORY;
    timers_active = true;
    return NV_OK;
}

void nvidia_timers_shutdown(void) {
    assert(timers_active && !rm_active && !nvlink_active);
    timers_active = false;
}

NV_STATUS os_flush_work_queue(struct os_work_queue *queue, NvBool unload) {
    assert(queue == NULL && unload && work_active);
    return NV_OK;
}

void nv_stop_snapshot_timer(void) { assert(timers_active); }

NvlStatus nvlink_lib_initialize(void) {
    assert(timers_active && !nvlink_active);
    if (fail())
        return 1;
    nvlink_active = true;
    return NVL_SUCCESS;
}

NvlStatus nvlink_lib_unload(void) {
    assert(nvlink_active && !rm_active);
    nvlink_active = false;
    return NVL_SUCCESS;
}

NvBool rm_init_rm(nvidia_stack_t *stack) {
    assert((stack != NULL) == use_altstack);
    assert(!rm_active && nvlink_active &&
           nv_get_ctl_state()->flags == NV_FLAG_CONTROL);
    if (fail())
        return NV_FALSE;
    rm_active = true;
    ++rm_starts;
    return NV_TRUE;
}

void rm_shutdown_rm(nvidia_stack_t *stack) {
    assert((stack != NULL) == use_altstack && rm_active);
    assert(nv_get_ctl_state()->event_spinlock == NULL && private_count == 0);
    rm_active = false;
    ++rm_stops;
}

NvBool rm_init_event_locks(nvidia_stack_t *stack, nv_state_t *nv) {
    assert((stack != NULL) == use_altstack && rm_active &&
           nv->event_spinlock == NULL);
    nv->event_spinlock = umalloc(1);
    return nv->event_spinlock != NULL;
}

void rm_destroy_event_locks(nvidia_stack_t *stack, nv_state_t *nv) {
    assert((stack != NULL) == use_altstack && rm_active &&
           nv->event_spinlock != NULL);
    ufree(nv->event_spinlock);
    nv->event_spinlock = NULL;
}

NvBool rm_is_supported_pci_device(NvU8 pci_class, NvU8 subclass, NvU16 vendor,
                                  NvU16 product, NvU16 subvendor,
                                  NvU16 subproduct, NvBool warn) {
    assert(pci_class == 3 && subclass == 0 && vendor == 0x10de &&
           product == 0x2684);
    assert(subvendor == 0x10de && subproduct == 0xabcd && warn);
    return !fail();
}

NvBool rm_wait_for_bar_firewall(nvidia_stack_t *stack, NvU32 domain, NvU8 bus,
                                NvU8 slot, NvU8 function, NvU16 product,
                                NvU16 subsystem) {
    assert((stack != NULL) == use_altstack && rm_active);
    assert(domain == 1 && bus == 2 && slot < 2 && function == 0);
    assert(product == 0x2684 && subsystem == 0xabcd);
    return !fail();
}

NV_STATUS rm_is_supported_device(nvidia_stack_t *stack, nv_state_t *nv) {
    assert((stack != NULL) == use_altstack && rm_active &&
           nv->event_spinlock != NULL);
    assert(nv->regs == &nv->bars[0] && nv->fb == &nv->bars[1]);
    /* RM maps the registers itself: RmSetupRegisters asserts they are not. */
    assert(nv->regs->map == NULL && nv->regs->map_u == NULL);
    assert(nv->bars[0].offset == 0x10 && nv->bars[1].offset == 0x14);
    assert(nv->bars[2].offset == 0x1c && nv->bars[1].map == NULL);
    assert(nv->os_state == nv->handle && nv->dma_dev->bus == nv->os_state);
    assert(nv->dma_mask == UINT64_MAX && nv->dma_dev->mask == UINT64_MAX);
    assert(nv->cpu_numa_node_id == -1);
    return fail() ? NV_ERR_NOT_SUPPORTED : NV_OK;
}

NvBool rm_init_private_state(nvidia_stack_t *stack, nv_state_t *nv) {
    assert((stack != NULL) == use_altstack && nv->priv == NULL);
    nv->priv = umalloc(1);
    if (nv->priv != NULL) {
        nv->gpu_id = 100U + nv->pci_info.slot;
        ++private_count;
    }
    return nv->priv != NULL;
}

void rm_free_private_state(nvidia_stack_t *stack, nv_state_t *nv) {
    assert((stack != NULL) == use_altstack && nv->priv != NULL);
    assert(private_count != 0 && nv->event_spinlock != NULL);
    --private_count;
    ufree(nv->priv);
    nv->priv = NULL;
}

void rm_set_rm_firmware_requested(nvidia_stack_t *stack, nv_state_t *nv) {
    assert((stack != NULL) == use_altstack && nv->priv != NULL);
}

void rm_notify_gpu_addition(nvidia_stack_t *stack, nv_state_t *nv) {
    assert((stack != NULL) == use_altstack && nv->priv != NULL);
    assert(nv_get_adapter_state(nv->pci_info.domain, nv->pci_info.bus,
                                nv->pci_info.slot) == nv);
    ++notifications;
}

void rm_notify_gpu_removal(nvidia_stack_t *stack, nv_state_t *nv) {
    assert((stack != NULL) == use_altstack && nv->priv != NULL);
    assert(nv_get_adapter_state(nv->pci_info.domain, nv->pci_info.bus,
                                nv->pci_info.slot) == nv);
    assert(notifications != 0);
    --notifications;
}

static void clean(void) {
    assert(allocations == 0 && module_users == 0 && devices == NULL);
    assert(!work_active && !timers_active && !nvlink_active && !rm_active);
    assert(private_count == 0 && notifications == 0 && bus_count == 0);
    assert(commands[0] == 1 && commands[1] == 1 && rm_starts == rm_stops);
}

int main(void) {
    struct aether_device_info info = {.index = 0,
                                      .pci_segment = 1,
                                      .pci_bus = 2,
                                      .pci_slot = 0,
                                      .pci_vendor = 0x10de,
                                      .pci_device = 0x2684};
    struct nvidia_device *device = NULL, *other = NULL;
    assert(nvidia_rm_open(&device, 123, &info) == NV_OK && device != NULL);
    size_t count = steps;
    assert(module_users == 1 && notifications == 1);
    nv_gpu_info_t enumerated[NV_MAX_GPUS];
    assert(nvidia_rm_enumerate(NULL) == 0);
    assert(nvidia_rm_enumerate(enumerated) == 1);
    assert(enumerated[0].gpu_id == device->nv.gpu_id &&
           enumerated[0].os_device_ptr == &device->bus);
    assert(enumerated[0].pci_info.domain == 1 &&
           enumerated[0].pci_info.bus == 2);
    assert(!enumerated[0].needs_numa_setup && !enumerated[0].is_soc_disp);
    assert(commands[0] == (1 | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER |
                           PCI_COMMAND_INTX_DISABLE));
    assert(nvidia_rm_get(UINT32_MAX) == NULL);
    atomic_store(&device->references, SIZE_MAX);
    assert(nvidia_rm_get(device->nv.gpu_id) == NULL);
    atomic_store(&device->references, 1);
    assert(nvidia_rm_get(device->nv.gpu_id) == device);
    nvidia_rm_close(device);
    assert(module_users == 1 && device->closing && notifications == 1);
    assert(nvidia_rm_get(device->nv.gpu_id) == NULL);
    assert(nvidia_rm_enumerate(enumerated) == 0);
    nvidia_rm_close(device);
    nvidia_rm_put(device);
    clean();
    for (fail_step = 1; fail_step <= count; ++fail_step) {
        steps = 0;
        device = (void *)1;
        assert(nvidia_rm_open(&device, 123, &info) != NV_OK && device == NULL);
        clean();
    }
    fail_step = steps = 0;
    assert(nvidia_rm_open(&device, 123, &info) == NV_OK);
    size_t starts = rm_starts;
    info.index = info.pci_slot = 1;
    assert(nvidia_rm_open(&other, 123, &info) == NV_OK);
    assert(rm_starts == starts && module_users == 2 && notifications == 2);
    nvidia_rm_close(device);
    assert(module_users == 1 && rm_active && private_count == 1);
    assert(nv_get_adapter_state(1, 2, 0) == NULL);
    assert(nv_get_adapter_state(1, 2, 1) == &other->nv);
    nvidia_rm_close(other);
    clean();
    use_altstack = false;
    assert(nvidia_rm_open(&device, 123, &info) == NV_OK &&
           device->stack == NULL);
    nvidia_rm_close(device);
    clean();
    extra_bar = true;
    assert(nvidia_rm_open(&device, 123, &info) == NV_ERR_NOT_SUPPORTED);
    extra_bar = false;
    clean();
    missing_bar = true;
    assert(nvidia_rm_open(&device, 123, &info) == NV_ERR_INVALID_ARGUMENT);
    missing_bar = false;
    clean();
    empty_fb = true;
    assert(nvidia_rm_open(&device, 123, &info) == NV_ERR_INVALID_ARGUMENT);
    empty_fb = false;
    clean();
    device = (void *)1;
    assert(nvidia_rm_open(&device, 0, &info) == NV_ERR_INVALID_ARGUMENT &&
           device == NULL);
    assert(nvidia_rm_open(NULL, 123, &info) == NV_ERR_INVALID_ARGUMENT);
    assert(nvidia_rm_open(&device, 123, NULL) == NV_ERR_INVALID_ARGUMENT &&
           device == NULL);
    nvidia_rm_close(NULL);
    clean();
    printf("NVIDIA RM probe lifecycle: %zu failure points, shared module and "
           "rollback passed\n",
           count);
    return 0;
}
