#ifndef VIRTIO_TRANSPORT_H
#define VIRTIO_TRANSPORT_H

#include <aether/ddi.h>
#include <stdbool.h>

#define VIRTIO_F_VERSION_1 (UINT64_C(1) << 32)
#define VIRTIO_F_EVENT_IDX (UINT64_C(1) << 29)
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_NEEDS_RESET 64U
#define VIRTIO_STATUS_FAILED 128U
#define VIRTIO_INTERRUPT_CONFIG 2U

struct virtio_transport;

struct virtio_transport_ops {
    uint64_t (*features)(struct virtio_transport *transport);
    void (*set_features)(struct virtio_transport *transport, uint64_t features);
    uint32_t (*status)(struct virtio_transport *transport);
    void (*set_status)(struct virtio_transport *transport, uint32_t status);
    uint16_t (*queue_size)(struct virtio_transport *transport, uint16_t index);
    int (*queue)(struct virtio_transport *transport, uint16_t index,
                 uint16_t size, uint64_t descriptors, uint64_t available,
                 uint64_t used);
    void (*notify)(struct virtio_transport *transport, uint16_t index);
    uint32_t (*config)(struct virtio_transport *transport, uint32_t offset);
    void (*set_config)(struct virtio_transport *transport, uint32_t offset,
                       uint32_t value);
    uint32_t (*generation)(struct virtio_transport *transport);
    uint32_t (*acknowledge)(struct virtio_transport *transport);
};

struct virtio_transport {
    const struct virtio_transport_ops *ops;
    aether_handle_t device;
    struct ddi_mapping *windows;
    bool dma_coherent;
    size_t window_count;
    volatile uint8_t *registers;
    uint32_t device_id;
    /* Where the function sits, for a transport that reaches a device through
     * PCI, and the four numbers that say which function it is. */
    bool pci;
    uint16_t pci_segment;
    uint16_t pci_vendor;
    uint16_t pci_device;
    uint16_t pci_subsystem_vendor;
    uint16_t pci_subsystem_device;
    uint8_t pci_bus;
    uint8_t pci_slot;
    uint8_t pci_function;
    uint8_t pci_revision;
    volatile uint8_t *common;
    volatile uint8_t *notify;
    volatile uint16_t **queue_notify;
    size_t queue_notify_count;
    volatile uint8_t *isr;
    volatile uint8_t *device_config;
    uint32_t notify_off_multiplier, notify_size, config_size;
};

/* Maps the device's register window wherever the kernel finds room; the
 * transport records the address in `windows` and `registers`. */
int virtio_mmio_open(struct virtio_transport *transport,
                     aether_handle_t authority,
                     const struct aether_device_info *info);

/* Identify both modern and transitional functions before opening their BARs.
 * Transitional device types are carried by the subsystem device ID. */
static inline bool virtio_pci_matches(const struct aether_device_info *info,
                                      uint32_t type) {
    if (info->kind != AETHER_DEVICE_PCI_BAR || info->pci_vendor != 0x1af4U)
        return false;
    if (info->pci_device >= 0x1040U && info->pci_device <= 0x107fU)
        return (uint32_t)(info->pci_device - 0x1040U) == type;
    return info->pci_device >= 0x1000U && info->pci_device <= 0x103fU &&
           info->pci_subsystem_device == type;
}

/* Shared memory capabilities can describe BARs much larger than the register
 * set. Open the backing without mapping the whole aperture into the driver. */
struct virtio_shared_region {
    aether_handle_t device;
    uint64_t offset, size;
};
int virtio_pci_shared_region(aether_handle_t authority,
                             const struct aether_device_info *function,
                             uint8_t id, struct virtio_shared_region *out);

/* Maps one BAR of a PCI function. */
int virtio_pci_open(struct virtio_transport *transport,
                    aether_handle_t authority,
                    const struct aether_device_info *info);
int virtio_reset(struct virtio_transport *transport);
/* Lets go of a transport that was opened but never claimed. */
void virtio_transport_release(struct virtio_transport *transport);
void virtio_transport_close(struct virtio_transport *transport);

#endif
