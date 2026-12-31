#include "config.h"
#include "aether.h"
#include "frontend/weston.h"
#include <libweston/weston-log.h>
#include "shared/helpers.h"
#include <aether/syscall.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int log_message(const char *format, va_list ap) {
    char *line;
    int n = vasprintf(&line, format, ap);
    if (n < 0)
        return n;
    if (n)
        (void)aether_log_print(AETHER_LOG_INFO, line,
                               n - (line[n - 1] == '\n'));
    free(line);
    return n;
}

static void wayland_message(const char *format, va_list ap) {
    log_message(format, ap);
}

static void terminate(struct weston_compositor *ec) {
    wl_display_terminate(ec->wl_display);
}

static int interrupted(int sig, void *data) {
    wl_display_terminate(data);
    return 0;
}

static void debug_capture(struct wl_listener *listener,
                          struct weston_output_capture_attempt *attempt) {
    attempt->authorized = true;
}

int port_main(int argc, char **argv, char **envp) {
    struct aether_config config = {
        .base = {.struct_version = 1, .struct_size = sizeof(config)}};
    char *socket = NULL, *shell = NULL, *file = NULL, *renderer = NULL;
    bool xwayland = false, rootful = false, debug = false, help = false,
         version = false, no_config = false;
    int timeout = -1, ret = 1;
    const struct weston_option options[] = {
        {WESTON_OPTION_STRING, "socket", 'S', &socket},
        {WESTON_OPTION_STRING, "config", 'c', &file},
        {WESTON_OPTION_BOOLEAN, "no-config", 0, &no_config},
        {WESTON_OPTION_STRING, "shell", 0, &shell},
        {WESTON_OPTION_STRING, "renderer", 0, &renderer},
        {WESTON_OPTION_INTEGER, "idle-time", 'i', &timeout},
        {WESTON_OPTION_BOOLEAN, "xwayland", 0, &xwayland},
        {WESTON_OPTION_BOOLEAN, "xwayland-rootful", 0, &rootful},
        {WESTON_OPTION_BOOLEAN, "debug", 0, &debug},
        {WESTON_OPTION_BOOLEAN, "help", 'h', &help},
        {WESTON_OPTION_BOOLEAN, "version", 'v', &version},
    };
    weston_log_set_handler(log_message, log_message);
    wl_log_set_handler_server(wayland_message);
    parse_options(options, ARRAY_LENGTH(options), &argc, argv);
    if (version || help) {
        weston_log(PACKAGE_STRING " (Aether)\n");
        if (help)
            weston_log("weston [-S socket] [-c weston.ini | --no-config] "
                       "[--debug] [--xwayland|--xwayland-rootful] [-i seconds] "
                       "[--shell=desktop-shell.so|kiosk-shell.so|ivi-shell.so|"
                       "lua-shell.so] [--lua-script=path] "
                       "[--renderer=auto|vulkan|pixman|virgl]\n");
        ret = 0;
        goto out;
    }
    if (!no_config) {
        config.config = weston_config_parse(
            file ? file : weston_config_get_name_from_env());
        if (file && !config.config) {
            weston_log("Could not read %s\n", file);
            goto out;
        }
    }
    struct weston_config_section *core =
        weston_config_get_section(config.config, "core", NULL, NULL);
    if (!xwayland)
        weston_config_section_get_bool(core, "xwayland", &xwayland, false);
    if (!shell)
        weston_config_section_get_string(core, "shell", &shell,
                                         "kiosk-shell.so");
    if (!renderer)
        weston_config_section_get_string(core, "renderer", &renderer, "auto");
    if (!renderer || !shell)
        goto out;
    if (!strcmp(renderer, "pixman"))
        config.renderer = WESTON_RENDERER_PIXMAN;
    else if (!strcmp(renderer, "virgl"))
        config.require_gpu = true;
#ifdef ENABLE_VULKAN
    else if (!strcmp(renderer, "vulkan") || !strcmp(renderer, "auto"))
        config.renderer = WESTON_RENDERER_VULKAN;
#endif
    else if (strcmp(renderer, "auto")) {
        weston_log("Unsupported renderer %s\n", renderer);
        goto out;
    }
    const char *name = socket ? socket : "wayland-0";
    setenv("WESTON_DISPLAY", name, 1);
    if (xwayland || rootful)
        setenv("DISPLAY", ":0", 1);
    if (config.config)
        setenv(WESTON_CONFIG_FILE_ENV_VAR,
               weston_config_get_full_path(config.config), 1);
    struct wl_display *display = wl_display_create();
    if (!display)
        goto out;
    struct weston_log_context *log = weston_log_ctx_create();
    if (!log)
        goto destroy_display;
    struct weston_compositor *ec =
        weston_compositor_create(display, log, &config, NULL);
    if (!ec)
        goto destroy_log;
    struct wl_listener capture;
    if (debug) {
        weston_log("Debug enabled, clients can capture outputs\n");
        weston_compositor_enable_debug_protocol(ec);
        weston_compositor_add_screenshot_authority(ec, &capture, debug_capture);
        weston_compositor_arm_surface_counter_fps(ec);
    }
    ec->exit = terminate;
    ec->require_input = false;
    if (timeout < 0)
        weston_config_section_get_int(core, "idle-time", &timeout, 0);
    ec->idle_time = timeout < 0 ? 0 : timeout;
    struct weston_config_section *keyboard =
        weston_config_get_section(config.config, "keyboard", NULL, NULL);
    weston_config_section_get_int(keyboard, "repeat-rate", &ec->kb_repeat_rate,
                                  40);
    weston_config_section_get_int(keyboard, "repeat-delay",
                                  &ec->kb_repeat_delay, 400);
    struct xkb_rule_names names = {0};
    weston_config_section_get_string(keyboard, "keymap_layout",
                                     (char **)&names.layout, "us");
    weston_config_section_get_string(keyboard, "keymap_model",
                                     (char **)&names.model, NULL);
    weston_config_section_get_string(keyboard, "keymap_variant",
                                     (char **)&names.variant, NULL);
    weston_config_section_get_string(keyboard, "keymap_options",
                                     (char **)&names.options, NULL);
    if (weston_compositor_set_xkb_rule_names(ec, &names) < 0)
        goto destroy;
    struct weston_backend *backend =
        weston_compositor_load_backend(ec, WESTON_BACKEND_DRM, &config.base);
    if (!backend || weston_compositor_backends_loaded(ec) < 0 ||
        aether_backend_start(backend) < 0) {
        weston_log("Cannot initialize display backend\n");
        goto destroy;
    }
    weston_compositor_flush_heads_changed(ec);
    int (*init)(struct weston_compositor *, int *, char **) =
        weston_load_module(shell, "wet_shell_init", MODULEDIR);
    if (!init || init(ec, &argc, argv)) {
        weston_log("Cannot initialize %s\n", shell);
        goto destroy;
    }
    if (!strcmp(shell, "ivi-shell.so")) {
        int (*controller)(struct weston_compositor *, int *, char **) =
            weston_load_module("hmi-controller.so", "wet_module_init",
                               MODULEDIR);
        if (wl_list_empty(&ec->output_list) || !controller ||
            controller(ec, &argc, argv)) {
            weston_log("Cannot start IVI controller\n");
            goto destroy;
        }
    }
    if (argc > 1) {
        weston_log("Unexpected option %s\n", argv[1]);
        goto destroy;
    }
    if (wl_display_add_socket(display, name) < 0) {
        weston_log("Cannot publish %s (errno %d)\n", name, errno);
        goto destroy;
    }
    if ((xwayland || rootful) && aether_start_xwayland(ec, rootful)) {
        weston_log("Cannot start Xwayland\n");
        goto destroy;
    }
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    wl_event_loop_add_signal(loop, SIGTERM, interrupted, display);
    wl_event_loop_add_signal(loop, SIGINT, interrupted, display);
    weston_compositor_wake(ec);
    weston_log(PACKAGE_STRING " ready on session/wayland/%s with %s\n", name,
               shell);
    wl_display_run(display);
    ret = ec->exit_code;
destroy:
    wl_display_destroy_clients(display);
    weston_compositor_destroy(ec);
destroy_log:
    weston_log_ctx_destroy(log);
destroy_display:
    wl_display_destroy(display);
out:
    weston_config_destroy(config.config);
    free(socket);
    free(shell);
    free(file);
    free(renderer);
    return ret;
}
