#include <kernel/fdt.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static uint8_t blob[8192];
static size_t position;
static const char strings[] =
    "#address-cells\0#size-cells\0device_"
    "type\0reg\0compatible\0status\0ranges\0timebase-frequency\0"
    "linux,initrd-start\0linux,initrd-end\0bootargs\0reg-shift\0reg-io-width\0"
    "dma-ranges\0brcm,enable-ssc\0max-link-speed\0";

static void write32(size_t offset, uint32_t value) {
    blob[offset] = (uint8_t)(value >> 24);
    blob[offset + 1] = (uint8_t)(value >> 16);
    blob[offset + 2] = (uint8_t)(value >> 8);
    blob[offset + 3] = (uint8_t)value;
}

static void word(uint32_t value) {
    write32(position, value);
    position += 4;
}

static void begin(const char *name) {
    word(1);
    size_t length = strlen(name) + 1;
    memcpy(blob + position, name, length);
    position = (position + length + 3) & ~(size_t)3;
}

static void property(const char *name, const void *data, size_t size) {
    size_t offset = 0;
    while (strcmp(strings + offset, name) != 0) {
        offset += strlen(strings + offset) + 1;
        assert(offset < sizeof(strings));
    }
    word(3);
    word((uint32_t)size);
    word((uint32_t)offset);
    memcpy(blob + position, data, size);
    position = (position + size + 3) & ~(size_t)3;
}

static void property_cells(const char *name, const uint32_t *cells,
                           size_t count) {
    uint8_t data[64];
    assert(count * 4 <= sizeof(data));
    for (size_t index = 0; index < count; ++index) {
        data[index * 4] = (uint8_t)(cells[index] >> 24);
        data[index * 4 + 1] = (uint8_t)(cells[index] >> 16);
        data[index * 4 + 2] = (uint8_t)(cells[index] >> 8);
        data[index * 4 + 3] = (uint8_t)cells[index];
    }
    property(name, data, count * 4);
}

static void start_tree(void) {
    memset(blob, 0, sizeof(blob));
    position = 72;
    begin("");
    property_cells("#address-cells", (uint32_t[]){2}, 1);
    property_cells("#size-cells", (uint32_t[]){2}, 1);
}

static size_t end_tree(void) {
    word(2);
    word(9);
    uint32_t structure_size = (uint32_t)position - 72;
    uint32_t strings_offset = (uint32_t)position;
    memcpy(blob + position, strings, sizeof(strings));
    position += sizeof(strings);
    write32(0, 0xd00dfeed);
    write32(4, (uint32_t)position);
    write32(8, 72);
    write32(12, strings_offset);
    write32(16, 40);
    write32(20, 17);
    write32(24, 16);
    write32(32, sizeof(strings));
    write32(36, structure_size);
    return position;
}

static void valid_tree(void) {
    start_tree();
    begin("memory@40000000");
    property("device_type", "memory", 7);
    property_cells("reg", (uint32_t[]){0, 0x40000000, 0, 0x10000000}, 4);
    word(2);
    begin("reserved-memory");
    property_cells("#address-cells", (uint32_t[]){2}, 1);
    property_cells("#size-cells", (uint32_t[]){2}, 1);
    property("ranges", "", 0);
    begin("buffer@41000000");
    property_cells("reg", (uint32_t[]){0, 0x41000000, 0, 0x1000}, 4);
    word(2);
    word(2);
    begin("bus");
    property_cells("#address-cells", (uint32_t[]){1}, 1);
    property_cells("#size-cells", (uint32_t[]){1}, 1);
    property_cells("ranges", (uint32_t[]){0x1000, 0, 0x9000000, 0x10000}, 4);
    begin("uart@1000");
    property("compatible", "arm,pl011", 10);
    property_cells("reg", (uint32_t[]){0x1000, 0x1000}, 2);
    word(2);
    word(2);
    begin("disabled-memory");
    property("device_type", "memory", 7);
    property("status", "disabled", 9);
    property_cells("reg", (uint32_t[]){0, 0x80000000, 0, 0x1000}, 4);
    word(2);
    size_t size = end_tree();
    struct fdt tree;
    struct boot_info info;
    assert(fdt_open(&tree, blob, size) == 0);
    assert(fdt_scan(&tree, &info) == 0);
    assert(info.memory_count == 1);
    assert(info.memory[0].base == 0x40000000);
    assert(info.memory[0].size == 0x10000000);
    assert(info.reserved_count == 1);
    assert(info.reserved[0].base == 0x41000000);
    assert(info.device_count == 1);
    assert(info.devices[0].kind == BOOT_DEVICE_SERIAL);
    assert(info.devices[0].resources[0].base == 0x9000000);
    for (size_t truncated = 0; truncated < size; ++truncated)
        assert(fdt_open(&tree, blob, truncated) != 0);
    for (size_t offset = 0; offset < size; ++offset) {
        uint8_t saved = blob[offset];
        for (unsigned int value = 0; value < 256; value += 17) {
            blob[offset] = (uint8_t)value;
            if (fdt_open(&tree, blob, size) == 0)
                (void)fdt_scan(&tree, &info);
        }
        blob[offset] = saved;
    }
}

