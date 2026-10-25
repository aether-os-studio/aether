#ifndef AETHER_FRAMEBUFFER_H
#define AETHER_FRAMEBUFFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct aether_framebuffer_info {
    uint64_t address, size;
    uint32_t width, height, stride;
    uint8_t bits_per_pixel;
    uint8_t red_size, red_shift, green_size, green_shift, blue_size, blue_shift;
    uint8_t reserved;
};

static inline bool
aether_framebuffer_valid(const struct aether_framebuffer_info *fb) {
    if (fb == NULL || fb->address == 0 || fb->width == 0 || fb->height == 0 ||
        (fb->bits_per_pixel != 15 && fb->bits_per_pixel != 16 &&
         fb->bits_per_pixel != 24 && fb->bits_per_pixel != 32) ||
        fb->size > UINT64_MAX - fb->address ||
        (uint64_t)fb->width * ((fb->bits_per_pixel + 7U) / 8U) > fb->stride ||
        (uint64_t)fb->stride * fb->height > fb->size)
        return false;
    uint32_t mask = 0;
    const uint8_t sizes[] = {fb->red_size, fb->green_size, fb->blue_size};
    const uint8_t shifts[] = {fb->red_shift, fb->green_shift, fb->blue_shift};
    for (unsigned int index = 0; index < 3; ++index) {
        if (sizes[index] == 0 || sizes[index] > 16 ||
            (unsigned int)sizes[index] + shifts[index] > fb->bits_per_pixel)
            return false;
        uint32_t channel = ((UINT32_C(1) << sizes[index]) - 1) << shifts[index];
        if ((mask & channel) != 0)
            return false;
        mask |= channel;
    }
    return true;
}

#endif
