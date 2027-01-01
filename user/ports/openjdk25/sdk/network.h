// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#ifndef OPENJDK_AETHER_NETWORK_H
#define OPENJDK_AETHER_NETWORK_H

#include <aether/net.h>
#include <aether/syscall.h>

int aether_network_request(struct aether_net_control *request, void *data,
                           size_t capacity, bool output);
int aether_network_wait(const struct aether_futex_wait *words, size_t count,
                        uint64_t deadline);
uint32_t aether_network_arm(struct aether_futex_wait *word);
void aether_network_notify(void);

#endif
