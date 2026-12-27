#ifndef AETHER_IMAGE_H
#define AETHER_IMAGE_H

#include <aether/types.h>
#include <stddef.h>

struct aether_image {
    const uint8_t *data;
    size_t size;
    uint64_t entry;
    uint64_t headers;
    uint16_t header_count;
    uint8_t object_class;
    uint64_t program_headers;
    /* File extent of PT_DYNAMIC and memory extent of PT_GNU_RELRO. */
    uint64_t dynamic_offset, dynamic_size;
    uint64_t relro, relro_size;
    uint64_t start;
    uint64_t end;
};

struct aether_image_segment {
    uint64_t address;
    uint64_t offset;
    uint64_t file_size;
    uint64_t memory_size;
    uint32_t protections;
};

int aether_image_open(struct aether_image *image, const void *data, size_t size,
                      uint16_t machine, uint8_t object_class,
                      uint64_t page_size, uint64_t user_limit);
/* Validate a position-independent executable or shared object for the
 * userspace linker. The kernel bootstrap remains static-only. */
int aether_image_dynamic(struct aether_image *image, const void *data,
                         size_t size, uint16_t machine, uint8_t object_class,
                         uint64_t page_size, uint64_t user_limit,
                         _Bool library);
int aether_image_segment(const struct aether_image *image, size_t index,
                         struct aether_image_segment *segment);
#endif
