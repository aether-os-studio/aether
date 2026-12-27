#ifndef AETHER_DRIVER_H
#define AETHER_DRIVER_H

#include <aether/types.h>

#define AETHER_DRIVER_VERSION 1U
#define AETHER_DTB_GET 1U

struct aether_driver_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t reserved;
    uint64_t size;
};

#endif
