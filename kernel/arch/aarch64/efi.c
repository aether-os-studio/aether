/* The EFI stub. It runs at the firmware's identity map before relocation, so
   it must never hold a link-time pointer: only PC-relative addresses. */
#include <arch/aarch64.h>
#include <arch/pagetable.h>
typedef uint16_t char16_t;

#define EFI_SUCCESS 0
#define EFI_ERROR_BIT (UINT64_C(1) << 63)
#define EFI_LOAD_ERROR (EFI_ERROR_BIT | 1)
#define EFI_BUFFER_TOO_SMALL (EFI_ERROR_BIT | 5)
#define EFI_LOADER_DATA 2U
#define EFI_ALLOCATE_ANY_PAGES 0U
#define EFI_MEMORY_WB UINT64_C(0x8)

enum efi_memory_type {
    EFI_RESERVED,
    EFI_LOADER_CODE,
    EFI_LOADER_DATA_TYPE,
    EFI_BOOT_CODE,
    EFI_BOOT_DATA,
    EFI_RUNTIME_CODE,
    EFI_RUNTIME_DATA,
    EFI_CONVENTIONAL,
    EFI_UNUSABLE,
    EFI_ACPI_RECLAIM,
    EFI_ACPI_NVS,
    EFI_MMIO,
    EFI_MMIO_PORT,
    EFI_PAL_CODE,
    EFI_PERSISTENT
};

typedef uint64_t efi_status;
typedef void *efi_handle;
typedef struct {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
} efi_guid;

struct efi_header {
    uint64_t signature;
    uint32_t revision, size, crc, reserved;
};

struct efi_text_output {
    void *reset;
    efi_status (*output)(struct efi_text_output *self, const char16_t *text);
};

struct efi_time {
    uint16_t year;
    uint8_t month, day, hour, minute, second, pad;
    uint32_t nanosecond;
    int16_t zone;
    uint8_t daylight, pad2;
};

struct efi_runtime {
    struct efi_header header;
    efi_status (*get_time)(struct efi_time *time, void *capabilities);
};

struct efi_memory_descriptor {
    uint32_t type;
    uint32_t pad;
    uint64_t physical;
    uint64_t virtual;
    uint64_t pages;
    uint64_t attributes;
};

struct efi_boot {
    struct efi_header header;
    void *raise_tpl, *restore_tpl;
    efi_status (*allocate_pages)(uint32_t kind, uint32_t memory, uint64_t pages,
                                 uint64_t *address);
    void *free_pages;
    efi_status (*get_memory_map)(uint64_t *size,
                                 struct efi_memory_descriptor *map,
                                 uint64_t *key, uint64_t *descriptor_size,
                                 uint32_t *version);
    efi_status (*allocate_pool)(uint32_t memory, uint64_t size, void **buffer);
    efi_status (*free_pool)(void *buffer);
    void *create_event, *set_timer, *wait_event, *signal_event, *close_event,
        *check_event, *install_protocol, *reinstall_protocol,
        *uninstall_protocol;
    efi_status (*handle_protocol)(efi_handle handle, const efi_guid *protocol,
                                  void **interface);
    void *reserved, *register_notify, *locate_handle;
    efi_status (*locate_device_path)(const efi_guid *protocol, void **path,
                                     efi_handle *device);
    void *install_configuration, *load_image, *start_image, *exit,
        *unload_image;
    efi_status (*exit_boot_services)(efi_handle image, uint64_t key);
    void *monotonic, *stall, *watchdog, *connect, *disconnect, *open_protocol,
        *close_protocol, *open_information, *protocols_per_handle,
        *locate_handle_buffer;
    efi_status (*locate_protocol)(const efi_guid *protocol, void *registration,
                                  void **interface);
};

struct efi_configuration {
    efi_guid guid;
    void *table;
};

struct efi_system {
    struct efi_header header;
    void *vendor;
    uint32_t revision;
    efi_handle input_handle;
    void *input;
    efi_handle output_handle;
    struct efi_text_output *output;
    efi_handle error_handle;
    void *error;
    struct efi_runtime *runtime;
    struct efi_boot *boot;
    uint64_t table_count;
    struct efi_configuration *tables;
};

