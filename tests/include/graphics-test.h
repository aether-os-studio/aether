#pragma once
#include <aether/syscall.h>
#include <stdio.h>
#include <unistd.h>

/* Long enough to cycle the submission queue, the DMA range and the images. */
enum { graphics_frames = 4096 };

static inline unsigned frame_color(unsigned frame) {
    return ((frame * 0x612141u) ^ 0x317845u) & 0xffffffu;
}

static inline void graphics_failure(const char *file, int line) {
    char text[128];
    int n =
        snprintf(text, sizeof(text), "graphics: failed at %s:%d", file, line);
    if (n > 0)
        (void)aether_log_print(AETHER_LOG_ERROR, text,
                               (size_t)n < sizeof(text) ? (size_t)n
                                                        : sizeof(text) - 1);
    _exit(1);
}
#define CHECK(expr)                                                            \
    do {                                                                       \
        if (!(expr))                                                           \
            graphics_failure(__FILE__, __LINE__);                              \
    } while (0)
