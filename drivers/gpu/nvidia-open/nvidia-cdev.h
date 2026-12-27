#pragma once
#include <aether/types.h>
#include <stddef.h>

struct lcompat_pci;
int lcompat_nvidia_publish(aether_handle_t bus, struct lcompat_pci *pci,
                           size_t page_size, const char *slot);