struct efi_loaded_image {
    uint32_t revision;
    efi_handle parent;
    void *system;
    efi_handle device;
    void *path;
    void *reserved;
    uint32_t options_size;
    const char16_t *options;
    void *base;
    uint64_t size;
};

struct efi_gop_info {
    uint32_t version, width, height, format;
    uint32_t red, green, blue, reserved;
    uint32_t pixels_per_line;
};

struct efi_gop_mode {
    uint32_t max_mode, mode;
    struct efi_gop_info *info;
    uint64_t info_size;
    uint64_t base;
    uint64_t size;
};

struct efi_gop {
    void *query, *set, *blt;
    struct efi_gop_mode *mode;
};

struct efi_load_file {
    efi_status (*load)(struct efi_load_file *self, void *path, bool boot,
                       uint64_t *size, void *buffer);
};

/* A vendor media node naming the Linux initrd, then the end node. */
struct initrd_path {
    uint8_t type, subtype;
    uint16_t length;
    efi_guid vendor;
    uint8_t end_type, end_subtype;
    uint16_t end_length;
} __attribute__((packed));

static const efi_guid loaded_image_guid = {
    0x5b1b31a1,
    0x9562,
    0x11d2,
    {0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const efi_guid gop_guid = {
    0x9042a9de,
    0x23dc,
    0x4a38,
    {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}};
static const efi_guid load_file2_guid = {
    0x4006c0c1,
    0xfcb3,
    0x403e,
    {0x99, 0x6d, 0x4a, 0x6c, 0x87, 0x24, 0xe0, 0x6d}};
static const efi_guid acpi2_guid = {
    0x8868e871,
    0xe4f1,
    0x11d3,
    {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}};
static const efi_guid acpi1_guid = {
    0xeb9d2d30,
    0x2d88,
    0x11d3,
    {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}};
static const efi_guid dtb_guid = {
    0xb1b621d5,
    0xf19c,
    0x41a5,
    {0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0}};
static const struct initrd_path initrd_media = {
    4,
    3,
    20,
    {0x5568e427,
     0x68fc,
     0x4f3d,
     {0xac, 0x74, 0xca, 0x55, 0x52, 0x31, 0xcc, 0x68}},
    0x7f,
    0xff,
    4};

#define BOOT_POOL_PAGES 128U
#define MAP_RANGES 256U

static struct aarch64_boot boot;
static uint64_t boot_pool[BOOT_POOL_PAGES][ARCH_PT_ENTRIES]
    __attribute__((aligned(4096)));
static size_t pool_used;
/* Where the tables are read: zero under the firmware, the direct map after. */
static uint64_t table_window;
uint64_t aarch64_boot_ttbr0;
uint64_t aarch64_boot_ttbr1;
uint64_t aarch64_boot_tcr;

extern void aarch64_efi_enter(uint64_t boot_record) __attribute__((noreturn));

static uint64_t pool_alloc(void) {
    if (pool_used == BOOT_POOL_PAGES)
        return 0;
    uint64_t *table = boot_pool[pool_used++];
    memset(table, 0, PAGE_SIZE);
    return (uintptr_t)table - table_window;
}

/* Map [physical, +size) at `virtual`, with blocks wherever both align. */
static bool boot_map(uint64_t root, uint64_t virtual, uint64_t physical,
                     uint64_t size, uint64_t flags) {
    uint64_t end = physical + size;
    while (physical < end) {
        uint64_t *table = (uint64_t *)(uintptr_t)(root + table_window);
        for (unsigned int level = 0;; ++level) {
            uint64_t span = arch_pt_span(level);
            uint64_t *entry = &table[arch_pt_index(virtual, level)];
            bool leaf =
                level == 3 ||
                (level != 0 && (virtual & (span - 1)) == 0 &&
                 (physical & (span - 1)) == 0 && end - physical >= span &&
                 (*entry & AARCH64_PTE_VALID) == 0);
            if (leaf) {
                *entry = physical | flags | (level == 3 ? 3U : 1U);
                physical += span;
                virtual += span;
                break;
            }
            if ((*entry & AARCH64_PTE_VALID) == 0) {
                uint64_t child = pool_alloc();
                if (child == 0)
                    return false;
                *entry = child | 3U;
            } else if ((*entry & 3U) != 3U) {
                /* Already covered by a block: skip to its end. */
                uint64_t skip = span - (virtual & (span - 1));
                physical += skip;
                virtual += skip;
                break;
            }
            table = (uint64_t *)(uintptr_t)(aarch64_pte_address(*entry) +
                                            table_window);
        }
    }
    __asm__ volatile("dsb ishst\nisb" ::: "memory");
    return true;
}

#define BOOT_NORMAL                                                            \
    (AARCH64_PTE_ATTR(AARCH64_MAIR_NORMAL) | AARCH64_PTE_INNER_SHARE |         \
     AARCH64_PTE_ACCESSED | AARCH64_PTE_UXN)
#define BOOT_DEVICE                                                            \
    (AARCH64_PTE_ATTR(AARCH64_MAIR_DEVICE) | AARCH64_PTE_ACCESSED |            \
     AARCH64_PTE_UXN | AARCH64_PTE_PXN)

bool aarch64_boot_map_device(uint64_t physical, uint64_t size) {
    uint64_t start = ALIGN_DOWN(physical, PAGE_SIZE);
    uint64_t length = ALIGN_UP(physical + size, PAGE_SIZE) - start;
    return boot_map(aarch64_boot_ttbr1, start + KERNEL_DIRECT_BASE, start,
                    length, BOOT_DEVICE);
}

/* Called once the kernel runs in the direct map. */
void aarch64_boot_tables_relocated(void) { table_window = KERNEL_DIRECT_BASE; }

const struct aarch64_boot *aarch64_boot_record(void) { return &boot; }

static void print(struct efi_system *system, const char16_t *text) {
    if (system->output != NULL)
        system->output->output(system->output, text);
}

static efi_status fail(struct efi_system *system, const char16_t *text) {
    print(system, u"Aether: ");
    print(system, text);
    print(system, u"\r\n");
    return EFI_LOAD_ERROR;
}

static bool guid_equal(const efi_guid *left, const efi_guid *right) {
    return memcmp(left, right, sizeof(*left)) == 0;
}

static uint32_t read_be32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | bytes[3];
}

static void command_line(struct efi_system *system, efi_handle image) {
    struct efi_loaded_image *loaded;
    if (system->boot->handle_protocol(image, &loaded_image_guid,
                                      (void **)&loaded) != EFI_SUCCESS ||
        loaded->options == NULL)
        return;
    size_t length = 0;
    for (size_t index = 0;
         index < loaded->options_size / 2 && length < BOOT_COMMAND_LINE_MAX;
         ++index) {
        char16_t character = loaded->options[index];
        if (character == 0)
            break;
        boot.command_line[length++] = character < 0x80 ? (char)character : '?';
    }
    boot.command_line[length] = 0;
    boot.command_line_size = length;
}

static void configuration_tables(struct efi_system *system) {
    for (uint64_t index = 0; index < system->table_count; ++index) {
        const struct efi_configuration *table = &system->tables[index];
        if (guid_equal(&table->guid, &acpi2_guid) ||
            (boot.rsdp == 0 && guid_equal(&table->guid, &acpi1_guid)))
            boot.rsdp = (uintptr_t)table->table;
        else if (guid_equal(&table->guid, &dtb_guid))
            boot.dtb = (uintptr_t)table->table;
    }
    if (boot.dtb == 0 || read_be32((const uint8_t *)boot.dtb) != 0xd00dfeedU) {
        boot.dtb = 0;
        return;
    }
    /* The firmware's copy may be in memory it reclaims; keep our own. */
    uint64_t size = read_be32((const uint8_t *)boot.dtb + 4);
    uint64_t copy;
    if (system->boot->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA,
                                     ALIGN_UP(size, PAGE_SIZE) / PAGE_SIZE,
                                     &copy) != EFI_SUCCESS) {
        boot.dtb = 0;
        return;
    }
    memcpy((void *)(uintptr_t)copy, (const void *)boot.dtb, size);
    boot.dtb = copy;
    boot.dtb_size = size;
}

