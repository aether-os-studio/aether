#pragma once
#include <aether/monitor.h>
#include <drmdrv.h>
#include <libweston/libweston.h>
#include <libweston/config-parser.h>
#include "backend.h"
#include "libweston-internal.h"

struct watched_devices {
    struct ambus_monitor monitor;
    struct wl_event_source *source;
    int fd;
};

struct aether_backend {
    struct weston_backend base;
    struct weston_compositor *compositor;
    struct weston_seat seat;
    struct watched_devices displays, inputs;
    bool running;
};

struct aether_head {
    struct weston_head base;
    struct drmdrv drm;
};

struct aether_frame {
    struct wl_list link;
    struct drmdrv_buffer buffer, vertices;
    weston_renderbuffer_t renderbuffer;
    void *pixels;
    bool gpu_rendered;
};

struct aether_output {
    struct weston_output base;
    struct weston_mode mode;
    struct aether_head *head;
    struct wl_list frames;
    struct aether_gpu *gpu;
    struct aether_frame *front, *submitted;
    struct wl_event_source *completion;
    int fd;
    bool ready;
};

struct aether_config {
    struct weston_backend_config base;
    struct weston_config *config;
    enum weston_renderer_type renderer;
    bool require_gpu;
    struct wl_listener output_added;
};

int aether_backend_init(struct weston_compositor *ec,
                        struct weston_backend_config *config);
int aether_backend_start(struct weston_backend *base);
void *aether_input_attach(void *data, const char *name,
                          aether_handle_t endpoint);
void aether_input_detach(void *data);

bool aether_vulkan_bind_output(weston_renderbuffer_t renderbuffer,
                               uint64_t length);
struct aether_gpu *aether_gpu_create(struct aether_output *out);
void aether_gpu_destroy(struct aether_gpu *gpu);
bool aether_gpu_target(struct aether_gpu *gpu, struct aether_frame *frame);
bool aether_gpu_repaint(struct weston_output *base, void *data,
                        pixman_region32_t *damage);
void aether_gpu_damage(struct weston_paint_node *node);
int aether_gpu_transfer(struct drmdrv *drm, const struct drmdrv_buffer *bo,
                        uint32_t direction);
struct wl_client *aether_launch_client(struct weston_compositor *ec,
                                       char *const *argv);
int aether_ivi_controller(struct weston_compositor *ec, int *argc, char **argv);
int aether_start_xwayland(struct weston_compositor *ec, bool rootful);
