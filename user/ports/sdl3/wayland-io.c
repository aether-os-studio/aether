#include <poll.h>
#include <port-ipc.h>
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>
#include <wayland-client.h>

int sdl_wayland_dispatch(struct wl_display *display) {
    while (wl_display_prepare_read(display) < 0)
        if (wl_display_dispatch_pending(display) < 0)
            return -1;
    struct pollfd fd = {wl_display_get_fd(display), POLLIN, 0};
    if (wl_display_flush(display) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(display);
        return -1;
    }
    int count = poll(&fd, 1, 0);
    if (count > 0 && (fd.revents & POLLIN)) {
        if (wl_display_read_events(display) < 0)
            return -1;
        return wl_display_dispatch_pending(display);
    }
    wl_display_cancel_read(display);
    return count < 0 && errno == EINTR ? 0 : count ? -1 : 0;
}

void sdl_wayland_close(int fd) { close(fd); }

struct wl_buffer *sdl_wayland_buffer(struct wl_shm *shm, int width, int height,
                                     int pitch, uint32_t format,
                                     void **pixels) {
    int size = pitch * height;
    int fd = port_memory_create(size);
    if (fd < 0)
        return NULL;
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    struct wl_shm_pool *pool =
        data == MAP_FAILED ? NULL : wl_shm_create_pool(shm, fd, size);
    close(fd);
    struct wl_buffer *buffer = NULL;
    if (pool) {
        buffer =
            wl_shm_pool_create_buffer(pool, 0, width, height, pitch, format);
        wl_shm_pool_destroy(pool);
    }
    if (!buffer && data != MAP_FAILED)
        munmap(data, size);
    if (buffer)
        *pixels = data;
    return buffer;
}

void sdl_wayland_unmap(void *data, size_t size) { munmap(data, size); }
