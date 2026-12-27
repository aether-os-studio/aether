#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/gpu/simple/device.c"

static struct aether_framebuffer_info framebuffer;
static uint8_t boot_pixels[8192] __attribute__((aligned(4096)));
static uint32_t backing[1024] __attribute__((aligned(4096)));
static size_t allocations, maps, handles, completions;
static bool fail_alloc, fail_open, fail_map, fail_unmap;

int aether_log_print(enum aether_log_level level, const char *message,
                     size_t length) {
    assert(level == AETHER_LOG_INFO && message != NULL && length != 0);
    return AETHER_OK;
}

void *ucalloc(size_t count, size_t size) {
    if (fail_alloc)
        return NULL;
    void *memory = calloc(count, size);
    assert(memory != NULL);
    ++allocations;
    return memory;
}

void ufree(void *memory) {
    if (memory != NULL) {
        assert(allocations != 0);
        --allocations;
        free(memory);
    }
}

int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *buffer,
                               size_t capacity) {
    assert(offset == 0);
    if (selector == AETHER_INFO_FRAMEBUFFER) {
        assert(capacity == sizeof(framebuffer));
        memcpy(buffer, &framebuffer, capacity);
    } else {
        assert(selector == AETHER_INFO_BASIC);
        assert(capacity == sizeof(struct aether_kernel_info));
        struct aether_kernel_info info = {.page_size = 4096};
        memcpy(buffer, &info, capacity);
    }
    return (int64_t)capacity;
}

int64_t aether_device_open(aether_handle_t authority, uint32_t index) {
    assert(authority == 1 && index == 2);
    if (fail_open)
        return AETHER_DENIED;
    ++handles;
    return 10;
}

int aether_destroy_handle(aether_handle_t handle) {
    assert(handle == 10 && handles == 1);
    --handles;
    return AETHER_OK;
}

int64_t aether_memory_create(size_t size, uint32_t protections) {
    assert(size == sizeof(backing));
    assert(protections == (AETHER_PROT_READ | AETHER_PROT_WRITE));
    return 20;
}

int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       size_t offset, size_t size, uint32_t protections) {
    assert(space == 0 && offset == 0 && size == 4096);
    assert(protections == (memory == 10 ? AETHER_PROT_READ | AETHER_PROT_WRITE
                                        : AETHER_PROT_READ));
    if (fail_map)
        return AETHER_NO_MEMORY;
    ++maps;
    return (intptr_t)(memory == 10 ? (void *)boot_pixels : (void *)backing);
}

int aether_unmap(aether_handle_t space, uint64_t address, size_t size) {
    assert(space == 0 && size == 4096 && maps != 0);
    assert(address == (uintptr_t)boot_pixels || address == (uintptr_t)backing);
    if (fail_unmap)
        return AETHER_BUSY;
    --maps;
    return AETHER_OK;
}

static void completed(void *context, int status) {
    assert(context == &completions && status == AETHER_OK);
    ++completions;
}

static struct aether_device_info device_info(void) {
    return (struct aether_device_info){.kind = AETHER_DEVICE_FRAMEBUFFER,
                                       .resource = AETHER_DEVICE_RESOURCE_MMIO,
                                       .address = framebuffer.address,
                                       .size = framebuffer.size,
                                       .index = 2};
}

static void failures(void) {
    struct display_device device = {0};
    struct aether_device_info info = device_info();
    assert(simple_display_open(NULL, 1, &info) == AETHER_INVALID);
    info.kind = AETHER_DEVICE_PCI_BAR;
    assert(simple_display_open(&device, 1, &info) == AETHER_NOT_FOUND);
    info = device_info();
    ++info.address;
    assert(simple_display_open(&device, 1, &info) == AETHER_INVALID);
    info = device_info();
    fail_alloc = true;
    assert(simple_display_open(&device, 1, &info) == AETHER_NO_MEMORY);
    fail_alloc = false;
    fail_open = true;
    assert(simple_display_open(&device, 1, &info) == AETHER_DENIED);
    fail_open = false;
    fail_map = true;
    assert(simple_display_open(&device, 1, &info) == AETHER_NO_MEMORY);
    fail_map = false;
    assert(allocations == 0 && maps == 0 && handles == 0);
}

