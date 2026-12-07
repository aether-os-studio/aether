#pragma once
#include <aether/types.h>
#include <stddef.h>
struct lcompat_pci;

typedef int (*lcompat_gpu_publish_fn)(aether_handle_t, struct lcompat_pci *,
                                      size_t, const char *);

struct aether_bootstrap;
int lcompat_gpu_run_with_memory(const struct aether_bootstrap *boot,
                                const char *slot, const char *parameters,
                                size_t working_set,
                                lcompat_gpu_publish_fn publish_devices);
