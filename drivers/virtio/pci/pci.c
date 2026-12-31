#include <aether/ddi.h>
#include "../transport.h"
#include <aether/format.h>
#include <aether/device.h>
#include <aether/info.h>
#include <aether/io.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

#define PCI_HEADER_SIZE 256U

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
#define PCI_CAP_VIRTIO_SHARED 8U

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
    uint64_t offset;
    uint64_t length;
    uint32_t multiplier;
    bool found;
};

/* Reads from a snapshot of the config header, which is little-endian. */
static uint8_t read8(const uint8_t *config, size_t offset) {
    return offset < PCI_HEADER_SIZE ? config[offset] : 0xffU;
}

static uint16_t read16(const uint8_t *config, size_t offset) {
    return (uint16_t)(read8(config, offset) | read8(config, offset + 1) << 8);
}

static uint32_t read32(const uint8_t *config, size_t offset) {
    return (uint32_t)read16(config, offset) |
           (uint32_t)read16(config, offset + 2) << 16;
}

/* The header comes through the kernel, whatever the host bridge is. */
static int snapshot(aether_handle_t authority, uint32_t index,
                    uint8_t *config) {
    for (uint32_t offset = 0; offset < PCI_HEADER_SIZE; offset += 4) {
        int64_t value = ddi_config(authority, index, offset, 4);
        if (value < 0)
            return (int)value;
        for (uint32_t byte = 0; byte < 4; ++byte)
            config[offset + byte] = (uint8_t)((uint64_t)value >> (byte * 8));
    }
    return AETHER_OK;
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

static uint16_t queue_size(struct virtio_transport *transport, uint16_t index) {
    common_write16(transport, COMMON_QUEUE_SELECT, index);
    return common_read16(transport, COMMON_QUEUE_SIZE);
}

static int setup_queue(struct virtio_transport *transport, uint16_t index,
                       uint16_t size, uint64_t descriptors, uint64_t available,
                       uint64_t used) {
    if ((size_t)index >= transport->queue_notify_count) {
        size_t count = (size_t)index + 1;
        if (count > SIZE_MAX / sizeof(*transport->queue_notify))
            return AETHER_LIMIT;
        volatile uint16_t **grown =
            urealloc(transport->queue_notify, count * sizeof(*grown));
        if (grown == NULL)
            return AETHER_NO_MEMORY;
        memset((void *)(grown + transport->queue_notify_count), 0,
               (count - transport->queue_notify_count) * sizeof(*grown));
        transport->queue_notify = grown;
        transport->queue_notify_count = count;
    }
    common_write16(transport, COMMON_QUEUE_SELECT, index);
    if (common_read16(transport, COMMON_QUEUE_ENABLE) != 0 ||
        common_read16(transport, COMMON_QUEUE_SIZE) < size)
        return AETHER_NOT_SUPPORTED;
    common_write16(transport, COMMON_QUEUE_SIZE, size);
    common_write64(transport, COMMON_QUEUE_DESC, descriptors);
    common_write64(transport, COMMON_QUEUE_DRIVER, available);
    common_write64(transport, COMMON_QUEUE_DEVICE, used);
    uint16_t offset = common_read16(transport, COMMON_QUEUE_NOTIFY_OFF);
    uint64_t at = (uint64_t)offset * transport->notify_off_multiplier;
    if ((at & 1) || at + sizeof(uint16_t) > transport->notify_size)
        return AETHER_INVALID;
    transport->queue_notify[index] =
        (volatile uint16_t *)(transport->notify + at);
    common_write16(transport, COMMON_QUEUE_ENABLE, 1);
    return AETHER_OK;
}

static void notify(struct virtio_transport *transport, uint16_t index) {
    if ((size_t)index >= transport->queue_notify_count ||
        transport->queue_notify[index] == NULL)
        return;
    aether_io_barrier();
    *transport->queue_notify[index] = index;
    aether_io_barrier();
}

static void set_config(struct virtio_transport *transport, uint32_t offset,
                       uint32_t value) {
    if ((offset & 3U) || (uint64_t)offset + 4 > transport->config_size)
        return;
    *(volatile uint32_t *)(transport->device_config + offset) = value;
    aether_io_barrier();
}

static uint32_t config(struct virtio_transport *transport, uint32_t offset) {
    if ((offset & 3U) || (uint64_t)offset + 4 > transport->config_size)
        return 0;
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
    .queue_size = queue_size,
    .queue = setup_queue,
    .notify = notify,
    .config = config,
    .set_config = set_config,
    .generation = generation,
    .acknowledge = acknowledge,
};

static bool find_region(const uint8_t *config, uint8_t wanted,
                        uint8_t region_id, struct pci_region *out) {
    if ((read16(config, PCI_STATUS) & PCI_STATUS_CAPABILITIES) == 0)
        return false;
    uint8_t offset = (uint8_t)(read8(config, PCI_CAPABILITIES) & 0xfcU);
    bool visited[PCI_HEADER_SIZE / sizeof(uint32_t)] = {0};
    while (offset && !visited[offset / sizeof(uint32_t)]) {
        visited[offset / sizeof(uint32_t)] = true;
        uint8_t id = read8(config, offset);
        uint8_t next = (uint8_t)(read8(config, offset + 1) & 0xfcU);
        if (id == PCI_CAP_VENDOR && read8(config, offset + 3) == wanted &&
            (wanted != PCI_CAP_VIRTIO_SHARED ||
             read8(config, offset + 5) == region_id)) {
            uint8_t length = read8(config, offset + 2);
            if (length < (wanted == PCI_CAP_VIRTIO_NOTIFY ? 20 : 16) ||
                (size_t)offset + length > PCI_HEADER_SIZE)
                return false;
            out->bar = read8(config, offset + 4);
            out->offset = read32(config, offset + 8);
            out->length = read32(config, offset + 12);
            out->multiplier = wanted == PCI_CAP_VIRTIO_NOTIFY
                                  ? read32(config, offset + 16)
                                  : 0;
            if (wanted == PCI_CAP_VIRTIO_SHARED) {
                if (length < 24)
                    return false;
                out->offset |= (uint64_t)read32(config, offset + 16) << 32;
                out->length |= (uint64_t)read32(config, offset + 20) << 32;
            }
            out->found = true;
            return true;
        }
        offset = next;
    }
    return false;
}

int virtio_pci_shared_region(aether_handle_t authority,
                             const struct aether_device_info *function,
                             uint8_t id, struct virtio_shared_region *out) {
    if (!function || function->kind != AETHER_DEVICE_PCI_BAR || !out)
        return AETHER_INVALID;
    uint8_t config[PCI_HEADER_SIZE];
    int status = snapshot(authority, function->index, config);
    if (status)
        return status;
    struct pci_region r;
    if (!find_region(config, PCI_CAP_VIRTIO_SHARED, id, &r))
        return AETHER_NOT_FOUND;
    struct aether_device_info bar;
    status = ddi_find_bar(function, r.bar, &bar);
    if (status)
        return status;
    if (!r.length || r.offset > bar.size || r.length > bar.size - r.offset ||
        ((r.offset | r.length | bar.address) & (AETHER_PAGE_SIZE - 1)))
        return AETHER_INVALID;
    int64_t handle = ddi_open(authority, bar.index);
    if (handle < 0)
        return (int)handle;
    *out = (struct virtio_shared_region){(aether_handle_t)handle, r.offset,
                                         r.length};
    return AETHER_OK;
}

int virtio_pci_open(struct virtio_transport *transport,
                    aether_handle_t authority,
                    const struct aether_device_info *info) {
    if (transport == NULL || authority == 0 || info == NULL ||
        info->kind != AETHER_DEVICE_PCI_BAR)
        return AETHER_NOT_SUPPORTED;
    *transport = (struct virtio_transport){0};
    uint8_t config[PCI_HEADER_SIZE];
    int result = snapshot(authority, info->index, config);
    if (result != AETHER_OK)
        return result;
    struct pci_region common = {0};
    struct pci_region notify = {0};
    struct pci_region isr = {0};
    struct pci_region device = {0};
    (void)find_region(config, PCI_CAP_VIRTIO_COMMON, 0, &common);
    (void)find_region(config, PCI_CAP_VIRTIO_NOTIFY, 0, &notify);
    (void)find_region(config, PCI_CAP_VIRTIO_ISR, 0, &isr);
    (void)find_region(config, PCI_CAP_VIRTIO_DEVICE, 0, &device);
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
    volatile uint8_t **registers[] = {&transport->common, &transport->notify,
                                      &transport->isr,
                                      &transport->device_config};
    size_t count = sizeof(regions) / sizeof(*regions);
    size_t slot[sizeof(regions) / sizeof(*regions)];
    /* One mapping per distinct BAR, shared by all of its capabilities. */
    for (size_t i = 0; i < count; ++i) {
        if (!regions[i]->found)
            continue;
        size_t j = 0;
        while (j < i &&
               (!regions[j]->found || regions[j]->bar != regions[i]->bar))
            ++j;
        slot[i] = j == i ? transport->window_count++ : slot[j];
    }
    transport->windows =
        ucalloc(transport->window_count, sizeof(*transport->windows));
    if (!transport->windows) {
        transport->window_count = 0;
        return AETHER_NO_MEMORY;
    }
    for (size_t i = 0; i < count; ++i) {
        const struct pci_region *r = regions[i];
        if (!r->found)
            continue;
        struct ddi_mapping *window = &transport->windows[slot[i]];
        if (!window->device) {
            result = ddi_map_bar(authority, info, r->bar,
                                 AETHER_PROT_READ | AETHER_PROT_WRITE, window);
            if (result)
                goto release;
        }
        if (!r->length || r->offset > window->size ||
            r->length > window->size - r->offset ||
            (r == &common &&
             (r->length < COMMON_QUEUE_DEVICE + 8 || (r->offset & 3))) ||
            (r == &notify && (r->length < 2 || (r->offset & 1))) ||
            (r == &device && (r->offset & 3))) {
            result = AETHER_INVALID;
            goto release;
        }
        *registers[i] = (volatile uint8_t *)(window->registers + r->offset);
    }
    transport->device = transport->windows[slot[0]].device;
    transport->notify_size = (uint32_t)notify.length;
    transport->config_size = (uint32_t)device.length;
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
    if (result != AETHER_OK) {
        virtio_transport_close(transport);
        return result;
    }
    return AETHER_OK;
}
