#include "device.h"

#include <aether/framebuffer.h>
#include <aether/info.h>
#include <aether/string.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

struct surface {
    struct surface *next;
    uint32_t id, format, width, height;
    uintptr_t pixels;
    size_t size;
};

struct completion {
    struct completion *next;
    display_complete complete;
    void *context;
};

struct simple_display {
    struct aether_framebuffer_info fb;
    aether_handle_t memory;
    uintptr_t mapping;
    size_t mapping_size;
    volatile uint8_t *pixels;
    struct surface *surfaces;
    struct surface *scanout;
    struct display_rect viewport;
    struct completion *head, *tail;
    bool suspended;
};

static struct surface *find_surface(struct simple_display *state, uint32_t id) {
    for (struct surface *surface = state->surfaces; surface != NULL;
         surface = surface->next)
        if (surface->id == id)
            return surface;
    return NULL;
}

static bool valid_rect(const struct surface *surface,
                       const struct display_rect *rect) {
    return surface != NULL && rect != NULL && rect->width != 0 &&
           rect->height != 0 && rect->x <= surface->width &&
           rect->width <= surface->width - rect->x &&
           rect->y <= surface->height &&
           rect->height <= surface->height - rect->y;
}

static int complete_later(struct simple_display *state,
                          display_complete complete, void *context) {
    if (complete == NULL)
        return AETHER_OK;
    struct completion *completion = ucalloc(1, sizeof(*completion));
    if (completion == NULL)
        return AETHER_NO_MEMORY;
    completion->complete = complete;
    completion->context = context;
    if (state->tail != NULL)
        state->tail->next = completion;
    else
        state->head = completion;
    state->tail = completion;
    return AETHER_OK;
}

static int simple_poll(void *opaque) {
    struct simple_display *state = opaque;
    while (state->head != NULL) {
        struct completion *completion = state->head;
        state->head = completion->next;
        if (state->head == NULL)
            state->tail = NULL;
        display_complete complete = completion->complete;
        void *context = completion->context;
        ufree(completion);
        complete(context, AETHER_OK);
    }
    return AETHER_OK;
}

static bool simple_pending(const void *opaque) {
    const struct simple_display *state = opaque;
    return state->head != NULL;
}

static void simple_stop(void *opaque) {
    struct simple_display *state = opaque;
    (void)simple_poll(state);
    while (state->surfaces != NULL) {
        struct surface *surface = state->surfaces;
        state->surfaces = surface->next;
        if (surface->pixels != 0)
            (void)aether_unmap(0, surface->pixels, surface->size);
        ufree(surface);
    }
    if (state->mapping != 0)
        (void)aether_unmap(0, state->mapping, state->mapping_size);
    if (state->memory != 0)
        (void)aether_destroy_handle(state->memory);
    ufree(state);
}

static int simple_mode(void *opaque, uint32_t output,
                       struct display_mode *mode) {
    struct simple_display *state = opaque;
    if (output != 0 || mode == NULL)
        return AETHER_INVALID;
    *mode = (struct display_mode){true, state->fb.width, state->fb.height};
    return AETHER_OK;
}

static int64_t simple_memory(void *opaque, size_t size, bool contiguous) {
    (void)opaque;
    if (contiguous)
        return AETHER_NOT_SUPPORTED;
    return aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
}

static int simple_create(void *opaque, uint32_t id, uint32_t format,
                         uint32_t width, uint32_t height) {
    struct simple_display *state = opaque;
    if (id == 0 || width == 0 || height == 0 || width > state->fb.width ||
        height > state->fb.height || width > UINT32_MAX / 4U ||
        (uint64_t)width * height > SIZE_MAX / 4U)
        return AETHER_INVALID;
    if (format != AETHER_DISPLAY_FORMAT_XRGB8888 &&
        format != AETHER_DISPLAY_FORMAT_ARGB8888 &&
        format != AETHER_DISPLAY_FORMAT_XBGR8888 &&
        format != AETHER_DISPLAY_FORMAT_ABGR8888)
        return AETHER_NOT_SUPPORTED;
    if (find_surface(state, id) != NULL)
        return AETHER_EXISTS;
    struct surface *surface = ucalloc(1, sizeof(*surface));
    if (surface == NULL)
        return AETHER_NO_MEMORY;
    *surface = (struct surface){.id = id,
                                .width = width,
                                .height = height,
                                .format = format,
                                .next = state->surfaces};
    state->surfaces = surface;
    return AETHER_OK;
}

