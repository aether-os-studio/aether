#ifndef AETHER_INPUT_SERVER_H
#define AETHER_INPUT_SERVER_H
#include <aether/input.h>
#include <aether/device-server.h>

/* One service per driver process. Devices may appear and disappear while
 * clients hold independent subscriptions. */
extern struct device_server input_server;
struct aether_bootstrap;
int input_start(const struct aether_bootstrap *boot, const char *name);
int input_add(const struct aether_input_device *description);
void input_remove(int index);
void input_emit(int index, uint16_t type, uint16_t code, int32_t value);
#endif