static uint32_t pixel_at(size_t x, size_t y) {
    unsigned int bytes = (framebuffer.bits_per_pixel + 7U) / 8U;
    const uint8_t *pixel = boot_pixels + (framebuffer.address & 4095U) +
                           y * framebuffer.stride + x * bytes;
    uint32_t value = 0;
    for (unsigned int byte = 0; byte < bytes; ++byte)
        value |= (uint32_t)pixel[byte] << (byte * 8U);
    return value;
}

static void drawing(uint32_t red, uint32_t green, uint32_t blue) {
    size_t origin = framebuffer.address & 4095U;
    memset(boot_pixels, 0xa5, sizeof(boot_pixels));
    backing[0] = 0xff0000;
    backing[1] = 0x00ff00;
    backing[2] = 0x0000ff;
    backing[3] = 0xffffff;
    backing[4] = 0;
    backing[5] = 0xff0000;
    struct aether_device_info info = device_info();
    struct display_device device = {0};
    assert(simple_display_open(&device, 1, &info) == AETHER_OK);
    assert(device.info.boot_framebuffer && !device.info.renderer.present);
    struct display_mode mode;
    const struct display_device_ops *ops = device.ops;
    void *state = device.state;
    assert(ops->mode(state, 0, &mode) == AETHER_OK);
    assert(mode.enabled && mode.width == 5 && mode.height == 4);
    assert(ops->memory(state, 4096, false) == 20);
    assert(ops->memory(state, 4096, true) == AETHER_NOT_SUPPORTED);
    assert(ops->create_2d(state, 1, AETHER_DISPLAY_FORMAT_XRGB8888, 3, 2) ==
           AETHER_OK);
    assert(ops->create_2d(state, 1, AETHER_DISPLAY_FORMAT_XRGB8888, 3, 2) ==
           AETHER_EXISTS);
    assert(ops->backing(state, 1, 0, 20, 4096) == AETHER_OK);
    assert(ops->backing(state, 1, 0, 20, 4096) == AETHER_EXISTS);
    struct display_rect full = {0, 0, 3, 2};
    assert(ops->upload(state, 1, &full, 0, completed, &completions) ==
           AETHER_OK);
    assert(ops->scanout(state, 0, 1, &full, completed, &completions) ==
           AETHER_OK);
    assert(pixel_at(0, 0) == red && pixel_at(1, 0) == green &&
           pixel_at(2, 0) == blue);
    assert(pixel_at(1, 1) == 0 && pixel_at(2, 1) == red);
    /* The rest of the screen is blank rather than whatever was left on it. */
    assert(pixel_at(3, 0) == 0 && pixel_at(4, 1) == 0);
    assert(pixel_at(0, 2) == 0 && pixel_at(4, 3) == 0);
    if (origin != 0)
        assert(boot_pixels[origin - 1] == 0xa5);
    assert(boot_pixels[origin + framebuffer.stride - 1] == 0xa5);
    assert(completions == 0 && ops->pending(state));
    assert(ops->poll(state) == AETHER_OK && completions == 2);
    assert(!ops->pending(state));
    struct display_rect dirty = {1, 0, 1, 1};
    backing[0] = backing[1] = 0x0000ff;
    assert(ops->upload(state, 1, &dirty, 0, NULL, NULL) == AETHER_INVALID);
    assert(ops->upload(state, 1, &dirty, 4, NULL, NULL) == AETHER_OK);
    assert(ops->flush(state, 1, &dirty, NULL, NULL) == AETHER_OK);
    assert(pixel_at(0, 0) == red && pixel_at(1, 0) == blue);
    struct display_rect crop = {1, 0, 2, 2};
    assert(ops->scanout(state, 0, 1, &crop, NULL, NULL) == AETHER_OK);
    assert(pixel_at(0, 0) == blue && pixel_at(1, 1) == red);
    uint32_t previous = pixel_at(0, 0);
    assert(ops->boot_access(state, false) == AETHER_OK);
    assert(ops->boot_access(state, false) == AETHER_OK);
    backing[1] ^= 0x00ffffffU;
    assert(ops->flush(state, 1, &crop, NULL, NULL) == AETHER_OK);
    assert(pixel_at(0, 0) == previous);
    /* Whoever had the screen meanwhile left their own pixels on it. */
    memset(boot_pixels + origin + 3U * framebuffer.stride, 0x5a,
           framebuffer.stride);
    assert(ops->boot_access(state, true) == AETHER_OK);
    assert(pixel_at(0, 0) != previous);
    assert(pixel_at(0, 3) == 0);
    assert(ops->boot_access(state, true) == AETHER_OK);
    /* A console that arrives during a suspension, however late, is on the
     * screen as soon as the suspension ends. */
    assert(ops->boot_access(state, false) == AETHER_OK);
    memset(boot_pixels + origin, 0x5a, 4U * framebuffer.stride);
    uint32_t stale = pixel_at(0, 0);
    assert(ops->scanout(state, 0, 1, &full, NULL, NULL) == AETHER_OK);
    assert(pixel_at(0, 0) == stale && pixel_at(4, 3) == stale);
    assert(ops->boot_access(state, true) == AETHER_OK);
    assert(pixel_at(0, 0) == blue && pixel_at(4, 3) == 0);
    struct display_rect invalid = {UINT32_MAX, 0, 3, 2};
    assert(ops->flush(state, 1, &invalid, NULL, NULL) == AETHER_INVALID);
    fail_alloc = true;
    assert(ops->flush(state, 1, &full, completed, &completions) ==
           AETHER_NO_MEMORY);
    fail_alloc = false;
    for (uint32_t id = 2; id <= 100; ++id)
        assert(ops->create_2d(state, id, AETHER_DISPLAY_FORMAT_XRGB8888, 1,
                              1) == AETHER_OK);
    fail_unmap = true;
    assert(ops->destroy(state, 1) == AETHER_BUSY);
    fail_unmap = false;
    assert(ops->destroy(state, 1) == AETHER_OK);
    assert(ops->destroy(state, 1) == AETHER_NOT_FOUND);
    assert(ops->create_2d(state, 1, AETHER_DISPLAY_FORMAT_XBGR8888, 3, 2) ==
           AETHER_OK);
    assert(ops->backing(state, 1, 0, 20, 4096) == AETHER_OK);
    assert(ops->scanout(state, 0, 1, &full, completed, &completions) ==
           AETHER_OK);
    assert(pixel_at(0, 0) == red);
    ops->stop(state);
    assert(completions == 3 && maps == 0 && handles == 0 && allocations == 0);
    completions = 0;
}

int main(void) {
    framebuffer = (struct aether_framebuffer_info){
        .address = 0xe0000003,
        .size = 96,
        .width = 5,
        .height = 4,
        .stride = 24,
        .bits_per_pixel = 32,
        .red_size = 8,
        .red_shift = 16,
        .green_size = 8,
        .green_shift = 8,
        .blue_size = 8,
    };
    failures();
    drawing(0xff0000, 0xff00, 0xff);
    framebuffer.address = 0xe0000000;
    drawing(0xff0000, 0xff00, 0xff);
    framebuffer.address = 0xe0000003;
    framebuffer.bits_per_pixel = 24;
    drawing(0xff0000, 0xff00, 0xff);
    framebuffer.bits_per_pixel = 16;
    framebuffer.red_size = 5;
    framebuffer.red_shift = 11;
    framebuffer.green_size = 6;
    framebuffer.green_shift = 5;
    framebuffer.blue_size = 5;
    drawing(0xf800, 0x7e0, 0x1f);
    puts(
        "simple: framebuffer conversion, clipping and resource cleanup passed");
    return 0;
}
