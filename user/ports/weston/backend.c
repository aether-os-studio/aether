#include "config.h"
#include "aether.h"
#include "frontend/weston.h"
#include "pixel-formats.h"
#include "pixman-renderer.h"
#include "renderer-vulkan/vulkan-renderer.h"
#include "shared/helpers.h"
#include "shared/timespec-util.h"
#include <aether/boot.h>
#include <aether/syscall.h>
#include <drm_fourcc.h>
#include <limits.h>
#include <port-ipc.h>
#include <string.h>
#include <unistd.h>

static struct aether_output *output_from_base(struct weston_output *base) {
    return container_of(base, struct aether_output, base);
}

static struct aether_frame *acquire(struct aether_output *output) {
    struct aether_frame *frame;
    wl_list_for_each(frame, &output->frames,
                     link) if (frame != output->front &&
                               frame != output->submitted) return frame;
    frame = calloc(1, sizeof(*frame));
    if (!frame)
        return NULL;
    struct drmdrv *drm = &output->head->drm;
    if (drmdrv_buffer_create(drm, drm->width, drm->height,
                             AETHER_DISPLAY_FORMAT_XRGB8888, &frame->buffer,
                             &frame->pixels)) {
        free(frame);
        return NULL;
    }
    if (output->gpu && !aether_gpu_target(output->gpu, frame)) {
        drmdrv_buffer_destroy(drm, frame->buffer.handle);
        free(frame);
        return NULL;
    }
    frame->renderbuffer =
        output->base.compositor->renderer->create_renderbuffer(
            &output->base, pixel_format_get_info(DRM_FORMAT_XRGB8888),
            frame->pixels, (int)frame->buffer.pitch, NULL, frame);
    if (!frame->renderbuffer) {
        drmdrv_buffer_destroy(drm, frame->buffer.handle);
        free(frame);
        return NULL;
    }
#ifdef ENABLE_VULKAN
    if (output->base.compositor->renderer->type == WESTON_RENDERER_VULKAN) {
        bool imported =
            aether_vulkan_bind_output(frame->renderbuffer, frame->buffer.size);
        if (wl_list_empty(&output->frames))
            weston_log("Vulkan scanout on %s: %s\n", output->base.name,
                       imported ? "imported DRM mapping"
                                : "persistent staging buffer");
    }
#endif
    wl_list_insert(&output->frames, &frame->link);
    return frame;
}

static int completed(int fd, uint32_t mask, void *data) {
    struct aether_output *output = data;
    struct drmdrv *drm = &output->head->drm;
    if (mask & WL_EVENT_READABLE)
        drmdrv_poll(drm);
    struct drmdrv_event event;
    while (drmdrv_event_read(drm, &event)) {
        struct aether_frame *frame = output->submitted;
        if (!frame || frame->buffer.framebuffer != event.user_data)
            continue;
        output->submitted = NULL;
        if (event.status || drm->crtcs[0].framebuffer != event.user_data) {
            weston_output_repaint_failed(&output->base);
            continue;
        }
        output->front = frame;
        struct timespec stamp = {event.tv_sec, (long)event.tv_usec * 1000};
        /* A staged scanout acknowledges the transfer immediately. Estimate
         * the whole repaint, including timer latency and upload, to place
         * the next completion one refresh period after this one. */
        if (drm->staged_scanout) {
            struct weston_output *base = &output->base;
            int64_t elapsed = timespec_sub_to_nsec(&stamp, &base->next_repaint);
            int64_t period = millihz_to_nsec(base->current_mode->refresh);
            if (elapsed > 0) {
                int64_t duration = MIN(elapsed, period);
                if (base->repaint_duration_ns)
                    duration = (base->repaint_duration_ns * 7 + duration) / 8;
                base->repaint_duration_ns = duration;
            }
        }
        output->base.msc = event.sequence;
        weston_output_finish_frame(&output->base, &stamp, 0);
    }
    return 0;
}