static int simple_backing(void *opaque, uint32_t id, uint32_t context,
                          aether_handle_t memory, size_t size) {
    struct simple_display *state = opaque;
    struct surface *surface = find_surface(state, id);
    if (surface == NULL || memory == 0 || context != 0 ||
        size < (uint64_t)surface->width * surface->height * 4U)
        return AETHER_INVALID;
    if (surface->pixels != 0)
        return AETHER_EXISTS;
    int64_t mapping = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (mapping < 0)
        return (int)mapping;
    surface->pixels = (uintptr_t)mapping;
    surface->size = size;
    return AETHER_OK;
}

static int simple_destroy(void *opaque, uint32_t id) {
    struct simple_display *state = opaque;
    struct surface **link = &state->surfaces;
    while (*link != NULL && (*link)->id != id)
        link = &(*link)->next;
    if (*link == NULL)
        return AETHER_NOT_FOUND;
    struct surface *surface = *link;
    if (surface->pixels != 0) {
        int result = aether_unmap(0, surface->pixels, surface->size);
        if (result != AETHER_OK)
            return result;
    }
    if (state->scanout == surface)
        state->scanout = NULL;
    *link = surface->next;
    ufree(surface);
    return AETHER_OK;
}

static uint32_t channel(uint32_t value, uint8_t size, uint8_t shift) {
    return ((value * ((UINT32_C(1) << size) - 1U) + 127U) / 255U) << shift;
}

/* One store where the pixel allows it: a framebuffer is slow to write, and each
 * store of a mapping that does not combine them is a transaction on the bus. */
static void put_pixel(volatile uint8_t *destination, unsigned int bytes,
                      uint32_t native) {
    if (bytes == 4U && ((uintptr_t)destination & 3U) == 0) {
        *(volatile uint32_t *)(volatile void *)destination = native;
        return;
    }
    for (unsigned int byte = 0; byte < bytes; ++byte)
        destination[byte] = (uint8_t)(native >> (byte * 8U));
}

/* A frame can be smaller than the screen, and what is around it is otherwise
 * whatever was there last: the pattern of the self-check, or the firmware's. */
static void blank_margins(struct simple_display *state) {
    const struct display_rect *view = &state->viewport;
    unsigned int bytes = (state->fb.bits_per_pixel + 7U) / 8U;
    for (uint32_t row = 0; row < state->fb.height; ++row) {
        volatile uint8_t *line = state->pixels + (size_t)row * state->fb.stride;
        for (uint32_t column = row < view->height ? view->width : 0;
             column < state->fb.width; ++column)
            put_pixel(line + (size_t)column * bytes, bytes, 0);
    }
    atomic_thread_fence(memory_order_seq_cst);
}

static void copy_rect(struct simple_display *state,
                      const struct display_rect *rect) {
    if (state->suspended)
        return;
    struct surface *surface = state->scanout;
    const struct display_rect *view = &state->viewport;
    uint32_t x = rect->x > view->x ? rect->x : view->x;
    uint32_t y = rect->y > view->y ? rect->y : view->y;
    uint32_t right = rect->x + rect->width;
    uint32_t bottom = rect->y + rect->height;
    if (right > view->x + view->width)
        right = view->x + view->width;
    if (bottom > view->y + view->height)
        bottom = view->y + view->height;
    bool bgr = surface->format == AETHER_DISPLAY_FORMAT_XBGR8888 ||
               surface->format == AETHER_DISPLAY_FORMAT_ABGR8888;
    unsigned int bytes = (state->fb.bits_per_pixel + 7U) / 8U;
    for (uint32_t row = y; row < bottom; ++row) {
        const uint32_t *source =
            (const uint32_t *)surface->pixels + (size_t)row * surface->width;
        volatile uint8_t *destination =
            state->pixels + (size_t)(row - view->y) * state->fb.stride;
        for (uint32_t column = x; column < right; ++column) {
            uint32_t pixel = source[column];
            uint32_t red = (pixel >> (bgr ? 0 : 16)) & 255U;
            uint32_t green = (pixel >> 8) & 255U;
            uint32_t blue = (pixel >> (bgr ? 16 : 0)) & 255U;
            uint32_t native =
                channel(red, state->fb.red_size, state->fb.red_shift) |
                channel(green, state->fb.green_size, state->fb.green_shift) |
                channel(blue, state->fb.blue_size, state->fb.blue_shift);
            put_pixel(destination + (size_t)(column - view->x) * bytes, bytes,
                      native);
        }
    }
    atomic_thread_fence(memory_order_seq_cst);
}

static int simple_upload(void *opaque, uint32_t id,
                         const struct display_rect *rect, uint64_t offset,
                         display_complete complete, void *context) {
    struct simple_display *state = opaque;
    struct surface *surface = find_surface(state, id);
    if (!valid_rect(surface, rect) || surface->pixels == 0 ||
        offset != ((uint64_t)rect->y * surface->width + rect->x) * 4U)
        return AETHER_INVALID;
    return complete_later(state, complete, context);
}

