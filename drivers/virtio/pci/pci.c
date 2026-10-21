#include "../transport.h"
#include <aether/device.h>
#include <aether/info.h>
#include <aether/io.h>
#include <aether/syscall.h>

#define PCI_FUNCTION_SIZE UINT64_C(0x1000)
#define PCI_DEVICE_SIZE (8 * PCI_FUNCTION_SIZE)
#define PCI_BUS_SIZE (32 * PCI_DEVICE_SIZE)

#define PCI_DEVICE 0x02
#define PCI_STATUS 0x06
#define PCI_REVISION 0x08
#define PCI_CAPABILITIES 0x34
#define PCI_SUBSYSTEM_DEVICE 0x2e

#define PCI_STATUS_CAPABILITIES 0x0010U

#define PCI_CAP_VENDOR 0x09U
#define PCI_CAP_VIRTIO_COMMON 1U
#define PCI_CAP_VIRTIO_NOTIFY 2U
#define PCI_CAP_VIRTIO_ISR 3U
#define PCI_CAP_VIRTIO_DEVICE 4U
#define PCI_CAP_LIST_LIMIT 48U

#define COMMON_DEVICE_FEATURE_SELECT 0x00
#define COMMON_DEVICE_FEATURE 0x04
#define COMMON_DRIVER_FEATURE_SELECT 0x08
#define COMMON_DRIVER_FEATURE 0x0c
#define COMMON_DEVICE_STATUS 0x14
#define COMMON_CONFIG_GENERATION 0x15
#define COMMON_QUEUE_SELECT 0x16
#define COMMON_QUEUE_SIZE 0x18
#define COMMON_QUEUE_ENABLE 0x1c
#define COMMON_QUEUE_NOTIFY_OFF 0x1e
#define COMMON_QUEUE_DESC 0x20
#define COMMON_QUEUE_DRIVER 0x28
#define COMMON_QUEUE_DEVICE 0x30

#define PCI_VIRTIO_LEGACY_FIRST 0x1000U
#define PCI_VIRTIO_LEGACY_LAST 0x103fU
#define PCI_VIRTIO_MODERN_FIRST 0x1040U
#define PCI_VIRTIO_MODERN_LAST 0x107fU
#define VIRTIO_TYPE_LIMIT 0x3fU

struct pci_region {
    uint8_t bar;
    uint32_t offset;
    uint32_t length;
    uint32_t multiplier;
    bool found;
};

static uint8_t read8(volatile uint8_t *config, size_t offset) {
    uint8_t value = config[offset];
    aether_io_barrier();
    return value;
}

static uint16_t read16(volatile uint8_t *config, size_t offset) {
    uint16_t value = *(volatile uint16_t *)(config + offset);
    aether_io_barrier();
    return value;
}

static uint32_t read32(volatile uint8_t *config, size_t offset) {
    uint32_t value = *(volatile uint32_t *)(config + offset);
    aether_io_barrier();
    return value;
}

static uint8_t common_read8(struct virtio_transport *transport, size_t offset) {
    uint8_t value = transport->common[offset];
    aether_io_barrier();
    return value;
}

static void common_write8(struct virtio_transport *transport, size_t offset,
                          uint8_t value) {
    aether_io_barrier();
    transport->common[offset] = value;
    aether_io_barrier();
}

static uint16_t common_read16(struct virtio_transport *transport,
                              size_t offset) {
    uint16_t value = *(volatile uint16_t *)(transport->common + offset);
    aether_io_barrier();
    return value;
}

static void common_write16(struct virtio_transport *transport, size_t offset,
                           uint16_t value) {
    aether_io_barrier();
    *(volatile uint16_t *)(transport->common + offset) = value;
    aether_io_barrier();
}

static uint32_t common_read32(struct virtio_transport *transport,
                              size_t offset) {
    uint32_t value = *(volatile uint32_t *)(transport->common + offset);
    aether_io_barrier();
    return value;
}

static void common_write32(struct virtio_transport *transport, size_t offset,
                           uint32_t value) {
    aether_io_barrier();
    *(volatile uint32_t *)(transport->common + offset) = value;
    aether_io_barrier();
}

