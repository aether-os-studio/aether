/* Broadcom STB PCIe root complex as found on the BCM2711 (Raspberry Pi 4/400)
 */

#include <arch/aarch64.h>
#include <arch/mmu.h>
#include <arch/platform.h>
#include <aether/device.h>
#include <aether/types.h>
#include <kernel/device.h>
#include <kernel/log.h>
#include <kernel/page.h>
#include <kernel/pci.h>
#include <kernel/spinlock.h>

#define RC_VENDOR_SPECIFIC_REG1 0x0188
#define RC_ENDIAN_MODE_BAR2 0xcU
#define RC_PRIV1_ID_VAL3 0x043c
#define RC_CLASS_CODE 0xffffffU
#define RC_EXPRESS_CAP 0x00ac
#define EXPRESS_LINK_CAPABILITY 0x0c
#define EXPRESS_LINK_STATUS 0x12
#define EXPRESS_LINK_CONTROL2 0x30
#define RC_MDIO_ADDR 0x1100
#define RC_MDIO_WRITE_DATA 0x1104
#define RC_MDIO_READ_DATA 0x1108
#define MISC_CTRL 0x4008
#define MISC_CTRL_RCB_64B 0x80U
#define MISC_CTRL_RCB_MPS 0x400U
#define MISC_CTRL_SCB_ACCESS 0x1000U
#define MISC_CTRL_READ_UR 0x2000U
#define MISC_CTRL_BURST 0x300000U
#define MISC_CTRL_SCB0_SIZE 0xf8000000U
#define MISC_CTRL_SCB0_SHIFT 27
#define MEM_WINDOW_LOW(w) (0x400c + (w) * 8)
#define MEM_WINDOW_HIGH(w) (0x4010 + (w) * 8)
#define RC_BAR1_CONFIG_LOW 0x402c
#define RC_BAR2_CONFIG_LOW 0x4034
#define RC_BAR2_CONFIG_HIGH 0x4038
#define RC_BAR3_CONFIG_LOW 0x403c
#define RC_BAR_SIZE 0x1fU
#define MISC_STATUS 0x4068
#define STATUS_PORT 0x80U
#define STATUS_DL_ACTIVE 0x20U
#define STATUS_PHY_LINK_UP 0x10U
#define MISC_REVISION 0x406c
#define MEM_WINDOW_BASE_LIMIT(w) (0x4070 + (w) * 4)
#define MEM_WINDOW_BASE_HIGH(w) (0x4080 + (w) * 8)
#define MEM_WINDOW_LIMIT_HIGH(w) (0x4084 + (w) * 8)
#define HARD_DEBUG 0x4204
#define HARD_DEBUG_CLKREQ 0x2U
#define HARD_DEBUG_SERDES_IDDQ 0x08000000U
#define MSI_INTR2_CLEAR 0x4508
#define MSI_INTR2_MASK_SET 0x4510
#define EXT_CFG_DATA 0x8000
#define EXT_CFG_INDEX 0x9000
#define RGR1_SW_INIT_1 0x9210
#define SW_INIT_PERST 0x1U
#define SW_INIT_BRIDGE 0x2U
#define BRCMSTB_REGISTERS_SIZE 0x9310U
#define BRCMSTB_OUTBOUND_LIMIT 4

#define MDIO_READ 1U
#define MDIO_WRITE 0U
#define MDIO_DONE 0x80000000U
#define MDIO_DATA 0x7fffffffU
#define SSC_REGS_ADDR 0x1100U
#define SSC_SET_ADDR 0x1fU
#define SSC_CONTROL 0x2U
#define SSC_OVERRIDE 0xc000U
#define SSC_STATUS 0x1U
#define SSC_STATUS_ON 0x400U
#define SSC_STATUS_LOCKED 0x800U

