#include "config.h"
#include "aether.h"
#include "frontend/weston.h"
#include "shared/helpers.h"
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct weston_config *wet_get_config(struct weston_compositor *ec) {
    struct aether_config *config = weston_compositor_get_user_data(ec);
    return config->config;
}

#define SHELL(name)                                                            \
    extern int wet_init_##name##_shell(struct weston_compositor *, int *,      \
                                       char **)
SHELL(kiosk);
SHELL(desktop);
SHELL(ivi);
SHELL(lua);

#ifdef ENABLE_VULKAN
extern struct vulkan_renderer_interface vulkan_renderer_interface;
#endif

void *aether_weston_module(const char *name, const char *entry) {
    static const struct {
        const char *module, *entry;
        void *function;
    } modules[] = {
#ifdef ENABLE_VULKAN
        {"vulkan-renderer.so", "vulkan_renderer_interface",
         &vulkan_renderer_interface},
#endif
        {"drm-backend.so", "weston_backend_init", aether_backend_init},
        {"kiosk-shell.so", "wet_shell_init", wet_init_kiosk_shell},
        {"desktop-shell.so", "wet_shell_init", wet_init_desktop_shell},
        {"ivi-shell.so", "wet_shell_init", wet_init_ivi_shell},
        {"lua-shell.so", "wet_shell_init", wet_init_lua_shell},
        {"hmi-controller.so", "wet_module_init", aether_ivi_controller},
    };
    for (size_t i = 0; i < ARRAY_LENGTH(modules); ++i)
        if (!strcmp(name, modules[i].module) &&
            !strcmp(entry, modules[i].entry))
            return modules[i].function;
    return NULL;
}

static bool save_ppm(struct aether_output *out, const char *path) {
    struct aether_frame *frame = out->front;
    if (!frame)
        return false;
    if (frame->gpu_rendered &&
        aether_gpu_transfer(&out->head->drm, &frame->buffer,
                            AETHER_DISPLAY_FROM_HOST))
        return false;
    int width = out->mode.width, height = out->mode.height;
    uint8_t *line = malloc((size_t)width * 3);
    if (!line)
        return false;
    FILE *fp = fopen(path, "wb");
    bool ok = fp && fprintf(fp, "P6\n%d %d\n255\n", width, height) > 0;
    for (int y = 0; ok && y < height; ++y) {
        const uint8_t *row =
            (uint8_t *)frame->pixels + (size_t)y * frame->buffer.pitch;
        for (int x = 0; x < width; ++x) {
            line[x * 3] = row[x * 4 + 2];
            line[x * 3 + 1] = row[x * 4 + 1];
            line[x * 3 + 2] = row[x * 4];
        }
        ok = fwrite(line, 3, width, fp) == (size_t)width;
    }
    free(line);
    if (fp && fclose(fp))
        ok = false;
    return ok;
}

static void screenshot(struct weston_keyboard *keyboard,
                       const struct timespec *stamp, uint32_t key, void *data) {
    struct weston_compositor *ec = data;
    struct weston_output *base;
    wl_list_for_each(base, &ec->output_list, link) {
        if (base->backend->backend_type != WESTON_BACKEND_DRM)
            continue;
        char *path;
        if (asprintf(&path, "/tmp/weston-%u-%lld.ppm", base->id,
                     (long long)stamp->tv_sec) < 0)
            continue;
        struct aether_output *out =
            container_of(base, struct aether_output, base);
        if (save_ppm(out, path))
            weston_log("Saved %s\n", path);
        else
            weston_log("Failed to save %s\n", path);
        free(path);
    }
}

void screenshooter_create(struct weston_compositor *ec) {
    weston_compositor_add_key_binding(ec, KEY_S, MODIFIER_SUPER, screenshot,
                                      ec);
}

#include <libweston/shell-utils.h>

struct ivi_background {
    struct weston_layer layer;
    struct weston_curtain *curtain;
    struct wl_listener destroy;
};

static void destroy_background(struct wl_listener *listener, void *data) {
    struct ivi_background *bg = wl_container_of(listener, bg, destroy);
    wl_list_remove(&listener->link);
    weston_shell_utils_curtain_destroy(bg->curtain);
    weston_layer_fini(&bg->layer);
    free(bg);
}

/* In the absence of an external IVI homescreen the controller still needs
 * a visible base layer while it waits for the first application. */
static void create_background(struct wl_listener *listener, void *data) {
    struct weston_output *out = data;
    struct ivi_background *bg = calloc(1, sizeof(*bg));
    if (!bg)
        return;
    struct weston_curtain_params params = {.a = 1.0,
                                           .pos = out->pos,
                                           .width = out->width,
                                           .height = out->height,
                                           .label = strdup("IVI background")};
    bg->curtain = weston_shell_utils_curtain_create(out->compositor, &params);
    if (!bg->curtain) {
        free(bg);
        return;
    }
    weston_layer_init(&bg->layer, out->compositor);
    weston_layer_set_position(&bg->layer, WESTON_LAYER_POSITION_BACKGROUND);
    struct weston_view *view = bg->curtain->view;
    view->surface->output = out;
    weston_view_move_to_layer(view, &bg->layer.view_list);
    weston_view_set_output(view, out);
    bg->destroy.notify = destroy_background;
    wl_signal_add(&out->destroy_signal, &bg->destroy);
}

int aether_ivi_controller(struct weston_compositor *ec, int *argc,
                          char **argv) {
    struct aether_config *config = weston_compositor_get_user_data(ec);
    config->output_added.notify = create_background;
    wl_signal_add(&ec->output_created_signal, &config->output_added);
    struct weston_output *out;
    wl_list_for_each(out, &ec->output_list, link)
        create_background(&config->output_added, out);
    return wet_module_init(ec, argc, argv);
}
