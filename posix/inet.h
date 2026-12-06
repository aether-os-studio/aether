#ifndef POSIX_INET_H
#define POSIX_INET_H
#include "state.h"
#include <aether/net.h>

struct posix_inet_socket;
struct posix_poll_state;
struct posix_poll_state *posix_inet_poll_source(struct posix_socket *);
void posix_inet_init(aether_handle_t bus, uint32_t page);
int64_t posix_inet_wifi_register(uint64_t owner, aether_handle_t requests);
/* Returns an owned snapshot; callers release it with ufree. */
size_t posix_inet_interfaces(struct aether_net_interface **interfaces);
int posix_inet_ioctl(struct posix_socket *, uint64_t request, void *bytes,
                     size_t size, size_t *actual);
int posix_inet_open(struct posix_socket *socket,
                    const struct posix_process *process);
bool posix_inet_wifi_phy(uint32_t index, uint32_t *phy);
bool posix_inet_wifi_observe(struct aether_queue_wait *wait);
int posix_inet_bind(struct posix_socket *, struct posix_process *, const void *,
                    size_t);
int posix_inet_connect(struct posix_socket *, const void *, size_t,
                       struct posix_process *, uint32_t);
int posix_inet_listen(struct posix_socket *, uint32_t,
                      const struct posix_process *);
int posix_inet_accept(struct posix_socket *, struct posix_process *, uint32_t,
                      uint32_t, uint32_t *, uint32_t *);
int posix_inet_address(const struct posix_socket *, bool, void *, size_t,
                       size_t *, bool *);
int posix_inet_shutdown(struct posix_socket *, uint32_t);
int posix_inet_setsockopt(struct posix_socket *, uint32_t, uint32_t,
                          const void *, size_t);
int posix_inet_getsockopt(struct posix_socket *, uint32_t, uint32_t, void *,
                          size_t, size_t *);
void posix_inet_close(struct posix_socket *);
bool posix_inet_pending(const struct posix_socket *);
bool posix_inet_ready(const struct posix_socket *, bool writing);
uint32_t posix_inet_events(const struct posix_socket *);
uint32_t posix_inet_ready_events(const struct posix_socket *);
void posix_inet_stamp(const struct posix_socket *, uint64_t *, uint64_t *);
int posix_inet_poll_state(struct posix_socket *, struct posix_process *,
                          struct aether_posix_control *);
bool posix_inet_connect_ready(const struct posix_socket *);
int posix_inet_message(struct posix_process *, struct aether_posix_control *,
                       aether_handle_t, const struct aether_completion *,
                       uint32_t, bool);
int posix_inet_send_memory(struct posix_socket *, aether_handle_t, uint64_t,
                           size_t, size_t *);
bool posix_inet_watching(void);
void posix_inet_observe(struct aether_queue_wait *);
bool posix_inet_poll(void);
#endif