static void common_write64(struct virtio_transport *transport, size_t offset,
                           uint64_t value) {
    common_write32(transport, offset, (uint32_t)value);
    common_write32(transport, offset + 4, (uint32_t)(value >> 32));
}

static uint64_t features(struct virtio_transport *transport) {
    common_write32(transport, COMMON_DEVICE_FEATURE_SELECT, 1);
    uint64_t value = (uint64_t)common_read32(transport, COMMON_DEVICE_FEATURE)
                     << 32;
    common_write32(transport, COMMON_DEVICE_FEATURE_SELECT, 0);
    return value | common_read32(transport, COMMON_DEVICE_FEATURE);
}

static void set_features(struct virtio_transport *transport, uint64_t value) {
    common_write32(transport, COMMON_DRIVER_FEATURE_SELECT, 1);
    common_write32(transport, COMMON_DRIVER_FEATURE, (uint32_t)(value >> 32));
    common_write32(transport, COMMON_DRIVER_FEATURE_SELECT, 0);
    common_write32(transport, COMMON_DRIVER_FEATURE, (uint32_t)value);
}

static uint32_t get_status(struct virtio_transport *transport) {
    return common_read8(transport, COMMON_DEVICE_STATUS);
}

static void set_status(struct virtio_transport *transport, uint32_t value) {
    common_write8(transport, COMMON_DEVICE_STATUS, (uint8_t)value);
}

static int setup_queue(struct virtio_transport *transport, uint16_t index,
                       uint16_t size, uint64_t descriptors, uint64_t available,
                       uint64_t used) {
    if (index >= VIRTIO_QUEUE_LIMIT)
        return AETHER_LIMIT;
    common_write16(transport, COMMON_QUEUE_SELECT, index);
    if (common_read16(transport, COMMON_QUEUE_ENABLE) != 0 ||
        common_read16(transport, COMMON_QUEUE_SIZE) < size)
        return AETHER_NOT_SUPPORTED;
    common_write16(transport, COMMON_QUEUE_SIZE, size);
    common_write64(transport, COMMON_QUEUE_DESC, descriptors);
    common_write64(transport, COMMON_QUEUE_DRIVER, available);
    common_write64(transport, COMMON_QUEUE_DEVICE, used);
    uint16_t offset = common_read16(transport, COMMON_QUEUE_NOTIFY_OFF);
    transport->queue_notify[index] =
        (volatile uint16_t *)(transport->notify +
                              (uint32_t)offset *
                                  transport->notify_off_multiplier);
    common_write16(transport, COMMON_QUEUE_ENABLE, 1);
    return AETHER_OK;
}

static void notify(struct virtio_transport *transport, uint16_t index) {
    if (index >= VIRTIO_QUEUE_LIMIT || transport->queue_notify[index] == NULL)
        return;
    aether_io_barrier();
    *transport->queue_notify[index] = index;
    aether_io_barrier();
}

static uint32_t config(struct virtio_transport *transport, uint32_t offset) {
    uint32_t value = *(volatile uint32_t *)(transport->device_config + offset);
    aether_io_barrier();
    return value;
}

static uint32_t generation(struct virtio_transport *transport) {
    return common_read8(transport, COMMON_CONFIG_GENERATION);
}

static uint32_t acknowledge(struct virtio_transport *transport) {
    if (transport->isr == NULL)
        return 0;
    uint32_t pending = *(volatile uint8_t *)transport->isr;
    aether_io_barrier();
    return pending;
}

static const struct virtio_transport_ops pci_ops = {
    .features = features,
    .set_features = set_features,
    .status = get_status,
    .set_status = set_status,
    .queue = setup_queue,
    .notify = notify,
    .config = config,
    .generation = generation,
    .acknowledge = acknowledge,
};

static int host_for(uint16_t segment, struct aether_device_info *out) {
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info candidate;
        int64_t copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                                &candidate, sizeof(candidate));
        if (copied == 0)
            return AETHER_NOT_FOUND;
        if (copied != (int64_t)sizeof(candidate))
            return AETHER_INVALID;
        if (candidate.kind == AETHER_DEVICE_PCI_HOST &&
            candidate.pci_segment == segment) {
            *out = candidate;
            return AETHER_OK;
        }
    }
}