static unsigned int mask_shift(uint32_t mask) {
    return mask == 0 ? 0 : (unsigned int)__builtin_ctz(mask);
}
static unsigned int mask_size(uint32_t mask) {
    return (unsigned int)__builtin_popcount(mask);
}

static void framebuffer(struct efi_system *system) {
    struct efi_gop *gop;
    if (system->boot->locate_protocol(&gop_guid, NULL, (void **)&gop) !=
            EFI_SUCCESS ||
        gop->mode == NULL || gop->mode->info == NULL)
        return;
    const struct efi_gop_info *info = gop->mode->info;
    uint32_t red, green, blue;
    if (info->format == 0) {
        red = 0xff, green = 0xff00, blue = 0xff0000;
    } else if (info->format == 1) {
        red = 0xff0000, green = 0xff00, blue = 0xff;
    } else if (info->format == 2) {
        red = info->red, green = info->green, blue = info->blue;
    } else {
        return;
    }
    struct aether_framebuffer_info *fb = &boot.framebuffer;
    *fb = (struct aether_framebuffer_info){
        .address = gop->mode->base,
        .width = info->width,
        .height = info->height,
        .stride = info->pixels_per_line * 4,
        .bits_per_pixel = 32,
        .red_size = (uint8_t)mask_size(red),
        .red_shift = (uint8_t)mask_shift(red),
        .green_size = (uint8_t)mask_size(green),
        .green_shift = (uint8_t)mask_shift(green),
        .blue_size = (uint8_t)mask_size(blue),
        .blue_shift = (uint8_t)mask_shift(blue)};
    fb->size = (uint64_t)fb->stride * fb->height;
    if (fb->address == 0 || fb->size > gop->mode->size)
        *fb = (struct aether_framebuffer_info){0};
}

