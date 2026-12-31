#ifndef AETHER_DDI_H
#define AETHER_DDI_H
#include <aether/device.h>
#include <aether/ambus.h>
#include <aether/libdevice.h>

#define DDI_PROTOCOL UINT32_C(0x44444901)
enum ddi_method {
    DDI_RESOURCE = DEVICE_FIRST_METHOD,
    DDI_OPEN,
    DDI_CONFIG,
    DDI_DMA,
    DDI_PARENT,
    DDI_IRQ,
    DDI_CONSOLE_CLAIM,
    DDI_REPORT,
    DDI_SUBSCRIBE,
    DDI_PARENTS
};

/* The parent reports one modalias per function or interface after publishing
 * its endpoint. AETHER_BUSY means the registration is still in flight. */
#define DDI_METADATA 1U
int ddi_report(const char *service, const char *modalias);

/* Singleton drivers can serve multiple dynamically attached parents. The
 * bus filters them according to the binding, then wakes notices.queue on
 * changes. A per-parent driver is only ever shown its own parent. */
struct ddi_parent_info {
    uint64_t program;
    char name[AMBUS_NAME_SIZE];
};

struct ddi_discovery {
    struct device_port notices;
    struct device_session session;
    struct ddi_candidate *pending;
    size_t count;
    bool dirty;
    uint64_t retry_at;
};

typedef int (*ddi_probe_fn)(void *context, const char *name,
                            aether_handle_t endpoint);
int ddi_subscribe(struct ddi_discovery *discovery);
/* A borrowed endpoint is valid for the duration of probe. Return AETHER_BUSY
 * for a transient contention, or AETHER_NOT_SUPPORTED to skip the parent. */
int ddi_discover(struct ddi_discovery *discovery, ddi_probe_fn probe,
                 void *context);
void ddi_unsubscribe(struct ddi_discovery *discovery);

struct ddi_mapping {
    aether_handle_t device;
    uintptr_t address, registers;
    size_t mapped, size;
};

/* Map a platform MMIO range, or one BAR on the specified PCI function.
 * A successful call owns the handle and mapping until ddi_unmap_region. */
int ddi_map_region(aether_handle_t parent,
                   const struct aether_device_info *info, uint32_t protections,
                   struct ddi_mapping *out);
int ddi_find_bar(const struct aether_device_info *function, uint8_t bar,
                 struct aether_device_info *out);
int ddi_map_bar(aether_handle_t parent,
                const struct aether_device_info *function, uint8_t bar,
                uint32_t protections, struct ddi_mapping *out);
void ddi_unmap_region(struct ddi_mapping *region);

/* The ordinal indexes this binding only. The returned resource index names
 * the same hardware throughout the lifetime of the parent bus. */
int ddi_resource_at(uint64_t ordinal, struct aether_device_info *info);
int64_t ddi_open(aether_handle_t parent, uint32_t index);
int64_t ddi_config(aether_handle_t parent, uint32_t index, uint32_t offset,
                   uint32_t width);
int64_t ddi_dma_create(aether_handle_t device, size_t size);
int64_t ddi_dma_create_runs(aether_handle_t device, size_t size);
int64_t ddi_parent(uint32_t index);
int64_t ddi_console_claim(aether_handle_t uart);
int ddi_irq_route(uint32_t index, uint32_t line, aether_handle_t channel,
                  uint64_t cookie);
#endif