static int repaint(struct weston_output *base) {
    struct aether_output *output = output_from_base(base);
    struct drmdrv *drm = &output->head->drm;
    if (output->submitted)
        return -1;
    /* A staged output snapshots the backing store at PRESENT. Once the
     * previous transfer completes we can reuse its unchanged pixels. */
    bool staged =
        drm->staged_scanout && output->front && !output->front->buffer.resource;
    struct aether_frame *frame = staged ? output->front : acquire(output);
    if (!frame)
        return -1;
    pixman_region32_t damage;
    pixman_region32_init(&damage);
    weston_output_flush_damage_for_primary_plane(base, &damage);
    struct drmdrv_rect rect = {0, 0, frame->buffer.width, frame->buffer.height};
    if (staged && pixman_region32_not_empty(&damage)) {
        pixman_box32_t box =
            weston_matrix_transform_rect(&base->matrix, damage.extents);
        if (box.x1 >= 0 && box.y1 >= 0 && box.x2 > box.x1 && box.y2 > box.y1 &&
            (uint32_t)box.x2 <= rect.width && (uint32_t)box.y2 <= rect.height)
            rect = (struct drmdrv_rect){box.x1, box.y1, box.x2 - box.x1,
                                        box.y2 - box.y1};
    }
    base->compositor->renderer->repaint_output(base, &damage,
                                               frame->renderbuffer);
    pixman_region32_fini(&damage);
    if (frame->buffer.resource && !frame->gpu_rendered &&
        aether_gpu_transfer(drm, &frame->buffer, AETHER_DISPLAY_TO_HOST))
        return -1;
    uint32_t fb = frame->buffer.framebuffer;
    int status =
        drmdrv_page_flip(drm, drm->crtcs[0].id, fb, staged ? &rect : NULL, fb);
    if (status) {
        weston_log("Page flip on %s failed (%d)\n", base->name, status);
        return -1;
    }
    output->submitted = frame;
    return 0;
}

static int start_loop(struct weston_output *base) {
    struct timespec time;
    weston_compositor_read_presentation_clock(base->compositor, &time);
    weston_output_finish_frame(base, &time, WP_PRESENTATION_FEEDBACK_INVALID);
    return 0;
}

static void dpms(struct weston_output *base, enum dpms_enum level) {
    struct aether_output *output = output_from_base(base);
    if (!drmdrv_set_dpms(&output->head->drm, level) && level == WESTON_DPMS_ON)
        weston_output_schedule_repaint(base);
}

static int disable(struct weston_output *base) {
    struct aether_output *output = output_from_base(base);
    if (!output->ready)
        return 0;
    struct drmdrv *drm = &output->head->drm;
    struct weston_renderer *renderer = base->compositor->renderer;
    if (output->completion)
        wl_event_source_remove(output->completion);
    output->completion = NULL;
    if (output->fd >= 0)
        close(output->fd);
    output->fd = -1;
    if (drm->pending_flip) {
        (void)drmdrv_wait(drm);
        drmdrv_poll(drm);
    }
    (void)drmdrv_set_crtc(drm, drm->crtcs[0].id, 0);
    aether_gpu_destroy(output->gpu);
    output->gpu = NULL;
    struct aether_frame *frame, *next;
    wl_list_for_each_safe(frame, next, &output->frames, link) {
        wl_list_remove(&frame->link);
        renderer->destroy_renderbuffer(frame->renderbuffer);
        if (frame->vertices.handle)
            drmdrv_buffer_destroy(drm, frame->vertices.handle);
        drmdrv_buffer_destroy(drm, frame->buffer.handle);
        free(frame);
    }
    output->front = output->submitted = NULL;
    if (renderer->type == WESTON_RENDERER_VULKAN)
        renderer->vulkan->output_destroy(base);
    else
        renderer->pixman->output_destroy(base);
    output->ready = false;
    return 0;
}

static int enable(struct weston_output *base) {
    struct aether_output *output = output_from_base(base);
    struct drmdrv *drm = &output->head->drm;
    const struct pixman_renderer_output_options options = {
        .use_shadow = false,
        .fb_size = {.width = output->mode.width, .height = output->mode.height},
        .format = pixel_format_get_info(DRM_FORMAT_XRGB8888)};
    struct weston_renderer *renderer = base->compositor->renderer;
    if (renderer->type == WESTON_RENDERER_VULKAN) {
        const struct vulkan_renderer_surfaceless_options opts = {
            .fb_size = options.fb_size,
            .area = {0, 0, output->mode.width, output->mode.height}};
        if (renderer->vulkan->output_surfaceless_create(base, &opts) < 0)
            return -1;
    } else if (renderer->pixman->output_create(base, &options) < 0) {
        return -1;
    }
    output->ready = true;
    output->fd = port_queue_open(drm->queue, (void *)drm->mapping);
    if (output->fd < 0)
        goto fail;
    struct wl_event_loop *loop =
        wl_display_get_event_loop(base->compositor->wl_display);
    output->completion = wl_event_loop_add_fd(
        loop, output->fd, WL_EVENT_READABLE, completed, output);
    if (!output->completion)
        goto fail;
    /* Synchronous requests (e.g. texture retirement) can consume the
     * scanout reply. Drain those events before sleeping on the queue. */
    wl_event_source_check(output->completion);
    struct aether_config *config =
        weston_compositor_get_user_data(base->compositor);
    if (config->renderer == WESTON_RENDERER_AUTO)
        output->gpu = aether_gpu_create(output);
    if (config->require_gpu && !output->gpu)
        goto fail;
    output->front = acquire(output);
    if (!output->front && output->gpu && !config->require_gpu) {
        aether_gpu_destroy(output->gpu);
        output->gpu = NULL;
        output->front = acquire(output);
    }
    if (!output->front || drmdrv_set_crtc(drm, drm->crtcs[0].id,
                                          output->front->buffer.framebuffer))
        goto fail;
    return 0;
fail:
    disable(base);
    return -1;
}