/* VideoCore property mailbox, used to have the VL805 USB firmware loaded. */
#define MAILBOX_READ 0x00
#define MAILBOX_READ_STATUS 0x18
#define MAILBOX_WRITE 0x20
#define MAILBOX_WRITE_STATUS 0x38
#define MAILBOX_FULL 0x80000000U
#define MAILBOX_EMPTY 0x40000000U
#define MAILBOX_PROPERTY 8U
#define MAILBOX_SUCCESS 0x80000000U
#define FIRMWARE_NOTIFY_XHCI_RESET 0x00030058U
/* VideoCore sees the low gigabyte of RAM through this alias. */
#define VIDEOCORE_ALIAS UINT64_C(0xc0000000)
#define VIDEOCORE_REACH UINT64_C(0x40000000)
#define VL805_IDENTITY 0x34831106U

struct brcmstb {
    uintptr_t base;
    uintptr_t mailbox;
    struct spinlock lock;
    uint8_t root_bus;
    /* The inbound window: memory at `cpu` is `pci` on the bus. */
    uint64_t dma_cpu;
    uint64_t dma_pci;
    uint64_t dma_size;
};

static struct brcmstb hosts[PCI_HOST_LIMIT];
static size_t host_count;

static uint32_t reg_read(const struct brcmstb *host, uint32_t offset) {
    uint32_t value = *(volatile uint32_t *)(host->base + offset);
    arch_barrier();
    return value;
}

static void reg_write(const struct brcmstb *host, uint32_t offset,
                      uint32_t value) {
    arch_barrier();
    *(volatile uint32_t *)(host->base + offset) = value;
    arch_barrier();
}

static void reg_update(const struct brcmstb *host, uint32_t offset,
                       uint32_t clear, uint32_t set) {
    reg_write(host, offset, (reg_read(host, offset) & ~clear) | set);
}

static void delay_us(uint64_t microseconds) {
    uint64_t start = arch_time_ns();
    while (arch_time_ns() - start < microseconds * 1000)
        arch_relax();
}

static bool link_up(const struct brcmstb *host) {
    uint32_t status = reg_read(host, MISC_STATUS);
    return (status & (STATUS_DL_ACTIVE | STATUS_PHY_LINK_UP)) ==
           (STATUS_DL_ACTIVE | STATUS_PHY_LINK_UP);
}

/* The root port is the registers themselves; anything below goes through an
 * index register and a 4 KiB data window, so accesses are serialised. */
static volatile uint8_t *config_address(struct brcmstb *host, uint8_t bus,
                                        uint8_t slot, uint8_t function,
                                        uint16_t offset) {
    if (bus == host->root_bus)
        return slot == 0 && function == 0
                   ? (volatile uint8_t *)(host->base + offset)
                   : NULL;
    /* Without a link an access aborts instead of failing. */
    if (!link_up(host))
        return NULL;
    reg_write(host, EXT_CFG_INDEX,
              (uint32_t)bus << 20 | (uint32_t)slot << 15 |
                  (uint32_t)function << 12);
    return (volatile uint8_t *)(host->base + EXT_CFG_DATA + offset);
}

static bool brcmstb_read(struct pci_controller *controller, uint8_t bus,
                         uint8_t slot, uint8_t function, uint16_t offset,
                         uint8_t width, uint32_t *value) {
    struct brcmstb *host = controller->context;
    uint64_t flags = spin_lock_irqsave(&host->lock);
    volatile uint8_t *at = config_address(host, bus, slot, function, offset);
    bool found = at != NULL;
    if (found) {
        if (width == 1)
            *value = *at;
        else if (width == 2)
            *value = *(volatile uint16_t *)at;
        else
            *value = *(volatile uint32_t *)at;
        arch_barrier();
    }
    spin_unlock_irqrestore(&host->lock, flags);
    return found;
}

static bool brcmstb_write(struct pci_controller *controller, uint8_t bus,
                          uint8_t slot, uint8_t function, uint16_t offset,
                          uint8_t width, uint32_t value) {
    struct brcmstb *host = controller->context;
    uint64_t flags = spin_lock_irqsave(&host->lock);
    volatile uint8_t *at = config_address(host, bus, slot, function, offset);
    if (at != NULL) {
        arch_barrier();
        if (width == 1)
            *at = (uint8_t)value;
        else if (width == 2)
            *(volatile uint16_t *)at = (uint16_t)value;
        else
            *(volatile uint32_t *)at = value;
        arch_barrier();
    }
    spin_unlock_irqrestore(&host->lock, flags);
    return at != NULL;
}