static void initrd(struct efi_system *system) {
    void *path = (void *)&initrd_media;
    efi_handle handle;
    struct efi_load_file *loader;
    if (system->boot->locate_device_path(&load_file2_guid, &path, &handle) !=
            EFI_SUCCESS ||
        system->boot->handle_protocol(handle, &load_file2_guid,
                                      (void **)&loader) != EFI_SUCCESS)
        return;
    /* LoadFile2 takes the path LocateDevicePath left: the end node. */
    uint64_t size = 0;
    if (loader->load(loader, path, false, &size, NULL) !=
            EFI_BUFFER_TOO_SMALL ||
        size == 0)
        return;
    uint64_t address;
    if (system->boot->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA,
                                     ALIGN_UP(size, PAGE_SIZE) / PAGE_SIZE,
                                     &address) != EFI_SUCCESS ||
        loader->load(loader, path, false, &size, (void *)(uintptr_t)address) !=
            EFI_SUCCESS)
        return;
    boot.initrd = address;
    boot.initrd_size = size;
}

static uint64_t days_from_civil(int64_t year, unsigned int month,
                                unsigned int day) {
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    uint64_t of_era = (uint64_t)(year - era * 400);
    uint64_t shifted = month > 2 ? month - 3 : month + 9;
    uint64_t of_year = (153 * shifted + 2) / 5 + day - 1;
    uint64_t of_cycle = of_era * 365 + of_era / 4 - of_era / 100 + of_year;
    return (uint64_t)(era * 146097 + (int64_t)of_cycle - 719468);
}

static void wall_clock(struct efi_system *system) {
    struct efi_time time;
    if (system->runtime == NULL ||
        system->runtime->get_time(&time, NULL) != EFI_SUCCESS ||
        time.year < 1970 || time.month < 1 || time.month > 12)
        return;
    boot.epoch_counter = read_sysreg(cntvct_el0);
    int64_t seconds =
        (int64_t)days_from_civil(time.year, time.month, time.day) * 86400 +
        time.hour * 3600 + time.minute * 60 + time.second;
    /* 2047 means local time of unknown offset; treat it as UTC. */
    if (time.zone != 2047)
        seconds += (int64_t)time.zone * 60;
    boot.epoch = seconds > 0 ? (uint64_t)seconds : 0;
}

