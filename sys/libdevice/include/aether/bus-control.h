#ifndef AETHER_BUS_CONTROL_H
#define AETHER_BUS_CONTROL_H

#include <aether/libdevice.h>

#define BUS_CONTROL_SERVICE "bus/control"
#define BUS_CONTROL_PROTOCOL UINT32_C(0x42555301)
#define BUS_PASSWORD 1U
#define BUS_VIRTUAL UINT64_MAX

enum bus_control_method {
    BUS_NODE = DEVICE_FIRST_METHOD,
    BUS_DRIVER,
    BUS_LOAD,
};

#endif