/* One property-channel call; the buffer must be in the low gigabyte. */
static bool firmware_property(struct brcmstb *host, uint32_t tag,
                              uint32_t *value) {
    if (host->mailbox == 0)
        return false;
    uint32_t *buffer = page_alloc_below(0, VIDEOCORE_REACH);
    if (buffer == NULL)
        return false;
    buffer[0] = 7 * sizeof(uint32_t);
    buffer[1] = 0;
    buffer[2] = tag;
    buffer[3] = sizeof(uint32_t);
    buffer[4] = 0;
    buffer[5] = *value;
    buffer[6] = 0;
    aarch64_cache_clean(buffer, 7 * sizeof(uint32_t));
    volatile uint32_t *mailbox = (volatile uint32_t *)host->mailbox;
    uint32_t message =
        (uint32_t)(virt_to_phys(buffer) | VIDEOCORE_ALIAS) | MAILBOX_PROPERTY;
    bool answered = false;
    uint64_t start = arch_time_ns();
    while ((mailbox[MAILBOX_WRITE_STATUS / 4] & MAILBOX_FULL) != 0 &&
           arch_time_ns() - start < UINT64_C(100000000))
        arch_relax();
    mailbox[MAILBOX_WRITE / 4] = message;
    arch_barrier();
    while (arch_time_ns() - start < UINT64_C(1000000000)) {
        if ((mailbox[MAILBOX_READ_STATUS / 4] & MAILBOX_EMPTY) != 0) {
            arch_relax();
            continue;
        }
        if (mailbox[MAILBOX_READ / 4] == message) {
            answered = true;
            break;
        }
    }
    aarch64_cache_clean_invalidate(buffer, 7 * sizeof(uint32_t));
    bool success = answered && buffer[1] == MAILBOX_SUCCESS &&
                   (buffer[4] & MAILBOX_SUCCESS) != 0;
    if (success)
        *value = buffer[5];
    (void)page_free(buffer);
    return success;
}

/* After a PCIe reset the VL805 has no firmware until VideoCore loads it, from
 * the EEPROM or its own copy (Linux: reset-raspberrypi). */
static void brcmstb_found(struct pci_controller *controller, uint8_t bus,
                          uint8_t slot, uint8_t function, uint32_t identity) {
    if (identity != VL805_IDENTITY)
        return;
    uint32_t address =
        (uint32_t)bus << 20 | (uint32_t)slot << 15 | (uint32_t)function << 12;
    if (!firmware_property(controller->context, FIRMWARE_NOTIFY_XHCI_RESET,
                           &address))
        log_printf(LOG_WARN, "pcie-brcmstb: VL805 firmware load failed");
    delay_us(1000);
}

static const struct pci_controller_ops brcmstb_ops = {
    .read = brcmstb_read, .write = brcmstb_write, .found = brcmstb_found};

/* Inbound DMA goes through RC_BAR2 and is not coherent with the caches. */
static int dma_map(void *context, uint64_t physical, size_t size,
                   uint64_t *address) {
    const struct brcmstb *host = context;
    if (physical < host->dma_cpu ||
        !range_valid(physical - host->dma_cpu, size, host->dma_size))
        return AETHER_INVALID;
    *address = host->dma_pci + (physical - host->dma_cpu);
    return AETHER_OK;
}

static void dma_unmap(void *context, uint64_t address, size_t size) {
    (void)context;
    (void)address;
    (void)size;
}

static void dma_sync(void *context, void *address, size_t length,
                     uint32_t direction) {
    (void)context;
    if (direction == AETHER_DMA_TO_DEVICE)
        aarch64_cache_clean(address, length);
    else
        aarch64_cache_clean_invalidate(address, length);
}

