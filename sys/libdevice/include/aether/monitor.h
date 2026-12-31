#ifndef AETHER_MONITOR_H
#define AETHER_MONITOR_H

#include <aether/ambus.h>
#include <aether/libdevice.h>

/* One application object per live registration. The monitor owns the
 * endpoint until detach returns. Returning NULL from attach skips a device. */
typedef void *(*ambus_attach_fn)(void *context, const char *name,
                                 aether_handle_t endpoint);
typedef void (*ambus_detach_fn)(void *object);
/* Visit matching registrations without subscribing to hotplug. The borrowed
 * endpoint is valid during the callback. A nonzero result stops the walk. */
typedef int (*ambus_visit_fn)(void *context, const char *name,
                              aether_handle_t endpoint);
int ambus_visit(aether_handle_t bus, const char *prefix, ambus_visit_fn visit,
                void *context);

struct ambus_monitor {
    struct device_port notices;
    struct ambus_member *members;
    aether_handle_t bus;
    char prefix[AMBUS_NAME_SIZE];
    ambus_attach_fn attach;
    ambus_detach_fn detach;
    void *context;
};

int ambus_monitor_open(struct ambus_monitor *monitor, aether_handle_t bus,
                       const char *prefix, ambus_attach_fn attach,
                       ambus_detach_fn detach, void *context);
int ambus_monitor_refresh(struct ambus_monitor *monitor);
void ambus_monitor_close(struct ambus_monitor *monitor);

#endif
