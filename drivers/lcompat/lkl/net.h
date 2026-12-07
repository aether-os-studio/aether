#ifndef LCOMPAT_NET_H
#define LCOMPAT_NET_H

#include <aether/types.h>
#include <stdbool.h>

struct lcompat_net;
/* Publish Ethernet interfaces from the running library. Wireless-only mode
 * selects interfaces belonging to a wiphy. The caller pumps its physical bus
 * independently; Linux may sleep in the network thread while opening a NIC. */
int lcompat_net_start(aether_handle_t management, bool wireless_only,
                      struct lcompat_net **out);
void lcompat_net_stop(struct lcompat_net *net);

#endif
