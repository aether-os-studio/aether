#include <arch/device.h>
#include <arch/io.h>
#include <arch/platform.h>
#include <aether/device.h>
#include <aether/types.h>
#include <kernel/device.h>
#include <kernel/log.h>
#include <kernel/pci.h>

#include <arch/cpu.h>
#include <arch/mmu.h>
#include <kernel/heap.h>
#include <kernel/ipc.h>

/* ISA edge interrupts use a vector per source. Redirection entries are
 * identified by the firmware's GSI, not the index of an APIC in the MADT. */
#define ISA_VECTOR_BASE 0x50U
#define ISA_LINES 16U
#define IOAPIC_TABLE 0x10U
#define IOAPIC_MASK (1U << 16)
struct isa_route {
    struct isa_route *next;
    volatile uint32_t *registers;
    uint32_t selector, source, flags;
    struct channel *channel;
    uint64_t cookie;
};

static struct isa_route *routes;
static struct spinlock route_lock;

static void discover_line(const struct boot_info *boot, uint32_t source) {
    uint32_t gsi = source, flags = 0;
    for (size_t i = 0; i < boot->irq_override_count; ++i) {
        const struct boot_irq_override *over = &boot->irq_overrides[i];
        if (over->source == source) {
            gsi = over->global_system_interrupt;
            /* Level interrupts require a device-specific acknowledgement. */
            if ((over->flags & 12U) == 12U)
                return;
            if ((over->flags & 3U) == 3U)
                flags |= 1U << 13;
        }
    }
    for (size_t i = 0; i < boot->device_count; ++i) {
        const struct boot_device *d = &boot->devices[i];
        if (d->kind != BOOT_DEVICE_INTERRUPT_CONTROLLER || !d->resource_count ||
            d->resources[0].type != BOOT_RESOURCE_MMIO ||
            d->resources[0].size != 0x20 || gsi < d->identifier ||
            !arch_mmu_map_device(d->resources[0].base, d->resources[0].size))
            continue;
        volatile uint32_t *regs = phys_to_virt(d->resources[0].base);
        regs[0] = 1;
        uint32_t last = (regs[4] >> 16) & 255U;
        if (gsi - d->identifier > last)
            continue;
        struct isa_route *route = heap_alloc(sizeof(*route));
        if (!route)
            return;
        *route = (struct isa_route){
            .registers = regs,
            .source = source,
            .selector = IOAPIC_TABLE + 2U * (gsi - (uint32_t)d->identifier),
            .flags = flags,
            .next = routes};
        routes = route;
        return;
    }
}

static int route_isa(uint32_t source, struct channel *channel,
                     uint64_t cookie) {
    struct isa_route *route = routes;
    while (route && route->source != source)
        route = route->next;
    if (!route || source >= ISA_LINES || arch_cpu_id() > 255)
        return AETHER_NOT_SUPPORTED;
    if (channel && !resource_capability_get(channel_resource(channel)))
        return AETHER_CLOSED;
    uint64_t state = spin_lock_irqsave(&route_lock);
    volatile uint32_t *regs = route->registers;
    regs[0] = route->selector;
    regs[4] = IOAPIC_MASK;
    struct channel *old = route->channel;
    route->channel = channel;
    route->cookie = cookie;
    if (channel) {
        regs[0] = route->selector + 1;
        regs[4] = (uint32_t)arch_cpu_id() << 24;
        regs[0] = route->selector;
        regs[4] = route->flags | (ISA_VECTOR_BASE + source);
    }
    spin_unlock_irqrestore(&route_lock, state);
    if (old)
        resource_capability_put(channel_resource(old));
    return AETHER_OK;
}

bool x86_device_interrupt(uint32_t vector) {
    uint32_t source = vector - ISA_VECTOR_BASE;
    if (source >= ISA_LINES)
        return false;
    for (struct isa_route *r = routes; r; r = r->next) {
        if (r->source != source)
            continue;
        uint64_t state = spin_lock_irqsave(&route_lock);
        struct channel *channel = r->channel;
        uint64_t cookie = r->cookie;
        bool retained = channel && resource_get(channel_resource(channel));
        spin_unlock_irqrestore(&route_lock, state);
        /* Edges coalesce when the queue is full. Drivers drain the hardware
         * before sleeping and maintain a timeout for missed edges. */
        if (retained) {
            (void)channel_send_kernel(channel, cookie, 0, 0);
            resource_put(channel_resource(channel));
        }
        return true;
    }
    return false;
}

static const struct device_ops isa_ops = {.route = route_isa};

int arch_device_discover(const struct boot_info *boot) {
    if (boot == NULL)
        return AETHER_INVALID;
    struct device_dma_domain *domain = NULL;
    /* The PS/2 controller, which nothing above this line will ever report. */
    if (io_read8(0x64) != 0xffU) {
        const struct device_descriptor ps2 = {
            /* 0x60 is the data port both devices share and 0x64 is the command
               and status port, so the range is the controller's and not the
               keyboard's -- a driver holding only 0x60 could not tell a
               keyboard's byte from a mouse's, and telling them apart is the
               first thing it has to do. */
            .info = {.address = 0x60,
                     .size = 5,
                     .kind = AETHER_DEVICE_PS2,
                     .resource = AETHER_DEVICE_RESOURCE_IOPORT,
                     .interrupt_count = 2},
            .flags = DEVICE_EXCLUSIVE,
            .interrupts = {1, 12},
            .ops = &isa_ops};
        for (uint32_t i = 0; i < ps2.info.interrupt_count; ++i)
            discover_line(boot, ps2.interrupts[i]);
        int result = device_register(&ps2);
        if (result != AETHER_OK)
            return result;
    }
    for (size_t index = 0; index < boot->device_count; ++index) {
        const struct boot_device *device = &boot->devices[index];
        if (device->kind == BOOT_DEVICE_SERIAL) {
            if (device->resource_count != 1 ||
                device->resources[0].type != BOOT_RESOURCE_IOPORT ||
                device->resources[0].size < 8 ||
                !range_valid(device->resources[0].base,
                             device->resources[0].size, UINT64_C(65536)))
                return AETHER_INVALID;
            const struct device_descriptor descriptor = {
                .info = {.address = device->resources[0].base,
                         .size = device->resources[0].size,
                         .kind = AETHER_DEVICE_NS16550,
                         .resource = AETHER_DEVICE_RESOURCE_IOPORT},
                .flags = DEVICE_EXCLUSIVE};
            int result = device_register(&descriptor);
            if (result != AETHER_OK)
                return result;
            continue;
        }
        if (device->kind != BOOT_DEVICE_PCI_HOST)
            continue;
        int result = pci_host_register(boot, device, &domain);
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}
