#ifndef AETHER_BOOT_H
#define AETHER_BOOT_H

#include <aether/types.h>

#define AETHER_BOOT_VERSION 2U

struct aether_bootstrap {
    uint32_t version;
    uint32_t size;
    aether_handle_t self;
    aether_handle_t initramfs;
    uint64_t initramfs_size;
    aether_handle_t endpoint;
    aether_handle_t devices;
    aether_handle_t posix;
    uint32_t argument_count;
    uint32_t environment_count;
    uint64_t argv;
    uint64_t envp;
    uint64_t auxv;
    aether_handle_t management;
};

/* The bootstrap the program was started with, for a library that was linked
 * into it and has no argument list of its own to have been handed it through.
 */
extern const struct aether_bootstrap *aether_entry_bootstrap_value;

const struct aether_bootstrap *aether_entry_bootstrap(void);

#endif
