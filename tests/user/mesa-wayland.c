#include "graphics-test.h"
#include <port-ipc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
static unsigned committed;
static struct wl_resource *pending;
static struct wl_compositor *compositor;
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
                   int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    (void)surface;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
static void frame(struct wl_client *client, struct wl_resource *surface,
                  uint32_t callback) {
    (void)surface;
    struct wl_resource *cb =
        wl_resource_create(client, &wl_callback_interface, 1, callback);
    CHECK(cb);
    wl_callback_send_done(cb, committed);
    wl_resource_destroy(cb);
}
static void commit(struct wl_client *client, struct wl_resource *surface) {
    (void)client;
    (void)surface;
    CHECK(pending);
    struct wl_shm_buffer *b = wl_shm_buffer_get(pending);
    CHECK(b);
    int w = wl_shm_buffer_get_width(b), h = wl_shm_buffer_get_height(b);
    unsigned index = committed++;
    if (index + 1 == graphics_frames)
        CHECK(w == 209 && h == 131);
    /* Releasing superseded frames without mapping them exercises both paths. */
    if (index % 97 == 0 || index == graphics_frames - 1) {
        int stride = wl_shm_buffer_get_stride(b);
        wl_shm_buffer_begin_access(b);
        uint32_t *pixels = wl_shm_buffer_get_data(b);
        unsigned p0 = pixels[1] & 0xffffff;
        unsigned p1 = pixels[(h - 2) * stride / 4 + w - 2] & 0xffffff;
        CHECK(p0 == frame_color(index) && p1 == frame_color(index));
        wl_shm_buffer_end_access(b);
    }
    wl_buffer_send_release(pending);
    pending = NULL;
}
static void create_surface(struct wl_client *client,
                           struct wl_resource *resource, uint32_t id) {
    (void)resource;
    static const struct wl_surface_interface impl = {.destroy = destroy,
                                                     .attach = attach,
                                                     .commit = commit,
                                                     .damage = damage,
                                                     .damage_buffer = damage,
                                                     .frame = frame};
    struct wl_resource *s =
        wl_resource_create(client, &wl_surface_interface, 4, id);
    CHECK(s);
    wl_resource_set_implementation(s, &impl, NULL, NULL);
}
static void bind_compositor(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
    (void)data;
    static const struct wl_compositor_interface impl = {.create_surface =
                                                            create_surface};
    struct wl_resource *s =
        wl_resource_create(client, &wl_compositor_interface, (int)version, id);
    CHECK(s);
    wl_resource_set_implementation(s, &impl, NULL, NULL);
}
static void *serve(void *data) {
    wl_display_run(data);
    return NULL;
}
static void global(void *data, struct wl_registry *reg, uint32_t id,
                   const char *name, uint32_t ver) {
    (void)data;
    if (!strcmp(name, "wl_compositor"))
        compositor = wl_registry_bind(reg, id, &wl_compositor_interface, ver);
}
int port_main(int argc, char **argv, char **env) {
    (void)env;
    (void)argc;
    (void)argv;
    struct wl_display *server = wl_display_create();
    CHECK(server);
    CHECK(!wl_display_init_shm(server));
    CHECK(wl_global_create(server, &wl_compositor_interface, 4, NULL,
                           bind_compositor));
    int fds[2];
    CHECK(!port_pair(fds));
    CHECK(wl_client_create(server, fds[0]));
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, serve, server));
    struct wl_display *client = wl_display_connect_to_fd(fds[1]);
    CHECK(client);
    struct wl_registry *reg = wl_display_get_registry(client);
    static const struct wl_registry_listener listener = {.global = global};
    CHECK(!wl_registry_add_listener(reg, &listener, NULL));
    CHECK(wl_display_roundtrip(client) >= 0 && compositor);
    struct wl_surface *surface = wl_compositor_create_surface(compositor);
    struct wl_egl_window *window = wl_egl_window_create(surface, 167, 87);
    CHECK(window);
    EGLDisplay d =
        eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, client, NULL);
    CHECK(d != EGL_NO_DISPLAY);
    CHECK(eglInitialize(d, NULL, NULL));
    CHECK(eglBindAPI(EGL_OPENGL_API));
    const EGLint attrs[] = {EGL_SURFACE_TYPE,
                            EGL_WINDOW_BIT,
                            EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_BIT,
                            EGL_RED_SIZE,
                            8,
                            EGL_GREEN_SIZE,
                            8,
                            EGL_BLUE_SIZE,
                            8,
                            EGL_ALPHA_SIZE,
                            8,
                            EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglChooseConfig(d, attrs, &config, 1, &count) && count == 1);
    EGLContext ctx = eglCreateContext(d, config, EGL_NO_CONTEXT, NULL);
    CHECK(ctx != EGL_NO_CONTEXT);
    EGLSurface s =
        eglCreateWindowSurface(d, config, (EGLNativeWindowType)window, NULL);
    CHECK(s != EGL_NO_SURFACE && eglMakeCurrent(d, s, s, ctx) &&
          eglSwapInterval(d, 0));
    for (unsigned i = 0; i < graphics_frames; i++) {
        if (i == graphics_frames / 2)
            wl_egl_window_resize(window, 209, 131, 0, 0);
        unsigned rgb = frame_color(i);
        glClearColor((float)(rgb >> 16) / 255, (float)((rgb >> 8) & 255) / 255,
                     (float)(rgb & 255) / 255, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        CHECK(eglSwapBuffers(d, s));
    }
    CHECK(wl_display_roundtrip(client) >= 0);
    CHECK(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroySurface(d, s) && eglDestroyContext(d, ctx) &&
          eglTerminate(d));
    wl_egl_window_destroy(window);
    wl_surface_destroy(surface);
    wl_compositor_destroy(compositor);
    wl_registry_destroy(reg);
    CHECK(wl_display_roundtrip(client) >= 0);
    wl_display_terminate(server);
    CHECK(!pthread_join(worker, NULL));
    CHECK(committed == graphics_frames);
    wl_display_disconnect(client);
    wl_display_destroy_clients(server);
    wl_display_destroy(server);
    const char message[] = "mesa: ordered EGL Wayland buffers passed";
    (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
    return 0;
}