static void cpu_topology(void) {
    for (unsigned int duplicate = 0; duplicate < 2; ++duplicate) {
        start_tree();
        begin("cpus");
        property_cells("#address-cells", (uint32_t[]){2}, 1);
        property_cells("#size-cells", (uint32_t[]){0}, 1);
        begin("cpu@100");
        property("device_type", "cpu", 4);
        property_cells("reg", (uint32_t[]){0, 0x100}, 2);
        word(2);
        begin("cpu@200000001");
        property("device_type", "cpu", 4);
        property_cells(
            "reg", duplicate ? (uint32_t[]){0, 0x100} : (uint32_t[]){2, 1}, 2);
        word(2);
        begin("cpu@300");
        property("device_type", "cpu", 4);
        property("status", "disabled", 9);
        property_cells("reg", (uint32_t[]){0, 0x300}, 2);
        word(2);
        word(2);
        size_t size = end_tree();
        struct fdt tree;
        struct boot_info info;
        assert(fdt_open(&tree, blob, size) == 0);
        assert(fdt_scan(&tree, &info) == (duplicate ? FDT_INVALID : FDT_OK));
        if (!duplicate) {
            assert(info.cpu_count == 2);
            assert(info.cpu_ids[0] == 0x100);
            assert(info.cpu_ids[1] == UINT64_C(0x200000001));
        }
    }
}

static void malformed_tree(void) {
    struct fdt tree;
    struct boot_info info;
    start_tree();
    for (size_t index = 0; index < FDT_MAX_DEPTH; ++index)
        begin("deep");
    size_t size = end_tree();
    assert(fdt_open(&tree, blob, size) == 0);
    assert(fdt_scan(&tree, &info) == FDT_CAPACITY);
    start_tree();
    begin("bad-memory");
    property("device_type", "memory", 7);
    property_cells("reg", (uint32_t[]){0xffffffff, 0xfffff000, 0, 0x2000}, 4);
    word(2);
    size = end_tree();
    assert(fdt_open(&tree, blob, size) == 0);
    assert(fdt_scan(&tree, &info) == FDT_INVALID);
    start_tree();
    size = end_tree();
    write32(12, 72);
    assert(fdt_open(&tree, blob, size) == FDT_INVALID);
}

