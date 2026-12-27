#ifndef KERNEL_DEVICE_H
#define KERNEL_DEVICE_H

#include <kernel/memory.h>
#include <aether/device.h>

struct boot_info;
struct device_descriptor;
struct channel;

#define DEVICE_EXCLUSIVE 1U
/* Map as write-combining memory where the architecture can: pixels, not
 * registers. */
#define DEVICE_WRITE_COMBINE 2U

/* What the kernel can do to a device without knowing what it is. */
struct device_ops {
    int (*route)(uint32_t interrupt, struct channel *channel, uint64_t cookie);
    bool (*present)(const struct device_descriptor *descriptor);
    bool (*quiesce)(const struct device_descriptor *descriptor);
    bool (*resume)(const struct device_descriptor *descriptor);
    /* Optional: read the device's configuration space, for its driver. */
    int (*config_read)(const struct device_descriptor *descriptor,
                       uint32_t offset, uint32_t width, uint32_t *value);
    /* Optional: write it; the bus refuses registers the kernel owns. */
    int (*config_write)(const struct device_descriptor *descriptor,
                        uint32_t offset, uint32_t width, uint32_t value);
};

struct device_dma_ops {
    bool coherent;
    int (*map)(void *context, uint64_t physical, size_t size,
               uint64_t *address);
    void (*unmap)(void *context, uint64_t address, size_t size);
    void (*sync)(void *context, void *address, size_t size, uint32_t direction);
};

/* How many interrupt lines a device may declare. */
#define DEVICE_IRQ_LIMIT 8U

struct device_descriptor {
    struct aether_device_info info;
    /* The lines themselves, which stay on this side. */
    uint32_t interrupts[DEVICE_IRQ_LIMIT];
    const struct device_ops *ops;
    void *context;
    struct device_dma_domain *dma_domain;
    uint32_t flags;
    uint32_t protections;
};

/* What a bus may have mapped at once. */
size_t device_dma_budget(void);

struct device_dma_domain *
device_dma_domain_create(size_t limit, const struct device_dma_ops *ops,
                         void *context);
/* Keep the domain's DMA pages below `physical_end`, for windowed buses. */
void device_dma_domain_bound(struct device_dma_domain *domain,
                             uint64_t physical_end);
int device_register(const struct device_descriptor *descriptor);

int device_init(const struct boot_info *boot);
const struct aether_device_info *device_catalog(size_t *size);
struct memory *device_authority_create(void);
struct memory *device_open(struct memory *authority, uint32_t index,
                           int *error);
/* Device memory for a caller that reads it by address: one range, rounded up to
 * the power of two that holds it, which is what a device register or a queue
 * read at its own address needs. */
struct memory *device_dma_create(struct memory *device, size_t size,
                                 int *error);

/* Device memory for a caller that is *given* it rather than told about it: what
 * the pixels behind a resource are, which the device is handed as a list of
 * runs (see `aether_dma_run`) and reads as one array. */
struct memory *device_dma_create_runs(struct memory *device, size_t size,
                                      int *error);
int device_dma_sync(struct memory *memory, size_t offset, size_t length,
                    uint32_t direction);
int device_access(struct memory *memory, bool enable);
int64_t device_console_claim(struct memory *authority, struct memory *uart);
int device_irq(struct memory *authority, uint32_t index, uint32_t line,
               struct channel *channel, uint64_t cookie);
int device_config_read(struct memory *authority, uint32_t index,
                       uint32_t offset, uint32_t width, uint32_t *value);
/* Config space of a function through one of its opened BARs. */
int device_config_access(struct memory *memory, uint32_t offset, uint32_t width,
                         uint32_t *value, bool write);
/* One run of a DMA object, by device or by physical address. */
int device_dma_run(struct memory *memory, uint32_t index, bool physical,
                   struct aether_dma_run *run);
/* A page range of device or DMA memory, shareable without the rest of it. */
struct memory *device_gather(struct memory *source,
                             const struct aether_device_range *ranges,
                             size_t count, uint32_t protections, uint32_t cache,
                             int *error);
struct memory *device_slice(struct memory *source, size_t offset, size_t length,
                            uint32_t protections, uint32_t cache, int *error);
bool device_write_combine(const struct memory *memory);

#endif
