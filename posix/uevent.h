#ifndef POSIX_UEVENT_H
#define POSIX_UEVENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* What the machine says when a device appears. */

struct posix_device;
struct posix_socket;

/* One device has appeared. Delivered to every socket listening for the
 * machine's events. */
int posix_uevent_network(uint32_t index, const char *action,
                         struct posix_socket *socket);
void posix_uevent_publish(const struct posix_device *device);
/* A network link came or went: announce it to the machine's listeners. */
void posix_uevent_link(bool removed, uint32_t index, const char *name);
int posix_uevent_bus(const char *bus, const char *relative,
                     const char *properties, const char *action,
                     struct posix_socket *socket);

/* Every device the machine already has, to one socket that has just asked. */
void posix_uevent_replay(struct posix_socket *socket);

/* One device announced again, saying that `action` happened to it rather than
 * that it appeared. */
int posix_uevent_action(uint64_t device, const char *action);

#endif