static void destroy_output(struct weston_output *base) {
    struct aether_output *output = output_from_base(base);
    disable(base);
    weston_output_release(base);
    free(output);
}

static struct weston_output *create_output(struct weston_backend *base,
                                           const char *name) {
    struct aether_backend *backend =
        container_of(base, struct aether_backend, base);
    struct aether_output *output = calloc(1, sizeof(*output));
    if (!output)
        return NULL;
    output->fd = -1;
    wl_list_init(&output->frames);
    weston_output_init(&output->base, backend->compositor, name);
    output->base.destroy = destroy_output;
    output->base.enable = enable;
    output->base.disable = disable;
    output->base.start_repaint_loop = start_loop;
    output->base.repaint = repaint;
    output->base.set_dpms = dpms;
    output->base.fb_alpha_encoding = WESTON_OUTPUT_FB_ALPHA_PREMULT;
    weston_compositor_add_pending_output(&output->base, backend->compositor);
    return &output->base;
}

static bool configure(struct aether_backend *backend,
                      struct aether_head *head) {
    struct weston_compositor *ec = backend->compositor;
    struct weston_output *base =
        weston_compositor_create_output(ec, &head->base, head->base.name);
    if (!base)
        return false;
    struct aether_output *output = output_from_base(base);
    output->head = head;
    struct weston_config_section *section = weston_config_get_section(
        wet_get_config(ec), "output", "name", base->name);
    int scale;
    weston_config_section_get_int(section, "scale", &scale, 1);
    if (scale < 1 || scale > head->drm.height || scale > head->drm.width)
        scale = 1;
    weston_output_set_scale(base, scale);
    weston_output_set_transform(base, WL_OUTPUT_TRANSFORM_NORMAL);
    output->mode = (struct weston_mode){.flags = WL_OUTPUT_MODE_CURRENT |
                                                 WL_OUTPUT_MODE_PREFERRED,
                                        .width = head->drm.width,
                                        .height = head->drm.height,
                                        .refresh = 60000};
    wl_list_insert(&base->mode_list, &output->mode.link);
    base->current_mode = &output->mode;
    if (!wl_list_empty(&ec->output_list)) {
        struct weston_output *last =
            wl_container_of(ec->output_list.prev, last, link);
        base->pos.c = weston_coord(last->pos.c.x + last->width, 0);
    }
    if (weston_output_enable(base) < 0) {
        weston_output_destroy(base);
        return false;
    }
    return true;
}

static void detach_display(void *data) {
    struct aether_head *head = data;
    struct weston_output *output = weston_head_get_output(&head->base);
    if (output)
        weston_output_destroy(output);
    weston_head_release(&head->base);
    drmdrv_close(&head->drm);
    free(head);
}

static void *attach_display(void *data, const char *name,
                            aether_handle_t endpoint) {
    struct aether_backend *backend = data;
    struct aether_head *head = calloc(1, sizeof(*head));
    if (!head)
        return NULL;
    int status = drmdrv_open(&head->drm, endpoint, 1);
    if (!status)
        status = drmdrv_screen(&head->drm, NULL, NULL, NULL, NULL);
    if (status || !head->drm.width || head->drm.width > INT_MAX / 4 ||
        !head->drm.height || head->drm.height > INT_MAX ||
        !head->drm.crtc_count) {
        weston_log("Failed to open %s (%d)\n", name, status);
        drmdrv_close(&head->drm);
        free(head);
        return NULL;
    }
    weston_head_init(&head->base, name);
    head->base.backend = &backend->base;
    weston_head_set_monitor_strings(&head->base, "Aether", name, NULL);
    weston_head_set_connection_status(&head->base, true);
    weston_head_set_supported_eotf_mask(&head->base, WESTON_EOTF_MODE_SDR);
    weston_head_set_supported_colorimetry_mask(&head->base,
                                               WESTON_COLORIMETRY_MODE_DEFAULT);
    weston_compositor_add_head(backend->compositor, &head->base);
    return head;
}

/* Defer the firmware handover until the replacement has actually completed
 * its first modeset. Enumeration order and device names are immaterial. */