static bool mapped_type(uint32_t type) {
    return (type >= EFI_LOADER_CODE && type <= EFI_CONVENTIONAL) ||
           type == EFI_ACPI_RECLAIM || type == EFI_ACPI_NVS ||
           type == EFI_PERSISTENT;
}
static bool usable_type(uint32_t type) {
    return (type >= EFI_LOADER_CODE && type <= EFI_BOOT_DATA) ||
           type == EFI_CONVENTIONAL;
}

enum region_class { REGION_MAPPED, REGION_USABLE, REGION_FIRMWARE };

static bool region_wanted(uint32_t type, enum region_class class) {
    if (class == REGION_USABLE)
        return usable_type(type);
    if (class == REGION_FIRMWARE)
        return mapped_type(type) && !usable_type(type);
    return mapped_type(type);
}

/* Sort and merge the entries of one class into `ranges`. */
static size_t collect(const uint8_t *map, uint64_t size, uint64_t stride,
                      enum region_class class, struct boot_region *ranges,
                      size_t capacity) {
    size_t count = 0;
    for (uint64_t offset = 0; offset + stride <= size; offset += stride) {
        const struct efi_memory_descriptor *entry =
            (const void *)(map + offset);
        if (!region_wanted(entry->type, class) ||
            (entry->attributes & EFI_MEMORY_WB) == 0 || entry->pages == 0 ||
            entry->physical >= PHYSICAL_LIMIT)
            continue;
        struct boot_region region = {entry->physical, entry->pages * PAGE_SIZE};
        size_t position = count;
        while (position > 0 && ranges[position - 1].base > region.base)
            --position;
        if (count == capacity)
            return SIZE_MAX;
        memmove(&ranges[position + 1], &ranges[position],
                (count - position) * sizeof(*ranges));
        ranges[position] = region;
        ++count;
    }
    size_t merged = 0;
    for (size_t index = 0; index < count; ++index) {
        if (merged != 0 && ranges[merged - 1].base + ranges[merged - 1].size ==
                               ranges[index].base)
            ranges[merged - 1].size += ranges[index].size;
        else
            ranges[merged++] = ranges[index];
    }
    return merged;
}

static uint64_t translation_control(void) {
    uint64_t features = read_sysreg(id_aa64mmfr0_el1);
    uint64_t physical_range = MIN(features & 15, UINT64_C(5));
    uint64_t control = 16 | (UINT64_C(1) << 8) | (UINT64_C(1) << 10) |
                       (UINT64_C(3) << 12) | (UINT64_C(16) << 16) |
                       (UINT64_C(1) << 24) | (UINT64_C(1) << 26) |
                       (UINT64_C(3) << 28) | (UINT64_C(2) << 30) |
                       (physical_range << 32) | (UINT64_C(1) << 37);
    if (((features >> 4) & 15) == 2)
        control |= UINT64_C(1) << 36;
    return control;
}