static const struct device_dma_ops brcmstb_dma_ops = {
    .coherent = false, .map = dma_map, .unmap = dma_unmap, .sync = dma_sync};

static bool mdio_read(const struct brcmstb *host, uint32_t reg,
                      uint32_t *value) {
    reg_write(host, RC_MDIO_ADDR, MDIO_READ << 20 | reg);
    (void)reg_read(host, RC_MDIO_ADDR);
    for (int tries = 0; tries < 10; ++tries) {
        uint32_t data = reg_read(host, RC_MDIO_READ_DATA);
        if ((data & MDIO_DONE) != 0) {
            *value = data & MDIO_DATA;
            return true;
        }
        delay_us(10);
    }
    return false;
}

static bool mdio_write(const struct brcmstb *host, uint32_t reg,
                       uint32_t value) {
    reg_write(host, RC_MDIO_ADDR, MDIO_WRITE << 20 | reg);
    (void)reg_read(host, RC_MDIO_ADDR);
    reg_write(host, RC_MDIO_WRITE_DATA, MDIO_DONE | value);
    for (int tries = 0; tries < 10; ++tries) {
        if ((reg_read(host, RC_MDIO_WRITE_DATA) & MDIO_DONE) == 0)
            return true;
        delay_us(10);
    }
    return false;
}

/* Spread-spectrum clocking, through the SerDes registers on MDIO port 0. */
static bool enable_ssc(const struct brcmstb *host) {
    uint32_t value;
    if (!mdio_write(host, SSC_SET_ADDR, SSC_REGS_ADDR) ||
        !mdio_read(host, SSC_CONTROL, &value) ||
        !mdio_write(host, SSC_CONTROL, value | SSC_OVERRIDE))
        return false;
    delay_us(2000);
    return mdio_read(host, SSC_STATUS, &value) &&
           (value & (SSC_STATUS_ON | SSC_STATUS_LOCKED)) ==
               (SSC_STATUS_ON | SSC_STATUS_LOCKED);
}

static void limit_speed(const struct brcmstb *host, uint8_t generation) {
    reg_update(host, RC_EXPRESS_CAP + EXPRESS_LINK_CAPABILITY, 0xfU,
               generation);
    uint32_t control = reg_read(host, RC_EXPRESS_CAP + EXPRESS_LINK_CONTROL2);
    reg_write(host, RC_EXPRESS_CAP + EXPRESS_LINK_CONTROL2,
              (control & ~0xfU) | generation);
}

/* RC_BAR2 sizes are encoded: 4-32 KiB as 0x1c.., 64 KiB-32 GiB as 1... */
static uint32_t inbound_size(uint64_t size) {
    unsigned int log = 63 - (unsigned int)__builtin_clzll(size);
    if (log >= 12 && log <= 15)
        return log - 12 + 0x1c;
    if (log >= 16 && log <= 35)
        return log - 15;
    return 0;
}

static void outbound_window(const struct brcmstb *host, unsigned int index,
                            const struct boot_pci_window *window) {
    reg_write(host, MEM_WINDOW_LOW(index), (uint32_t)window->pci);
    reg_write(host, MEM_WINDOW_HIGH(index), (uint32_t)(window->pci >> 32));
    uint64_t base_mb = window->cpu >> 20;
    uint64_t limit_mb = (window->cpu + window->size - 1) >> 20;
    reg_update(host, MEM_WINDOW_BASE_LIMIT(index), 0xfff0fff0U,
               (uint32_t)(base_mb & 0xfffU) << 4 | (uint32_t)(limit_mb & 0xfffU)
                                                       << 20);
    reg_update(host, MEM_WINDOW_BASE_HIGH(index), 0xffU,
               (uint32_t)(base_mb >> 12) & 0xffU);
    reg_update(host, MEM_WINDOW_LIMIT_HIGH(index), 0xffU,
               (uint32_t)(limit_mb >> 12) & 0xffU);
}

