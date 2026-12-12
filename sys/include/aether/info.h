#ifndef AETHER_INFO_H
#define AETHER_INFO_H

#include <stddef.h>
#include <stdint.h>

#define AETHER_INFO_ABI_VERSION 6U
#define AETHER_INFO_MAX_READ 65536U
#define AETHER_INFO_RANDOM_MAX 256U

/* What this system calls itself. */
#define AETHER_HOSTNAME "aether"

enum aether_info_selector {
    AETHER_INFO_BASIC,
    AETHER_INFO_DTB,
    AETHER_INFO_DEVICES,
    AETHER_INFO_RANDOM,
    AETHER_INFO_CMDLINE,
    /* The machine's log, read as /dev/kmsg is read. */
    AETHER_INFO_KMSG,
    /* Whether the log has a record at or after a sequence -- the question a
       readiness probe asks, and a call of its own for two reasons. */
    AETHER_INFO_KMSG_PENDING,
    AETHER_INFO_FRAMEBUFFER,
    /* One aether_cpu_info at a time, at index * sizeof(aether_cpu_info). */
    AETHER_INFO_CPU
};

/* The largest record the log hands back, so that a reader can size its buffer
 * without asking. */
#define AETHER_INFO_KMSG_MAX 640U

enum aether_firmware_source {
    AETHER_FIRMWARE_NONE,
    AETHER_FIRMWARE_DTB,
    AETHER_FIRMWARE_ACPI
};

struct aether_kernel_info {
    uint32_t abi_version;
    uint32_t page_size;
    uint32_t cpu_count;
    uint32_t online_cpu_count;
    uint64_t user_address_limit;
    uint64_t dtb_size;
    uint32_t firmware_source;
    uint32_t reserved;
    uint64_t firmware_size;
    /* How much memory there is, and how much of it is free now, in units of
     * `page_size`. */
    uint64_t total_pages;
    uint64_t available_pages;
};

#define AETHER_CPU_ONLINE 1U

struct aether_cpu_info {
    uint64_t hardware_id;
    uint32_t flags;
    uint32_t signature;
};

int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *buffer,
                               size_t capacity);

#endif
