#include "bus.h"
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

/* Retain the previous MMIO handle until the next acquisition. Releasing
 * the final handle can asynchronously reset a shared DMA domain while
 * enumeration is in progress. Empty transports return NOT_FOUND. */
static int virtio_mmio_id(const struct aether_device_info *info,
                          aether_handle_t *held, uint32_t *id) {
    size_t offset = (size_t)(info->address & (AETHER_PAGE_SIZE - 1));
    if (info->size < 12 || offset > AETHER_PAGE_SIZE - 12 || (offset & 3))
        return AETHER_INVALID;
    int64_t resource = aether_device_open(platform.boot->devices, info->index);
    if (resource == AETHER_NOT_FOUND)
        return AETHER_OK;
    if (resource < 0)
        return (int)resource;
    if (*held)
        (void)aether_destroy_handle(*held);
    *held = (aether_handle_t)resource;
    int64_t mapping =
        aether_map_any(0, *held, 0, AETHER_PAGE_SIZE, AETHER_PROT_READ);
    if (mapping < 0)
        return (int)mapping;
    const volatile uint32_t *regs = (void *)((uintptr_t)mapping + offset);
    if (regs[0] == UINT32_C(0x74726976) && regs[1] == 2)
        *id = regs[2];
    return aether_unmap(0, (uint64_t)mapping, AETHER_PAGE_SIZE);
}

static int identify(struct node *node, aether_handle_t *held) {
    struct aether_device_info *d = &node->info;
    const char *type = NULL;
    uint32_t virtio = 0;
    switch (d->kind) {
    case AETHER_DEVICE_FRAMEBUFFER:
        type = "platform:fb";
        break;
    case AETHER_DEVICE_PS2:
        type = "platform:ps2";
        break;
    case AETHER_DEVICE_PL011:
    case AETHER_DEVICE_NS16550:
        type = "platform:serial";
        break;
    case AETHER_DEVICE_VIRTIO_MMIO: {
        int status = virtio_mmio_id(d, held, &virtio);
        if (status)
            return status;
        break;
    }
    case AETHER_DEVICE_PCI_BRIDGE: {
        int64_t numbers =
            aether_device_config(platform.boot->devices, d->index, 0x18, 4);
        if (numbers >= 0)
            node->secondary = ((uint32_t)numbers >> 8) & 255U;
        break;
    }
    case AETHER_DEVICE_PCI_BAR: {
        int64_t revision =
            aether_device_config(platform.boot->devices, d->index, 8, 4);
        if (revision < 0)
            break;
        usnprintf(node->slot, sizeof(node->slot), "%04x:%02x:%02x.%x",
                  d->pci_segment, d->pci_bus, d->pci_slot, d->pci_function);
        usnprintf(node->alias, sizeof(node->alias),
                  "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X", d->pci_vendor,
                  d->pci_device, d->pci_subsystem_vendor,
                  d->pci_subsystem_device, (uint32_t)revision >> 24,
                  ((uint32_t)revision >> 16) & 255U,
                  ((uint32_t)revision >> 8) & 255U);
        if (d->pci_vendor == 0x1af4 && d->pci_device >= 0x1000 &&
            d->pci_device <= 0x107f)
            virtio = d->pci_device >= 0x1040 ? (uint32_t)d->pci_device - 0x1040U
                                             : d->pci_subsystem_device;
        break;
    }
    }
    if (type)
        usnprintf(node->type, sizeof(node->type), "%s", type);
    else if (virtio)
        usnprintf(node->type, sizeof(node->type), "virtio:%u", virtio);
    return AETHER_OK;
}

static struct node *parent_of(struct node *node) {
    const struct aether_device_info *d = &node->info;
    if (d->kind != AETHER_DEVICE_PCI_BAR &&
        d->kind != AETHER_DEVICE_PCI_BRIDGE &&
        d->kind != AETHER_DEVICE_PCI_FUNCTION)
        return NULL;
    struct node *bridge = NULL;
    for (struct node *other = platform.nodes; other; other = other->next) {
        const struct aether_device_info *candidate = &other->info;
        if (candidate->pci_segment != d->pci_segment)
            continue;
        if (candidate->kind == AETHER_DEVICE_PCI_FUNCTION &&
            d->kind == AETHER_DEVICE_PCI_BAR &&
            candidate->pci_bus == d->pci_bus &&
            candidate->pci_slot == d->pci_slot &&
            candidate->pci_function == d->pci_function)
            return other;
        if (candidate->kind == AETHER_DEVICE_PCI_BRIDGE &&
            other->secondary == d->pci_bus && candidate->pci_bus < d->pci_bus)
            bridge = other;
    }
    return bridge;
}

int enumerate_platform(void) {
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        sizeof(kernel))
        return AETHER_INVALID;
    platform.dtb = kernel.firmware_source == AETHER_FIRMWARE_DTB;
    struct node **tail = &platform.nodes;
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info info;
        int64_t bytes = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                               &info, sizeof(info));
        if (!bytes)
            break;
        if (bytes != sizeof(info))
            return bytes < 0 ? (int)bytes : AETHER_INVALID;
        struct node *node = ucalloc(1, sizeof(*node));
        if (!node)
            return AETHER_NO_MEMORY;
        node->info = info;
        *tail = node;
        tail = &node->next;
    }
    aether_handle_t held = 0;
    int result = AETHER_OK;
    for (struct node *node = platform.nodes; node && !result; node = node->next)
        result = identify(node, &held);
    if (held)
        (void)aether_destroy_handle(held);
    if (result)
        return result;
    for (struct node *node = platform.nodes; node; node = node->next)
        node->parent = parent_of(node);
    return AETHER_OK;
}
