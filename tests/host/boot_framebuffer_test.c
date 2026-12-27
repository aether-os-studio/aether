#include <assert.h>
#include <stdio.h>

#include "../../kernel/arch/x86_64/boot.c"

int acpi_scan(const struct acpi_mapper *mapper, uint64_t rsdp,
              struct boot_info *info) {
    (void)mapper;
    (void)rsdp;
    (void)info;
    return ACPI_OK;
}

static void write16(uint8_t *parameters, size_t offset, uint16_t value) {
    parameters[offset] = (uint8_t)value;
    parameters[offset + 1] = (uint8_t)(value >> 8);
}

static void write32(uint8_t *parameters, size_t offset, uint32_t value) {
    write16(parameters, offset, (uint16_t)value);
    write16(parameters, offset + 2, (uint16_t)(value >> 16));
}

int main(void) {
    uint8_t parameters[64] = {0};
    parameters[0xf] = 0x70;
    write16(parameters, 0x12, 800);
    write16(parameters, 0x14, 600);
    write16(parameters, 0x16, 32);
    write32(parameters, 0x18, 0xe0000000);
    write16(parameters, 0x24, 3200);
    parameters[0x26] = parameters[0x28] = parameters[0x2a] = 8;
    parameters[0x27] = 16;
    parameters[0x29] = 8;
    struct boot_info info = {0};
    assert(read_framebuffer(parameters, &info));
    assert(aether_framebuffer_valid(&info.framebuffer));
    assert(info.framebuffer.width == 800 && info.framebuffer.height == 600);
    assert(info.framebuffer.size == 3200U * 600U);
    assert(info.reserved_count == 1);
    assert(info.reserved[0].base == 0xe0000000);
    write32(parameters, 0x36, 2);
    write32(parameters, 0x3a, 1);
    info = (struct boot_info){0};
    assert(read_framebuffer(parameters, &info));
    assert(info.framebuffer.address == UINT64_C(0x1e0000000));
    /* An Alder Lake laptop's panel: the iGPU's GOP is in BAR 2 at 256 GiB, far
     * above the direct map, and is a device window with no RAM to reserve. */
    write32(parameters, 0x18, 0);
    write32(parameters, 0x3a, 0x40);
    info = (struct boot_info){0};
    assert(read_framebuffer(parameters, &info));
    assert(info.framebuffer.address == UINT64_C(0x4000000000));
    assert(aether_framebuffer_valid(&info.framebuffer));
    assert(info.reserved_count == 0);
    /* One that straddles the top of the RAM window reserves what is inside. */
    write32(parameters, 0x18, (uint32_t)(PHYSICAL_LIMIT - 4096));
    write32(parameters, 0x3a, (uint32_t)((PHYSICAL_LIMIT - 4096) >> 32));
    info = (struct boot_info){0};
    assert(read_framebuffer(parameters, &info));
    assert(info.reserved_count == 1 &&
           info.reserved[0].base == PHYSICAL_LIMIT - 4096 &&
           info.reserved[0].size == 4096);
    /* Past what a page table can map, it is not a framebuffer at all. */
    write32(parameters, 0x18, 0);
    write32(parameters, 0x3a, (uint32_t)(DEVICE_LIMIT >> 32));
    info = (struct boot_info){0};
    assert(read_framebuffer(parameters, &info));
    assert(info.framebuffer.size == 0 && info.reserved_count == 0);
    write32(parameters, 0x18, 0xe0000000);
    write32(parameters, 0x3a, 1);
    for (unsigned int failure = 0; failure < 4; ++failure) {
        uint8_t invalid[64];
        memcpy(invalid, parameters, sizeof(invalid));
        if (failure == 0)
            invalid[0xf] = 0;
        else if (failure == 1)
            write16(invalid, 0x24, 1);
        else if (failure == 2)
            invalid[0x27] = 8;
        else
            invalid[0x26] = 32;
        info = (struct boot_info){0};
        assert(read_framebuffer(invalid, &info));
        assert(info.framebuffer.size == 0 && info.reserved_count == 0);
    }
    info = (struct boot_info){.reserved_count = BOOT_MAX_REGIONS};
    assert(!read_framebuffer(parameters, &info));
    struct aether_framebuffer_info fb = {
        .address = 4096,
        .size = 160,
        .width = 8,
        .height = 10,
        .stride = 16,
        .bits_per_pixel = 16,
        .red_size = 5,
        .red_shift = 11,
        .green_size = 6,
        .green_shift = 5,
        .blue_size = 5,
    };
    assert(aether_framebuffer_valid(&fb));
    fb.address = UINT64_MAX - fb.size + 1;
    assert(!aether_framebuffer_valid(&fb));
    puts("boot: framebuffer masks, reservation and high address passed");
    return 0;
}