static bool find_region(volatile uint8_t *config, uint8_t wanted,
                        struct pci_region *out) {
    if ((read16(config, PCI_STATUS) & PCI_STATUS_CAPABILITIES) == 0)
        return false;
    uint8_t offset = (uint8_t)(read8(config, PCI_CAPABILITIES) & 0xfcU);
    for (unsigned int steps = 0; offset != 0 && steps < PCI_CAP_LIST_LIMIT;
         ++steps) {
        uint8_t id = read8(config, offset);
        uint8_t next = (uint8_t)(read8(config, offset + 1) & 0xfcU);
        if (id == PCI_CAP_VENDOR && read8(config, offset + 3) == wanted) {
            out->bar = read8(config, offset + 4);
            out->offset = read32(config, offset + 8);
            out->length = read32(config, offset + 12);
            out->multiplier = wanted == PCI_CAP_VIRTIO_NOTIFY
                                  ? read32(config, offset + 16)
                                  : 0;
            out->found = true;
            return true;
        }
        offset = next;
    }
    return false;
}

static int map_bar(struct virtio_transport *transport,
                   aether_handle_t authority,
                   const struct aether_device_info *function, uint8_t bar,
                   uint64_t page, volatile uint8_t **out) {
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info candidate;
        int64_t copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                                &candidate, sizeof(candidate));
        if (copied == 0)
            return AETHER_NOT_FOUND;
        if (copied != (int64_t)sizeof(candidate))
            return AETHER_INVALID;
        if (candidate.kind != AETHER_DEVICE_PCI_BAR ||
            candidate.pci_segment != function->pci_segment ||
            candidate.pci_bus != function->pci_bus ||
            candidate.pci_slot != function->pci_slot ||
            candidate.pci_function != function->pci_function ||
            candidate.pci_bar != bar)
            continue;
        if (transport->window_count == VIRTIO_WINDOW_LIMIT)
            return AETHER_LIMIT;
        int64_t device = aether_device_open(authority, candidate.index);
        if (device < 0)
            return (int)device;
        size_t prefix = (size_t)(candidate.address & (page - 1U));
        if (candidate.size > SIZE_MAX - prefix - (size_t)page) {
            (void)aether_destroy_handle((uint64_t)device);
            return AETHER_INVALID;
        }
        size_t size = (prefix + (size_t)candidate.size + (size_t)page - 1U) &
                      ~((size_t)page - 1U);
        int64_t mapped = aether_map_any(0, (uint64_t)device, 0, size,
                                        AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (mapped < 0) {
            (void)aether_destroy_handle((uint64_t)device);
            return (int)mapped;
        }
        transport->windows[transport->window_count++] =
            (struct virtio_window){.device = (uint64_t)device,
                                   .address = (uintptr_t)mapped,
                                   .size = size};
        if (transport->device == 0)
            transport->device = (uint64_t)device;
        *out = (volatile uint8_t *)((uintptr_t)mapped + prefix);
        return AETHER_OK;
    }
}