static void riscv_platform(void) {
    start_tree();
    begin("cpus");
    property_cells("#address-cells", (uint32_t[]){1}, 1);
    property_cells("#size-cells", (uint32_t[]){0}, 1);
    property_cells("timebase-frequency", (uint32_t[]){10000000}, 1);
    begin("cpu@3");
    property("device_type", "cpu", 4);
    property_cells("reg", (uint32_t[]){3}, 1);
    word(2);
    word(2);
    begin("uart@10000000");
    property("compatible", "ns16550a", sizeof("ns16550a"));
    property_cells("reg", (uint32_t[]){0, 0x10000000, 0, 0x100}, 4);
    word(2);
    begin("rtc@101000");
    property("compatible", "google,goldfish-rtc",
             sizeof("google,goldfish-rtc"));
    property_cells("reg", (uint32_t[]){0, 0x101000, 0, 0x1000}, 4);
    word(2);
    size_t size = end_tree();
    struct fdt tree;
    struct boot_info info;
    assert(fdt_open(&tree, blob, size) == FDT_OK);
    assert(fdt_scan(&tree, &info) == FDT_OK);
    assert(info.cpu_count == 1 && info.cpu_ids[0] == 3);
    assert(info.timebase_frequency == 10000000);
    assert(info.device_count == 2);
    assert(info.devices[0].kind == BOOT_DEVICE_SERIAL);
    assert(info.devices[1].kind == BOOT_DEVICE_RTC);

    start_tree();
    begin("cpus");
    property_cells("timebase-frequency", (uint32_t[]){10000000, 0}, 2);
    word(2);
    size = end_tree();
    assert(fdt_open(&tree, blob, size) == FDT_OK);
    assert(fdt_scan(&tree, &info) == FDT_INVALID);
}

static void board_boot_properties(void) {
    for (unsigned int wide = 0; wide < 2; ++wide) {
        start_tree();
        begin("chosen");
        const uint32_t start[] = {1, 0x40100000};
        const uint32_t end[] = {1, 0x40400000};
        property_cells("linux,initrd-start", start + (wide ? 0 : 1),
                       wide ? 2 : 1);
        property_cells("linux,initrd-end", end + (wide ? 0 : 1), wide ? 2 : 1);
        property("bootargs", "rdinit=/bin/sh", sizeof("rdinit=/bin/sh"));
        word(2);
        begin("serial@2500400");
        property("compatible", "snps,dw-apb-uart", sizeof("snps,dw-apb-uart"));
        property_cells("reg", (uint32_t[]){0, 0x2500400, 0, 0x400}, 4);
        property_cells("reg-shift", (uint32_t[]){2}, 1);
        property_cells("reg-io-width", (uint32_t[]){4}, 1);
        word(2);
        size_t size = end_tree();
        struct fdt tree;
        struct boot_info info;
        assert(fdt_open(&tree, blob, size) == FDT_OK);
        assert(fdt_scan(&tree, &info) == FDT_OK);
        assert(info.initramfs.base ==
               (wide ? UINT64_C(0x140100000) : 0x40100000));
        assert(info.initramfs.size == 0x300000);
        assert(strcmp(info.command_line, "rdinit=/bin/sh") == 0);
        assert(info.device_count == 1);
        assert(info.devices[0].kind == BOOT_DEVICE_SERIAL);
        assert(info.devices[0].register_shift == 2);
        assert(info.devices[0].register_width == 4);
    }
    for (unsigned int invalid = 0; invalid < 3; ++invalid) {
        start_tree();
        begin("chosen");
        property_cells("linux,initrd-start", (uint32_t[]){0x40100000}, 1);
        if (invalid != 0)
            property_cells("linux,initrd-end", (uint32_t[]){0x40000000}, 1);
        if (invalid == 2)
            property_cells("linux,initrd-start", (uint32_t[]){0x40100000}, 1);
        word(2);
        struct fdt tree;
        struct boot_info info;
        size_t size = end_tree();
        assert(fdt_open(&tree, blob, size) == FDT_OK);
        assert(fdt_scan(&tree, &info) == FDT_INVALID);
    }
}