/* Reset the bridge, set the windows, release PERST# and train the link. */
static int bring_up(struct brcmstb *host, const struct boot_device *device,
                    uint64_t inbound_offset, uint64_t inbound_size_bytes) {
    reg_update(host, RGR1_SW_INIT_1, 0, SW_INIT_BRIDGE | SW_INIT_PERST);
    delay_us(200);
    reg_update(host, RGR1_SW_INIT_1, SW_INIT_BRIDGE, 0);
    reg_update(host, HARD_DEBUG, HARD_DEBUG_SERDES_IDDQ, 0);
    delay_us(200);
    /* 128-byte SCB bursts on the 2711, unsupported requests read as ones. */
    reg_update(host, MISC_CTRL, MISC_CTRL_BURST,
               MISC_CTRL_SCB_ACCESS | MISC_CTRL_READ_UR | MISC_CTRL_RCB_MPS |
                   MISC_CTRL_RCB_64B);
    reg_write(host, RC_BAR2_CONFIG_LOW,
              ((uint32_t)inbound_offset & ~RC_BAR_SIZE) |
                  inbound_size(inbound_size_bytes));
    reg_write(host, RC_BAR2_CONFIG_HIGH, (uint32_t)(inbound_offset >> 32));
    unsigned int scb = 63 - (unsigned int)__builtin_clzll(inbound_size_bytes);
    reg_update(host, MISC_CTRL, MISC_CTRL_SCB0_SIZE,
               (uint32_t)(scb - 15) << MISC_CTRL_SCB0_SHIFT);
    /* No PCIe-to-GISB or second SCB window, and no MSIs handled yet. */
    reg_update(host, RC_BAR1_CONFIG_LOW, RC_BAR_SIZE, 0);
    reg_update(host, RC_BAR3_CONFIG_LOW, RC_BAR_SIZE, 0);
    reg_write(host, MSI_INTR2_MASK_SET, UINT32_MAX);
    reg_write(host, MSI_INTR2_CLEAR, UINT32_MAX);
    /* Enumerate as a PCI-to-PCI bridge rather than an endpoint. */
    reg_update(host, RC_PRIV1_ID_VAL3, RC_CLASS_CODE, 0x060400U);
    unsigned int windows = 0;
    for (size_t index = 0; index < device->pci_outbound_count; ++index) {
        const struct boot_pci_window *window = &device->pci_outbound[index];
        if ((window->flags & BOOT_PCI_WINDOW_SPACE) <
                BOOT_PCI_WINDOW_MEMORY32 ||
            windows == BRCMSTB_OUTBOUND_LIMIT)
            continue;
        outbound_window(host, windows++, window);
    }
    reg_update(host, RC_VENDOR_SPECIFIC_REG1, RC_ENDIAN_MODE_BAR2, 0);
    if (device->pci_max_speed != 0)
        limit_speed(host, device->pci_max_speed);
    reg_update(host, RGR1_SW_INIT_1, SW_INIT_PERST, 0);
    /* PCIe CEM: 100 ms after PERST# before the link may be expected. */
    delay_us(100000);
    for (int waited = 0; waited < 100 && !link_up(host); waited += 5)
        delay_us(5000);
    if (!link_up(host)) {
        log_printf(LOG_WARN, "pcie-brcmstb: link down");
        return AETHER_NOT_FOUND;
    }
    if ((reg_read(host, MISC_STATUS) & STATUS_PORT) == 0) {
        log_printf(LOG_WARN, "pcie-brcmstb: controller is in endpoint mode");
        return AETHER_INVALID;
    }
    bool ssc = (device->flags & BOOT_DEVICE_PCI_SSC) != 0 && enable_ssc(host);
    /* Link status is the upper half of the dword it shares with control. */
    uint16_t link = (uint16_t)(reg_read(host, RC_EXPRESS_CAP +
                                                  (EXPRESS_LINK_STATUS & ~3)) >>
                               16);
    log_printf(LOG_INFO, "pcie-brcmstb: link up, gen %u x%u%s", link & 0xfU,
               (link >> 4) & 0x3fU, ssc ? " (SSC)" : "");
    /* Gate the reference clock with CLKREQ# for L0s/L1. */
    reg_update(host, HARD_DEBUG, 0, HARD_DEBUG_CLKREQ);
    return AETHER_OK;
}

