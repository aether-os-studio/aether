#pragma once

struct aether_bootstrap;
struct lkl_host_operations;

int lcompat_firmware_host(const struct aether_bootstrap *boot,
                          struct lkl_host_operations *operations);
void lcompat_firmware_host_close(void);