int virtio_pci_open(struct virtio_transport *transport,
                    aether_handle_t authority,
                    const struct aether_device_info *info) {
    if (transport == NULL || authority == 0 || info == NULL ||
        info->kind != AETHER_DEVICE_PCI_BAR)
        return AETHER_NOT_SUPPORTED;
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        (int64_t)sizeof(kernel))
        return AETHER_INVALID;
    uint64_t page = kernel.page_size;
    struct aether_device_info host;
    int result = host_for(info->pci_segment, &host);
    if (result != AETHER_OK)
        return result;
    int64_t ecam = aether_device_open(authority, host.index);
    if (ecam < 0)
        return (int)ecam;
    size_t prefix = (size_t)(host.address & (page - 1U));
    uint64_t slot = (uint64_t)(info->pci_bus - host.pci_bus) * PCI_BUS_SIZE +
                    (uint64_t)info->pci_slot * PCI_DEVICE_SIZE +
                    (uint64_t)info->pci_function * PCI_FUNCTION_SIZE;
    size_t size = (prefix + (size_t)PCI_FUNCTION_SIZE + (size_t)page - 1U) &
                  ~((size_t)page - 1U);
    if (slot > host.size || size > host.size - slot) {
        (void)aether_destroy_handle((uint64_t)ecam);
        return AETHER_INVALID;
    }
    int64_t mapped =
        aether_map_any(0, (uint64_t)ecam, slot, size, AETHER_PROT_READ);
    if (mapped < 0) {
        (void)aether_destroy_handle((uint64_t)ecam);
        return (int)mapped;
    }
    volatile uint8_t *config = (volatile uint8_t *)((uintptr_t)mapped + prefix);
    struct pci_region common = {0};
    struct pci_region notify = {0};
    struct pci_region isr = {0};
    struct pci_region device = {0};
    (void)find_region(config, PCI_CAP_VIRTIO_COMMON, &common);
    (void)find_region(config, PCI_CAP_VIRTIO_NOTIFY, &notify);
    (void)find_region(config, PCI_CAP_VIRTIO_ISR, &isr);
    (void)find_region(config, PCI_CAP_VIRTIO_DEVICE, &device);
    if (!common.found || !notify.found) {
        result = AETHER_NOT_SUPPORTED;
        goto release;
    }
    if (common.bar != info->pci_bar) {
        result = AETHER_NOT_SUPPORTED;
        goto release;
    }
    uint16_t subsystem = read16(config, PCI_SUBSYSTEM_DEVICE);
    uint16_t identity = read16(config, PCI_DEVICE);
    uint16_t type;
    if (identity >= PCI_VIRTIO_MODERN_FIRST &&
        identity <= PCI_VIRTIO_MODERN_LAST)
        type = (uint16_t)(identity - PCI_VIRTIO_MODERN_FIRST);
    else if (identity >= PCI_VIRTIO_LEGACY_FIRST &&
             identity <= PCI_VIRTIO_LEGACY_LAST)
        type = subsystem;
    else
        type = 0;
    if (type == 0 || type > VIRTIO_TYPE_LIMIT) {
        result = AETHER_NOT_SUPPORTED;
        goto release;
    }
    const struct pci_region *regions[] = {&common, &notify, &isr, &device};
    uint8_t bars[4];
    size_t bar_count = 0;
    for (size_t index = 0; index < 4; ++index) {
        if (!regions[index]->found)
            continue;
        uint8_t bar = regions[index]->bar;
        bool seen = false;
        for (size_t other = 0; other < bar_count; ++other)
            seen |= bars[other] == bar;
        if (!seen)
            bars[bar_count++] = bar;
    }
    volatile uint8_t *windows[4] = {0};
    for (size_t index = 0; index < bar_count; ++index) {
        result = map_bar(transport, authority, info, bars[index], page,
                         &windows[index]);
        if (result != AETHER_OK)
            goto release;
    }
    for (size_t index = 0; index < bar_count; ++index) {
        if (common.found && common.bar == bars[index])
            transport->common = windows[index] + common.offset;
        if (notify.found && notify.bar == bars[index])
            transport->notify = windows[index] + notify.offset;
        if (isr.found && isr.bar == bars[index])
            transport->isr = windows[index] + isr.offset;
        if (device.found && device.bar == bars[index])
            transport->device_config = windows[index] + device.offset;
    }
    transport->notify_off_multiplier = notify.multiplier;
    transport->ops = &pci_ops;
    transport->device_id = type;
    transport->dma_coherent = (info->flags & AETHER_DEVICE_DMA_COHERENT) != 0;
    /* And where the function is, which is the kernel's word and not this
     * driver's: the address came down with the device record and the four
     * identifiers beside it, so nothing here reads the bus to find out what it
     * is already holding. */
    transport->pci = true;
    transport->pci_segment = info->pci_segment;
    transport->pci_bus = info->pci_bus;
    transport->pci_slot = info->pci_slot;
    transport->pci_function = info->pci_function;
    transport->pci_revision = read8(config, PCI_REVISION);
    transport->pci_vendor = info->pci_vendor;
    transport->pci_device = info->pci_device;
    transport->pci_subsystem_vendor = info->pci_subsystem_vendor;
    transport->pci_subsystem_device = info->pci_subsystem_device;
release:
    (void)aether_unmap(0, (uint64_t)mapped, size);
    (void)aether_destroy_handle((uint64_t)ecam);
    if (result != AETHER_OK) {
        virtio_transport_close(transport);
        return result;
    }
    return AETHER_OK;
}