static efi_status build_tables(struct efi_system *system, const uint8_t *map,
                               uint64_t size, uint64_t stride) {
    struct boot_region ranges[MAP_RANGES];
    pool_used = 0;
    aarch64_boot_ttbr0 = pool_alloc();
    aarch64_boot_ttbr1 = pool_alloc();
    size_t count =
        collect(map, size, stride, REGION_MAPPED, ranges, MAP_RANGES);
    if (count == SIZE_MAX)
        return fail(system, u"memory map too fragmented");
    for (size_t index = 0; index < count; ++index)
        if (!boot_map(aarch64_boot_ttbr1,
                      ranges[index].base + KERNEL_DIRECT_BASE,
                      ranges[index].base, ranges[index].size, BOOT_NORMAL))
            return fail(system, u"boot page table pool exhausted");
    extern char _image_start[], _image_end[];
    uint64_t image = ALIGN_DOWN((uintptr_t)_image_start, PAGE_SIZE);
    uint64_t length = ALIGN_UP((uintptr_t)_image_end, PAGE_SIZE) - image;
    if (!boot_map(aarch64_boot_ttbr0, image, image, length,
                  BOOT_NORMAL | AARCH64_PTE_NOT_GLOBAL))
        return fail(system, u"boot page table pool exhausted");
    count = collect(map, size, stride, REGION_USABLE, ranges, MAP_RANGES);
    if (count == SIZE_MAX)
        return fail(system, u"memory map too fragmented");
    boot.memory_count = MIN(count, (size_t)BOOT_MAX_REGIONS);
    memcpy(boot.memory, ranges, boot.memory_count * sizeof(*ranges));
    /* Firmware tables the kernel keeps reading: mapped, never allocated. */
    count = collect(map, size, stride, REGION_FIRMWARE, ranges, MAP_RANGES);
    if (count == SIZE_MAX)
        return fail(system, u"memory map too fragmented");
    boot.reserved_count = MIN(count, (size_t)BOOT_MAX_REGIONS);
    memcpy(boot.reserved, ranges, boot.reserved_count * sizeof(*ranges));
    return EFI_SUCCESS;
}

struct rela {
    uint64_t offset;
    uint64_t info;
    int64_t addend;
};

static bool relocations_valid(void) {
    extern const struct rela __rela_start[], __rela_end[];
    extern char _image_start[], _text_end[];
    /* Only R_AARCH64_RELATIVE, and only outside the read-only text. */
    uint64_t writable = (uintptr_t)_text_end - (uintptr_t)_image_start;
    for (const struct rela *entry = __rela_start; entry < __rela_end; ++entry)
        if (entry->info != 1027 || entry->offset < writable)
            return false;
    return true;
}

static void relocate(void) {
    extern const struct rela __rela_start[], __rela_end[];
    extern char _image_start[];
    uint64_t base = (uintptr_t)_image_start;
    for (const struct rela *entry = __rela_start; entry < __rela_end; ++entry)
        *(uint64_t *)(uintptr_t)(base + entry->offset) =
            base + KERNEL_DIRECT_BASE + (uint64_t)entry->addend;
}

efi_status aarch64_efi_main(efi_handle image, struct efi_system *system) {
    extern char _image_start[], _image_end[];
    print(system, u"Aether: starting\r\n");
    if (!relocations_valid())
        return fail(system, u"image has unexpected relocations");
    boot.image_base = (uintptr_t)_image_start;
    command_line(system, image);
    configuration_tables(system);
    if (boot.rsdp == 0 && boot.dtb == 0)
        return fail(system, u"no ACPI tables and no device tree");
    framebuffer(system);
    initrd(system);
    wall_clock(system);
    aarch64_boot_tcr = translation_control();
    uint8_t *map = NULL;
    for (unsigned int attempt = 0; attempt < 8; ++attempt) {
        uint64_t size = 0, key, stride;
        uint32_t version;
        (void)system->boot->get_memory_map(&size, NULL, &key, &stride,
                                           &version);
        if (map != NULL)
            (void)system->boot->free_pool(map);
        size += 8 * stride;
        if (system->boot->allocate_pool(EFI_LOADER_DATA, size, (void **)&map) !=
            EFI_SUCCESS)
            return fail(system, u"cannot allocate the memory map");
        if (system->boot->get_memory_map(&size, (void *)map, &key, &stride,
                                         &version) != EFI_SUCCESS)
            continue;
        efi_status status = build_tables(system, map, size, stride);
        if (status != EFI_SUCCESS)
            return status;
        if (system->boot->exit_boot_services(image, key) != EFI_SUCCESS)
            continue;
        /* Boot services are gone: no more calls into the firmware. */
        relocate();
        aarch64_cache_clean_invalidate(
            _image_start, (uintptr_t)_image_end - (uintptr_t)_image_start);
        aarch64_efi_enter((uintptr_t)&boot);
    }
    return fail(system, u"ExitBootServices kept failing");
}
