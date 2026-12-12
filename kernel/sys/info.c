#include <aether/info.h>
#include <kernel/info.h>
#include <kernel/address_space.h>
#include <kernel/cpu.h>
#include <kernel/device.h>
#include <kernel/log.h>
#include <kernel/page.h>

static struct aether_kernel_info basic;
static struct aether_framebuffer_info framebuffer;
static const uint8_t *device_tree;

static char command_line[BOOT_COMMAND_LINE_MAX + 1];
static size_t command_line_length;

static int64_t random_read(struct address_space *space, uint64_t offset,
                           uint64_t buffer, size_t capacity) {
    if (offset != 0 || capacity > AETHER_INFO_RANDOM_MAX)
        return AETHER_INVALID;
    uint8_t bytes[AETHER_INFO_RANDOM_MAX];
    int result = arch_random_read(bytes, capacity);
    if (result == AETHER_OK)
        result = address_space_write(space, buffer, bytes, capacity);
    volatile uint8_t *clear = bytes;
    for (size_t index = 0; index < sizeof(bytes); ++index)
        clear[index] = 0;
    return result == AETHER_OK ? (int64_t)capacity : result;
}

_Static_assert(sizeof(struct aether_kernel_info) == 64,
               "kernel information ABI");

_Static_assert(LOG_RECORD_MAX == AETHER_INFO_KMSG_MAX, "log record ABI");

void kernel_info_init(const struct boot_info *info) {
    memset(&basic, 0, sizeof(basic));
    memset(&framebuffer, 0, sizeof(framebuffer));
    device_tree = NULL;
    command_line[0] = 0;
    command_line_length = 0;
    basic.abi_version = AETHER_INFO_ABI_VERSION;
    basic.page_size = (uint32_t)PAGE_SIZE;
    basic.cpu_count = (uint32_t)cpu_count();
    for (size_t index = 0; index < cpu_count(); ++index) {
        if (atomic_load_explicit(&cpu_get(index)->state,
                                 memory_order_acquire) == CPU_ONLINE)
            ++basic.online_cpu_count;
    }
    basic.user_address_limit = USER_LIMIT;
    basic.total_pages = (uint64_t)page_total();
    basic.available_pages = (uint64_t)page_available();
    if (info == NULL)
        return;
    framebuffer = info->framebuffer;
    basic.firmware_source = (uint32_t)info->firmware.source;
    basic.firmware_size = info->firmware.size;
    if (info->firmware.source == BOOT_FIRMWARE_DTB) {
        basic.dtb_size = info->firmware.size;
        device_tree = info->firmware.data;
    }
    /* A bootloader that passed nothing leaves an empty line, which is what a
     * reader of /proc/cmdline sees on a machine booted without arguments: the
     * file is there and is empty, rather than absent. */
    if (info->command_line != NULL && info->command_line_size != 0) {
        size_t length =
            MIN(info->command_line_size, (size_t)BOOT_COMMAND_LINE_MAX);
        memcpy(command_line, info->command_line, length);
        command_line[length] = 0;
        command_line_length = length;
    }
}

/* The log, handed over one record at a time. */
static int64_t kmsg_read(struct address_space *space, uint64_t offset,
                         uint64_t buffer, size_t capacity) {
    char text[LOG_RECORD_MAX];
    uint64_t sequence = 0;
    size_t length = log_read(offset, text, sizeof(text), &sequence);
    if (length == 0)
        return 0;
    /* A record is not cut in half to fit: a reader given the front of a line
     * would take it for the whole of one, and the fields it names would be read
     * as though they had been written that way. */
    if (capacity < length)
        return AETHER_INVALID;
    int result = address_space_write(space, buffer, text, length);
    return result == AETHER_OK ? (int64_t)length : result;
}

int64_t kernel_info_read(struct address_space *space, uint64_t selector,
                         uint64_t offset, uint64_t buffer, size_t capacity) {
    const uint8_t *source;
    size_t size;
    /* What `AETHER_INFO_BASIC` is answered from, when the answer is not the
     * frozen one. */
    struct aether_kernel_info live;
    struct aether_cpu_info processor;
    switch (selector) {
    case AETHER_INFO_RANDOM:
        return random_read(space, offset, buffer, capacity);
    case AETHER_INFO_KMSG:
        return kmsg_read(space, offset, buffer, capacity);
    case AETHER_INFO_KMSG_PENDING:
        return log_pending(offset) ? 1 : 0;
    case AETHER_INFO_BASIC:
        /* `available_pages` is the one field of this structure that is not
         * fixed at boot, and a caller reads it to find out how much room there
         * is now rather than how much there was when the kernel started --
         * which is the whole of what makes it worth reading twice. */
        live = basic;
        live.available_pages = (uint64_t)page_available();
        source = (const void *)&live;
        size = sizeof(live);
        break;
    case AETHER_INFO_DTB:
        if (device_tree == NULL)
            return AETHER_NOT_FOUND;
        source = device_tree;
        size = (size_t)basic.dtb_size;
        break;
    case AETHER_INFO_CMDLINE:
        source = (const uint8_t *)command_line;
        size = command_line_length;
        break;
    case AETHER_INFO_DEVICES:
        source = (const void *)device_catalog(&size);
        break;
    case AETHER_INFO_CPU: {
        size = sizeof(processor);
        if (offset % size != 0 || offset / size > cpu_count())
            return AETHER_INVALID;
        if (offset / size == cpu_count())
            return 0;
        const struct cpu *cpu = cpu_get((size_t)(offset / size));
        bool online = atomic_load_explicit(&cpu->state, memory_order_acquire) ==
                      CPU_ONLINE;
        processor =
            (struct aether_cpu_info){.hardware_id = cpu->hardware_id,
                                     .flags = online ? AETHER_CPU_ONLINE : 0,
                                     .signature = online ? cpu->signature : 0};
        source = (const void *)&processor;
        offset = 0;
        break;
    }
    case AETHER_INFO_FRAMEBUFFER:
        if (!aether_framebuffer_valid(&framebuffer))
            return AETHER_NOT_FOUND;
        source = (const void *)&framebuffer;
        size = sizeof(framebuffer);
        break;
    default:
        return AETHER_NOT_SUPPORTED;
    }
    if (offset > size || capacity > AETHER_INFO_MAX_READ)
        return AETHER_INVALID;
    size_t remaining = size - (size_t)offset;
    if (capacity == 0)
        return (int64_t)remaining;
    size_t length = MIN(capacity, remaining);
    if (length == 0)
        return 0;
    int result =
        address_space_write(space, buffer, source + (size_t)offset, length);
    return result == AETHER_OK ? (int64_t)length : result;
}
