#include <aether/ddi.h>
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/lock.h>
#include <aether/string.h>

#include <aether/syscall.h>

static struct ulock lock = ULOCK_INITIALIZER;
static struct device_session bus;

static int connect_bus(aether_handle_t parent) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot || !boot->ddi || (parent && parent != boot->ddi))
        return AETHER_DENIED;
    return bus.channel ? AETHER_OK
                       : device_connect_at(&bus, boot->ddi, DDI_PROTOCOL, 0, 0);
}

int ddi_report(const char *service, const char *modalias) {
    if (!service || !modalias || !*service || !*modalias)
        return AETHER_INVALID;
    size_t name = strnlen(service, AMBUS_NAME_SIZE);
    size_t alias = strlen(modalias);
    if (name == AMBUS_NAME_SIZE || alias > SIZE_MAX - name)
        return AETHER_INVALID;
    size_t bytes = name + alias;
    ulock_lock(&lock);
    int status = connect_bus(0);
    struct device_lane *lane = device_lane_find(bus.lanes, DDI_METADATA);
    if (!status && lane && lane->capacity < bytes) {
        status = device_detach(&bus, DDI_METADATA);
        lane = NULL;
    }
    if (!status && !lane)
        status = device_attach(&bus, DDI_METADATA, DEVICE_WINDOW, bytes, &lane);
    if (!status) {
        char *data = device_window(lane, 0, bytes);
        memcpy(data, service, name);
        memcpy(data + name, modalias, alias);
        struct device_rpc rpc = {.method = DDI_REPORT, .arg = {name, alias}};
        status = device_control(&bus, &rpc);
    }
    ulock_unlock(&lock);
    return status;
}

static int64_t call(aether_handle_t parent, struct device_rpc *rpc,
                    aether_handle_t device, bool memory) {
    ulock_lock(&lock);
    int status = connect_bus(parent);
    const struct device_cap offer = {.handle = device,
                                     .length = rpc->method == DDI_IRQ ? 0U : 1U,
                                     .rights = rpc->method == DDI_IRQ
                                                   ? AETHER_RIGHT_WRITE
                                                   : AETHER_RIGHT_MANAGE};
    struct device_cap result = {0};
    if (!status)
        status = device_invoke(&bus, rpc, device ? &offer : NULL,
                               memory ? &result : NULL);
    ulock_unlock(&lock);
    if (status)
        return status;
    if (memory && !result.handle)
        return AETHER_INVALID;
    return (int64_t)result.handle;
}

static const struct aether_device_info *catalog;
static size_t resources;
static struct ulock catalog_lock = ULOCK_INITIALIZER;

static int map_catalog(void) {
    struct device_rpc rpc = {.method = DDI_RESOURCE};
    int64_t handle = call(0, &rpc, 0, true);
    if (handle < 0)
        return (int)handle;
    int64_t address = AETHER_INVALID;
    if (rpc.arg[0] &&
        rpc.arg[0] <= (SIZE_MAX - AETHER_PAGE_SIZE) / sizeof(*catalog)) {
        size_t length = (size_t)rpc.arg[0] * sizeof(*catalog);
        length =
            (length + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
        address = aether_map_any(0, (aether_handle_t)handle, 0, length,
                                 AETHER_PROT_READ);
    }
    (void)aether_destroy_handle((aether_handle_t)handle);
    if (address < 0)
        return (int)address;
    catalog = (const void *)(uintptr_t)address;
    resources = (size_t)rpc.arg[0];
    return AETHER_OK;
}

int ddi_resource_at(uint64_t ordinal, struct aether_device_info *info) {
    ulock_lock(&catalog_lock);
    int status = catalog ? AETHER_OK : map_catalog();
    if (!status) {
        if (ordinal < resources)
            *info = catalog[ordinal];
        else
            status = AETHER_NOT_FOUND;
    }
    ulock_unlock(&catalog_lock);
    return status;
}

int64_t ddi_open(aether_handle_t parent, uint32_t index) {
    /* Closing the last BAR starts a DMA domain reset. Its next opener
     * can be a sibling driver on another CPU. BUSY from OPEN guarantees
     * no capability was granted. Never replay an ambiguous RPC timeout. */
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    for (;;) {
        struct device_rpc rpc = {.method = DDI_OPEN, .arg = {index}};
        int64_t result = call(parent, &rpc, 0, true);
        if (result != AETHER_BUSY ||
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return result;
        (void)aether_yield();
    }
}

static int64_t query(aether_handle_t parent, uint32_t method, uint32_t index,
                     uint32_t offset, uint32_t width) {
    struct device_rpc rpc = {.method = method, .arg = {index, offset, width}};
    int64_t status = call(parent, &rpc, 0, false);
    return status ? status : (int64_t)rpc.arg[0];
}

int64_t ddi_parent(uint32_t index) { return query(0, DDI_PARENT, index, 0, 0); }

int64_t ddi_console_claim(aether_handle_t uart) {
    struct device_rpc rpc = {.method = DDI_CONSOLE_CLAIM};
    int64_t status = call(0, &rpc, uart, false);
    return status ? status : (int64_t)rpc.arg[0];
}

int ddi_irq_route(uint32_t index, uint32_t line, aether_handle_t channel,
                  uint64_t cookie) {
    struct device_rpc rpc = {.method = DDI_IRQ, .arg = {index, line, cookie}};
    return (int)call(0, &rpc, channel, false);
}

int64_t ddi_config(aether_handle_t parent, uint32_t index, uint32_t offset,
                   uint32_t width) {
    return query(parent, DDI_CONFIG, index, offset, width);
}

static int64_t allocate(aether_handle_t device, size_t size, uint32_t flags) {
    struct device_rpc rpc = {.method = DDI_DMA, .arg = {size, flags}};
    return call(0, &rpc, device, true);
}

int64_t ddi_dma_create(aether_handle_t device, size_t size) {
    return allocate(device, size, AETHER_DMA_ONE_BLOCK);
}

int64_t ddi_dma_create_runs(aether_handle_t device, size_t size) {
    return allocate(device, size, AETHER_DMA_ANY_RUNS);
}

int ddi_find_bar(const struct aether_device_info *function, uint8_t bar,
                 struct aether_device_info *out) {
    if (!function || (function->kind != AETHER_DEVICE_PCI_BAR &&
                      function->kind != AETHER_DEVICE_PCI_FUNCTION))
        return AETHER_INVALID;
    for (uint64_t n = 0;; ++n) {
        struct aether_device_info candidate;
        int status = ddi_resource_at(n, &candidate);
        if (status)
            return status;
        if (candidate.kind == AETHER_DEVICE_PCI_BAR &&
            candidate.pci_segment == function->pci_segment &&
            candidate.pci_bus == function->pci_bus &&
            candidate.pci_slot == function->pci_slot &&
            candidate.pci_function == function->pci_function &&
            candidate.pci_bar == bar) {
            *out = candidate;
            return AETHER_OK;
        }
    }
}

int ddi_map_bar(aether_handle_t parent,
                const struct aether_device_info *function, uint8_t bar,
                uint32_t protections, struct ddi_mapping *out) {
    struct aether_device_info region;
    int status = ddi_find_bar(function, bar, &region);
    return status ? status : ddi_map_region(parent, &region, protections, out);
}
