#include <aether/syscall.h>
#include <errno.h>
#include <port-ipc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef SERVER
#include <wayland-server.h>
#else
#include <wayland-client.h>
#include <pthread.h>
#include <poll.h>
#endif

#define FRAMES 71U
#define FIRST 0x80234567U

static void check(bool ok, int line) {
    if (ok)
        return;
    char text[96];
    int n = snprintf(text, sizeof(text), "wayland: failed at line %d, errno %d",
                     line, errno);
    (void)aether_log_print(AETHER_LOG_ERROR, text, (size_t)n);
    _exit(1);
}
#define CHECK(value) check(!!(value), __LINE__)

#ifdef SERVER
static uint32_t committed;
static struct wl_resource *pending;

static void destroy(struct wl_client *client, struct wl_resource *surface) {
    (void)client;
    wl_resource_destroy(surface);
}

static void attach(struct wl_client *client, struct wl_resource *surface,
                   struct wl_resource *buffer, int32_t x, int32_t y) {
    (void)client;
    (void)surface;
    CHECK(!pending && buffer && !x && !y);
    pending = buffer;
}

static void damage(struct wl_client *client, struct wl_resource *surface,
                   int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    (void)surface;
    CHECK(!x && !y && width == 1 && height == 1);
}

static void commit(struct wl_client *client, struct wl_resource *surface) {
    (void)client;
    (void)surface;
    struct wl_shm_buffer *b = wl_shm_buffer_get(pending);
    CHECK(b && wl_shm_buffer_get_height(b) == 1 &&
          wl_shm_buffer_get_width(b) == 1);
    wl_shm_buffer_begin_access(b);
    uint32_t *data = wl_shm_buffer_get_data(b);
    CHECK(*data == FIRST + committed++);
    *data ^= UINT32_MAX;
    wl_shm_buffer_end_access(b);
    wl_buffer_send_release(pending);
    pending = NULL;
}

static void create_surface(struct wl_client *client,
                           struct wl_resource *compositor, uint32_t id) {
    (void)compositor;
    static const struct wl_surface_interface impl = {.destroy = destroy,
                                                     .attach = attach,
                                                     .damage = damage,
                                                     .commit = commit};
    struct wl_resource *surface =
        wl_resource_create(client, &wl_surface_interface, 1, id);
    CHECK(surface);
    wl_resource_set_implementation(surface, &impl, NULL, NULL);
}

static void bind_compositor(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
    (void)data;
    CHECK(version == 1);
    static const struct wl_compositor_interface impl = {.create_surface =
                                                            create_surface};
    struct wl_resource *compositor =
        wl_resource_create(client, &wl_compositor_interface, 1, id);
    CHECK(compositor);
    wl_resource_set_implementation(compositor, &impl, NULL, NULL);
}

static void run(void) {
    struct wl_display *display = wl_display_create();
    CHECK(display);
    CHECK(wl_display_init_shm(display) == 0);
    CHECK(wl_global_create(display, &wl_compositor_interface, 1, NULL,
                           bind_compositor));
    const char *name = wl_display_add_socket_auto(display);
    CHECK(name && !strcmp(name, "wayland-0"));
    wl_display_run(display);
    wl_display_destroy_clients(display);
    wl_display_destroy(display);
}
#else
static struct wl_shm *shm;
static struct wl_compositor *compositor;
static uint32_t released;

static void global(void *data, struct wl_registry *registry, uint32_t id,
                   const char *name, uint32_t version) {
    (void)data;
    (void)version;
    if (!strcmp(name, "wl_shm"))
        shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    if (!strcmp(name, "wl_compositor"))
        compositor =
            wl_registry_bind(registry, id, &wl_compositor_interface, 1);
}

static void release(void *data, struct wl_buffer *buffer) {
    uint32_t *pixel = data;
    CHECK(*pixel == ~(FIRST + released++));
    CHECK(!munmap(data, sizeof(*pixel)));
    wl_buffer_destroy(buffer);
}

static void *wake_reader(void *arg) {
    errno = EBUSY;
    uint64_t count = 7;
    CHECK(write(*(int *)arg, &count, sizeof(count)) == sizeof(count));
    return errno == EBUSY ? arg : NULL;
}

static void check_wakeup(void) {
    int fd = port_event_create(false, true);
    CHECK(fd >= 0);
    int timer = port_timer_create(CLOCK_MONOTONIC);
    CHECK(timer >= 0);
    struct itimerspec limit = {.it_value.tv_sec = 3};
    CHECK(port_timer_set(timer, false, &limit, NULL) == 0);
    struct pollfd fds[] = {{fd, POLLIN, 0}, {timer, POLLIN, 0}};
    pthread_t worker;
    errno = EDOM;
    int result = pthread_create(&worker, NULL, wake_reader, &fd);
    CHECK(!result && errno == EDOM);
    CHECK(poll(fds, 2, -1) == 1 && fds[0].revents == POLLIN);
    uint64_t count;
    CHECK(read(fd, &count, sizeof(count)) == sizeof(count) && count == 7);
    void *ret = NULL;
    CHECK(!pthread_join(worker, &ret) && ret == &fd);
    limit.it_value = (struct timespec){.tv_nsec = 1000000};
    CHECK(port_timer_set(timer, false, &limit, NULL) == 0);
    CHECK(poll(fds, 2, 2000) == 1 && fds[1].revents == POLLIN);
    CHECK(read(timer, &count, sizeof(count)) == sizeof(count) && count == 1);
    CHECK(!close(timer) && !close(fd));
}

static void run(void) {
    check_wakeup();
    static const struct wl_registry_listener globals = {.global = global};
    static const struct wl_buffer_listener buffers = {.release = release};
    struct wl_display *display = wl_display_connect(NULL);
    CHECK(display);
    struct wl_registry *registry = wl_display_get_registry(display);
    CHECK(wl_registry_add_listener(registry, &globals, NULL) == 0);
    CHECK(wl_display_roundtrip(display) >= 0 && shm && compositor);
    struct wl_surface *surface = wl_compositor_create_surface(compositor);
    CHECK(surface);
    for (uint32_t i = 0; i < FRAMES; ++i) {
        int fd = port_memory_create(sizeof(uint32_t));
        CHECK(fd >= 0);
        uint32_t *pixel = mmap(NULL, sizeof(*pixel), PROT_READ | PROT_WRITE,
                               MAP_SHARED, fd, 0);
        CHECK(pixel != MAP_FAILED);
        *pixel = FIRST + i;
        struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 4);
        CHECK(pool && !close(fd));
        struct wl_buffer *buffer =
            wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
        CHECK(buffer && wl_buffer_add_listener(buffer, &buffers, pixel) == 0);
        wl_shm_pool_destroy(pool);
        /* Follow a batch of 24-byte damage requests with a 20-byte attach.
         * Vary the alignment across ring wraps and descriptor transfers. */
        for (unsigned j = 0; j < WL_MAX_MESSAGE_SIZE / 24 + i; ++j)
            wl_surface_damage(surface, 0, 0, 1, 1);
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_commit(surface);
    }
    CHECK(wl_display_roundtrip(display) >= 0 && released == FRAMES);
    wl_surface_destroy(surface);
    wl_shm_destroy(shm);
    wl_compositor_destroy(compositor);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    const char success[] = "wayland: ordered IPC and shared buffers passed";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
}
#endif

int port_main(int argc, char **argv, char **envp) {
    (void)argc;
    (void)argv;
    (void)envp;
    run();
    return 0;
}