static uintptr_t find_mailbox(const struct boot_info *boot) {
    for (size_t index = 0; index < boot->device_count; ++index) {
        const struct boot_device *device = &boot->devices[index];
        if (device->kind != BOOT_DEVICE_FIRMWARE_MAILBOX ||
            device->resource_count == 0 ||
            device->resources[0].size < MAILBOX_WRITE_STATUS + 4 ||
            !arch_mmu_map_device(device->resources[0].base,
                                 device->resources[0].size))
            continue;
        return (uintptr_t)phys_to_virt(device->resources[0].base);
    }
    return 0;
}

int pci_brcmstb_register(const struct boot_info *boot,
                         const struct boot_device *device) {
    const struct boot_resource *registers = &device->resources[0];
    if (device->resource_count != 1 || registers->type != BOOT_RESOURCE_MMIO ||
        registers->size < BRCMSTB_REGISTERS_SIZE ||
        !range_valid(registers->base, registers->size, DEVICE_LIMIT) ||
        device->pci_inbound_count == 0)
        return AETHER_INVALID;
    if (host_count == PCI_HOST_LIMIT)
        return AETHER_LIMIT;
    /* RC_BAR2 opens one power-of-two view starting at the lowest bus address
     * of the inbound windows; DMA is confined to the first window. */
    const struct boot_pci_window *inbound = &device->pci_inbound[0];
    uint64_t lowest = UINT64_MAX;
    uint64_t total = 0;
    for (size_t index = 0; index < device->pci_inbound_count; ++index) {
        lowest = MIN(lowest, device->pci_inbound[index].pci);
        total += device->pci_inbound[index].size;
        if (device->pci_inbound[index].pci < inbound->pci)
            inbound = &device->pci_inbound[index];
    }
    if (total < PAGE_SIZE || total > (UINT64_C(1) << 35))
        return AETHER_INVALID;
    uint64_t view = UINT64_C(1) << (64 - __builtin_clzll(total - 1));
    if ((lowest & (view - 1)) != 0 ||
        (lowest > UINT64_C(0x80000000) && lowest < UINT64_C(0x100000000)) ||
        inbound_size(view) == 0)
        return AETHER_INVALID;
    if (!arch_mmu_map_device(registers->base, registers->size))
        return AETHER_NO_MEMORY;
    struct brcmstb *host = &hosts[host_count++];
    *host = (struct brcmstb){.base = (uintptr_t)phys_to_virt(registers->base),
                             .mailbox = find_mailbox(boot),
                             .root_bus = device->pci_bus,
                             .dma_cpu = inbound->cpu,
                             .dma_pci = inbound->pci,
                             .dma_size = inbound->size};
    log_printf(LOG_INFO, "pcie-brcmstb: revision %x",
               reg_read(host, MISC_REVISION));
    int result = bring_up(host, device, lowest, view);
    if (result != AETHER_OK)
        return result;
    struct device_dma_domain *domain =
        device_dma_domain_create(device_dma_budget(), &brcmstb_dma_ops, host);
    if (domain == NULL)
        return AETHER_NO_MEMORY;
    device_dma_domain_bound(domain, inbound->cpu + inbound->size);
    struct pci_controller controller = {.ops = &brcmstb_ops,
                                        .context = host,
                                        .segment = device->pci_segment,
                                        .bus_first = device->pci_bus,
                                        .bus_last = device->pci_bus_end,
                                        .assign = true,
                                        .window_count =
                                            device->pci_outbound_count,
                                        .domain = domain};
    for (size_t index = 0; index < device->pci_outbound_count; ++index)
        controller.windows[index] = device->pci_outbound[index];
    return pci_controller_register(boot, &controller);
}
