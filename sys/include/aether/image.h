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
    uint16_t type;
    uint8_t object_class;
    uint64_t program_headers;
    uint64_t load_bias;
    uint64_t start;
    uint64_t end;
    uint64_t alignment;
    const char *interpreter;
    uint64_t tls_offset;
    uint64_t tls_file_size;
    uint64_t tls_memory_size;
    uint64_t tls_alignment;
    uint64_t tls_address;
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
int aether_image_segment(const struct aether_image *image, size_t index,
                         struct aether_image_segment *segment);
int aether_image_open_abi(struct aether_image *image, const void *data,
                          size_t size, uint16_t machine, uint8_t object_class,
                          uint64_t page_size, uint64_t user_limit,
                          uint32_t abi);
int aether_image_place(struct aether_image *image, uint64_t minimum,
                       uint64_t limit);

#endif