static int configure_outputs(struct aether_backend *backend) {
    struct weston_head *base;
    bool native = false, available = false, active = false;
    for (unsigned pass = 0; pass < 2; ++pass) {
        wl_list_for_each(base, &backend->compositor->head_list,
                         compositor_link) {
            if (base->backend != &backend->base ||
                !weston_head_is_connected(base))
                continue;
            struct aether_head *head =
                container_of(base, struct aether_head, base);
            if (head->drm.boot_framebuffer != (pass == 1))
                continue;
            available = true;
            struct weston_output *output = weston_head_get_output(base);
            if (head->drm.boot_framebuffer && native) {
                if (output)
                    weston_output_destroy(output);
                weston_head_set_connection_status(base, false);
                int status = drmdrv_retire_boot_framebuffer(&head->drm);
                if (status && status != AETHER_CLOSED)
                    weston_log("Cannot retire %s (%d)\n", base->name, status);
                continue;
            }
            if (output || configure(backend, head)) {
                active = true;
                if (!head->drm.boot_framebuffer)
                    native = true;
            } else {
                weston_log("Cannot configure output %s\n", base->name);
            }
        }
    }
    return available && !active ? -1 : 0;
}

static int devices_changed(int fd, uint32_t mask, void *data) {
    struct watched_devices *devices = data;
    int status = ambus_monitor_refresh(&devices->monitor);
    struct aether_backend *backend = devices->monitor.context;
    if (!status && devices == &backend->displays && backend->running)
        status = configure_outputs(backend);
    if (status)
        weston_log("Enumeration of %s failed (%d)\n", devices->monitor.prefix,
                   status);
    return 0;
}

static void unwatch(struct watched_devices *devices) {
    if (devices->source) {
        wl_event_source_remove(devices->source);
        close(devices->fd);
    }
    ambus_monitor_close(&devices->monitor);
}

static int watch(struct aether_backend *backend,
                 struct watched_devices *devices, const char *prefix,
                 ambus_attach_fn attach, ambus_detach_fn detach) {
    aether_handle_t bus = aether_entry_bootstrap()->endpoint;
    int status = ambus_monitor_open(&devices->monitor, bus, prefix, attach,
                                    detach, backend);
    if (status)
        return status;
    struct device_port *p = &devices->monitor.notices;
    devices->fd = port_queue_open(p->queue, p->mapping);
    if (devices->fd < 0)
        return AETHER_NO_MEMORY;
    struct wl_event_loop *loop =
        wl_display_get_event_loop(backend->compositor->wl_display);
    devices->source = wl_event_loop_add_fd(loop, devices->fd, WL_EVENT_READABLE,
                                           devices_changed, devices);
    if (!devices->source) {
        close(devices->fd);
        return AETHER_NO_MEMORY;
    }
    return ambus_monitor_refresh(&devices->monitor);
}

static void destroy_backend(struct weston_backend *base) {
    struct aether_backend *backend =
        container_of(base, struct aether_backend, base);
    unwatch(&backend->inputs);
    unwatch(&backend->displays);
    weston_seat_release(&backend->seat);
    wl_list_remove(&base->link);
    free(backend);
}

int aether_backend_init(struct weston_compositor *ec,
                        struct weston_backend_config *config) {
    struct aether_backend *backend = calloc(1, sizeof(*backend));
    if (!backend)
        return -1;
    backend->compositor = ec;
    backend->base.destroy = destroy_backend;
    backend->base.create_output = create_output;
    backend->base.supported_presentation_clocks = 1U << CLOCK_MONOTONIC;
    wl_list_insert(&ec->backend_list, &backend->base.link);
    weston_seat_init(&backend->seat, ec, "seat0");
    struct aether_config *settings = weston_compositor_get_user_data(ec);
    enum weston_renderer_type type = settings->renderer == WESTON_RENDERER_AUTO
                                         ? WESTON_RENDERER_PIXMAN
                                         : settings->renderer;
    const struct pixel_format_info *format =
        pixel_format_get_info(DRM_FORMAT_XRGB8888);
    const struct vulkan_renderer_display_options opts = {.formats = &format,
                                                         .formats_count = 1};
    if (watch(backend, &backend->displays, "display/", attach_display,
              detach_display) ||
        watch(backend, &backend->inputs, "input/", aether_input_attach,
              aether_input_detach) ||
        weston_compositor_init_renderer(
            ec, type, type == WESTON_RENDERER_VULKAN ? &opts.base : NULL) < 0) {
        destroy_backend(&backend->base);
        return -1;
    }
    return 0;
}

int aether_backend_start(struct weston_backend *base) {
    struct aether_backend *backend =
        container_of(base, struct aether_backend, base);
    backend->running = true;
    return configure_outputs(backend);
}
