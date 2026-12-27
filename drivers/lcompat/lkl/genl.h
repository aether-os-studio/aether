#ifndef LCOMPAT_GENL_H
#define LCOMPAT_GENL_H
#include <aether/types.h>
#include <linux/netlink.h>
#include <stdint.h>
struct wifi_relay;
int lcompat_wifi_family(int fd, struct nlmsghdr **description);
int wifi_relay_create(aether_handle_t management, struct wifi_relay **out);
int wifi_relay_map(struct wifi_relay *, uint32_t local, uint32_t host,
                   uint32_t phy, const char *name);
int wifi_relay_unmap(struct wifi_relay *, uint32_t local);
int wifi_relay_poll(struct wifi_relay *, uint32_t *mapped_host);
void wifi_relay_free(struct wifi_relay *);
#endif