/* The BCM2711 layout: PCIe and mailbox under `scb` and `soc` buses. */
static void bcm2711_pcie(void) {
    start_tree();
    begin("scb");
    property_cells("#address-cells", (uint32_t[]){2}, 1);
    property_cells("#size-cells", (uint32_t[]){1}, 1);
    property_cells("ranges",
                   (uint32_t[]){0, 0x7c000000, 0, 0xfc000000, 0x03800000, 6, 0,
                                6, 0, 0x40000000},
                   10);
    begin("pcie@7d500000");
    property("compatible", "brcm,bcm2711-pcie", sizeof("brcm,bcm2711-pcie"));
    property_cells("reg", (uint32_t[]){0, 0x7d500000, 0x9310}, 3);
    property_cells("#address-cells", (uint32_t[]){3}, 1);
    property_cells("#size-cells", (uint32_t[]){2}, 1);
    property_cells("ranges",
                   (uint32_t[]){0x02000000, 0, 0xc0000000, 6, 0, 0, 0x40000000},
                   7);
    property_cells("dma-ranges",
                   (uint32_t[]){0x02000000, 0, 0, 0, 0, 0, 0xc0000000}, 7);
    property("brcm,enable-ssc", "", 0);
    property_cells("max-link-speed", (uint32_t[]){2}, 1);
    word(2);
    word(2);
    begin("soc");
    property_cells("#address-cells", (uint32_t[]){1}, 1);
    property_cells("#size-cells", (uint32_t[]){1}, 1);
    property_cells("ranges", (uint32_t[]){0x7e000000, 0, 0xfe000000, 0x1800000},
                   4);
    begin("mailbox@7e00b880");
    property("compatible", "brcm,bcm2835-mbox", sizeof("brcm,bcm2835-mbox"));
    property_cells("reg", (uint32_t[]){0x7e00b880, 0x40}, 2);
    word(2);
    word(2);
    size_t size = end_tree();
    struct fdt tree;
    struct boot_info info;
    assert(fdt_open(&tree, blob, size) == FDT_OK);
    assert(fdt_scan(&tree, &info) == FDT_OK);
    assert(info.device_count == 1);
    assert(info.devices[0].kind == BOOT_DEVICE_FIRMWARE_MAILBOX);
    assert(info.devices[0].resources[0].base == 0xfe00b880);
    assert(fdt_open(&tree, blob, size) == FDT_OK);
    tree.pci_hosts = true;
    assert(fdt_scan(&tree, &info) == FDT_OK);
    assert(info.device_count == 2);
    const struct boot_device *host = &info.devices[0];
    assert(host->kind == BOOT_DEVICE_PCI_HOST);
    assert(host->pci_controller == BOOT_PCI_BRCMSTB);
    assert(host->resources[0].base == 0xfd500000);
    assert(host->pci_bus == 0 && host->pci_bus_end == 255);
    assert((host->flags & BOOT_DEVICE_PCI_SSC) != 0);
    assert(host->pci_max_speed == 2);
    assert(host->pci_outbound_count == 1);
    assert(host->pci_outbound[0].pci == 0xc0000000);
    assert(host->pci_outbound[0].cpu == UINT64_C(0x600000000));
    assert(host->pci_outbound[0].size == 0x40000000);
    assert(host->pci_inbound_count == 1);
    assert(host->pci_inbound[0].pci == 0 && host->pci_inbound[0].cpu == 0);
    assert(host->pci_inbound[0].size == 0xc0000000);
}

int main(int argc, char **argv) {
    valid_tree();
    cpu_topology();
    malformed_tree();
    riscv_platform();
    board_boot_properties();
    bcm2711_pcie();
    if (argc > 1) {
        FILE *file = fopen(argv[1], "rb");
        assert(file != NULL);
        assert(fseek(file, 0, SEEK_END) == 0);
        long length = ftell(file);
        assert(length > 0);
        rewind(file);
        void *data = malloc((size_t)length);
        assert(data != NULL);
        assert(fread(data, 1, (size_t)length, file) == (size_t)length);
        fclose(file);
        struct fdt tree;
        struct boot_info info;
        assert(fdt_open(&tree, data, (size_t)length) == 0);
        assert(fdt_scan(&tree, &info) == 0);
        printf("external DTB: %zu RAM regions, %zu devices, %u CPUs\n",
               info.memory_count, info.device_count, info.cpu_count);
        free(data);
    }
    puts("FDT TEST PASS: discovery, translation, reservations, bounds, "
         "mutations");
    return 0;
}
