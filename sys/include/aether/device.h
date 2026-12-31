#ifndef AETHER_DEVICE_H
#define AETHER_DEVICE_H

#include <aether/types.h>
#include <stdbool.h>
#include <stddef.h>

#define AETHER_DEVICE_VIRTIO_MMIO 1U
#define AETHER_DEVICE_PL011 2U
#define AETHER_DEVICE_NS16550 3U
#define AETHER_DEVICE_PCI_HOST 4U
#define AETHER_DEVICE_PCI_BAR 5U
#define AETHER_DEVICE_PS2 6U
#define AETHER_DEVICE_FRAMEBUFFER 7U
#define AETHER_DEVICE_PCI_BRIDGE 8U
#define AETHER_DEVICE_PCI_FUNCTION 9U

#define AETHER_DEVICE_RESOURCE_MMIO 1U
#define AETHER_DEVICE_RESOURCE_IOPORT 2U
#define AETHER_DEVICE_RESOURCE_PCI_CONFIG 3U
#define AETHER_DEVICE_RESOURCE_PCI_FUNCTION_CONFIG 4U

/* PCI Express functions expose a 4 KiB configuration space. */
#define AETHER_PCI_CONFIG_SPACE_SIZE 0x1000U

/* The DMA domain guarantees CPU/device cache coherence. Publication still
 * requires the driver's normal memory ordering barriers. */
#define AETHER_DEVICE_DMA_COHERENT 1U

/* NS16550 MMIO layout; zero flags describe byte-wide consecutive registers. */
#define AETHER_DEVICE_SERIAL_SHIFT_BITS 8U
#define AETHER_DEVICE_SERIAL_SHIFT_MASK (15U << AETHER_DEVICE_SERIAL_SHIFT_BITS)
#define AETHER_DEVICE_SERIAL_WIDTH32 (1U << 12)

#define AETHER_DMA_TO_DEVICE 1U
#define AETHER_DMA_FROM_DEVICE 2U
#define AETHER_DMA_BIDIRECTIONAL 3U

struct aether_device_info {
    uint64_t address;
    uint64_t size;
    uint32_t kind;
    uint32_t index;
    uint32_t resource;
    uint32_t flags;
    uint16_t pci_segment;
    uint8_t pci_bus;
    uint8_t pci_slot;
    uint8_t pci_function;
    uint8_t pci_bar;
    uint16_t pci_vendor;
    uint16_t pci_device;
    uint32_t interrupt_count;
    /* The two identifiers a function carries besides its own, which are the
     * pair a subsystem -- a card, a board, a virtual machine's own name for the
     * function -- puts there. */
    uint16_t pci_subsystem_vendor;
    uint16_t pci_subsystem_device;
};

struct aether_dma_info {
    uint64_t address;
    uint64_t size;
};

/* What a caller may ask of an allocation. */
#define AETHER_DMA_ONE_BLOCK 0U
#define AETHER_DMA_ANY_RUNS 1U

/* One stretch of device memory a DMA object is made of. */
struct aether_dma_run {
    uint64_t address;
    uint64_t length;
};

int aether_dma_run(aether_handle_t memory, uint32_t index,
                   struct aether_dma_run *run);

int64_t aether_dma_create_runs(aether_handle_t device, size_t size);
/* Route a declared interrupt to a notification channel. Zero removes a
 * route. The interrupt cookie and sender_program == 0 identify a wakeup. */
/* Return the first log sequence for exclusive UART ownership. */
int64_t aether_device_console_claim(aether_handle_t authority,
                                    aether_handle_t uart);
int aether_device_irq(aether_handle_t authority, uint32_t index, uint32_t line,
                      aether_handle_t channel, uint64_t cookie);
int64_t aether_device_open(aether_handle_t authority, uint32_t index);
int aether_device_access(aether_handle_t device, bool enable);
/* Read 1, 2 or 4 bytes of a catalog device's configuration space, such as a
 * PCI function's, without opening it; the value, or a negative error. */
int64_t aether_device_config(aether_handle_t authority, uint32_t index,
                             uint32_t offset, uint32_t width);
int64_t aether_dma_create(aether_handle_t device, size_t size);
int aether_dma_info(aether_handle_t memory, struct aether_dma_info *info);
int aether_dma_sync(aether_handle_t memory, size_t offset, size_t length,
                    uint32_t direction);

/* Config space through an opened BAR of the function; writes need MANAGE. */
int64_t aether_pci_read(aether_handle_t device, uint32_t offset,
                        uint32_t width);
int aether_pci_write(aether_handle_t device, uint32_t offset, uint32_t width,
                     uint32_t value);
/* A run by CPU physical address rather than device address (MANAGE). */
int aether_dma_physical_run(aether_handle_t memory, uint32_t index,
                            struct aether_dma_run *run);

/* How a slice of memory is mapped by whoever is handed it. */
#define AETHER_SLICE_DEFAULT 0U
#define AETHER_SLICE_UNCACHED 1U
#define AETHER_SLICE_WRITE_COMBINE 2U
/* Only for a device window explicitly backed by coherent RAM. */
#define AETHER_SLICE_CACHED 3U

/* A page-aligned window of device or DMA memory that can be handed to
 * another program without the rest of the object. */
int64_t aether_device_slice(aether_handle_t memory, uint64_t offset,
                            uint64_t length, uint32_t protections,
                            uint32_t cache);

/* A logical buffer whose pages occupy multiple ranges of one backing object. */
struct aether_device_range {
    uint64_t offset, length;
};
int64_t aether_device_gather(aether_handle_t source,
                             const struct aether_device_range *ranges,
                             size_t count, uint32_t protections,
                             uint32_t cache);

#endif
