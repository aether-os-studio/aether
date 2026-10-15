#ifndef POSIX_DMABUF_H
#define POSIX_DMABUF_H

#include <aether/types.h>

struct posix_dmabuf;

void posix_dmabuf_init(aether_handle_t bus);
int posix_dmabuf_acquire(uint32_t minor, aether_handle_t memory,
                         uint64_t length, struct posix_dmabuf **lease);
void posix_dmabuf_release(struct posix_dmabuf *lease);

#endif