static int simple_scanout(void *opaque, uint32_t output, uint32_t id,
                          const struct display_rect *rect,
                          display_complete complete, void *context) {
    struct simple_display *state = opaque;
    struct surface *surface = find_surface(state, id);
    if (output != 0 ||
        (id != 0 &&
         (!valid_rect(surface, rect) || surface->pixels == 0 ||
          rect->width > state->fb.width || rect->height > state->fb.height)))
        return AETHER_INVALID;
    int result = complete_later(state, complete, context);
    if (result != AETHER_OK)
        return result;
    state->scanout = surface;
    if (surface != NULL) {
        state->viewport = *rect;
        if (!state->suspended)
            blank_margins(state);
        copy_rect(state, rect);
    }
    return AETHER_OK;
}

static int simple_flush(void *opaque, uint32_t id,
                        const struct display_rect *rect,
                        display_complete complete, void *context) {
    struct simple_display *state = opaque;
    struct surface *surface = find_surface(state, id);
    if (!valid_rect(surface, rect) || surface->pixels == 0)
        return AETHER_INVALID;
    int result = complete_later(state, complete, context);
    if (result == AETHER_OK && state->scanout == surface)
        copy_rect(state, rect);
    return result;
}

static int simple_boot_access(void *opaque, bool enable) {
    struct simple_display *state = opaque;
    bool suspended = !enable;
    if (state->suspended != suspended) {
        state->suspended = suspended;
        if (enable && state->scanout != NULL && state->scanout->pixels != 0) {
            blank_margins(state);
            copy_rect(state, &state->viewport);
        }
    }
    return AETHER_OK;
}

static const struct display_device_ops simple_ops = {
    .poll = simple_poll,
    .pending = simple_pending,
    .stop = simple_stop,
    .boot_access = simple_boot_access,
    .mode = simple_mode,
    .memory = simple_memory,
    .create_2d = simple_create,
    .backing = simple_backing,
    .destroy = simple_destroy,
    .upload = simple_upload,
    .scanout = simple_scanout,
    .flush = simple_flush,
};

int simple_display_open(struct display_device *device,
                        aether_handle_t authority,
                        const struct aether_device_info *info) {
    if (device == NULL || info == NULL)
        return AETHER_INVALID;
    if (info->kind != AETHER_DEVICE_FRAMEBUFFER ||
        info->resource != AETHER_DEVICE_RESOURCE_MMIO)
        return AETHER_NOT_FOUND;
    struct aether_framebuffer_info fb;
    int64_t result =
        aether_get_kernel_info(AETHER_INFO_FRAMEBUFFER, 0, &fb, sizeof(fb));
    if (result != sizeof(fb))
        return result < 0 ? (int)result : AETHER_INVALID;
    if (!aether_framebuffer_valid(&fb) || fb.address != info->address ||
        fb.size != info->size || fb.width > UINT32_MAX / 4U)
        return AETHER_INVALID;
    struct aether_kernel_info basic;
    result =
        aether_get_kernel_info(AETHER_INFO_BASIC, 0, &basic, sizeof(basic));
    if (result != sizeof(basic) || basic.page_size == 0 ||
        (basic.page_size & (basic.page_size - 1U)) != 0)
        return result < 0 ? (int)result : AETHER_INVALID;
    uint64_t offset = fb.address & (basic.page_size - 1U);
    if (fb.size > SIZE_MAX - offset - (basic.page_size - 1U))
        return AETHER_INVALID;
    struct simple_display *state = ucalloc(1, sizeof(*state));
    if (state == NULL)
        return AETHER_NO_MEMORY;
    state->fb = fb;
    state->mapping_size = (size_t)(fb.size + offset + basic.page_size - 1U) &
                          ~(size_t)(basic.page_size - 1U);
    result = aether_device_open(authority, info->index);
    if (result < 0)
        goto fail;
    state->memory = (aether_handle_t)result;
    result = aether_map_any(0, state->memory, 0, state->mapping_size,
                            AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (result < 0)
        goto fail;
    state->mapping = (uintptr_t)result;
    state->pixels = (void *)(state->mapping + offset);
    *device = (struct display_device){
        .ops = &simple_ops,
        .state = state,
        .info = {
            .identity = {.name = "simple", .description = "Boot framebuffer"},
            .outputs = 1,
            .max_buffer_width = fb.width,
            .max_buffer_height = fb.height,
            .boot_framebuffer = true}};
    static const char ready[] =
        "simple: firmware framebuffer ready for early console output\n";
    (void)aether_log_print(AETHER_LOG_INFO, ready, sizeof(ready) - 1U);
    return AETHER_OK;
fail:
    simple_stop(state);
    return (int)result;
}
