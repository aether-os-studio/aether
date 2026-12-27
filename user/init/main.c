#include <aether/ambus.h>
#include <aether/config.h>
#include <aether/exec.h>
#include <aether/format.h>
#include <aether/process.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct child {
    struct child *next;
    aether_handle_t handle;
    char path[];
};

static struct child *children;
static struct aether_archive archive;
static aether_handle_t bus, management, client;

static void report(const char *action, const char *path, int64_t code) {
    char text[AETHER_LOG_LIMIT];
    usnprintf(text, sizeof(text), "init: %s %s (%lld)", action, path,
              (long long)code);
    (void)aether_log_print(AETHER_LOG_ERROR, text, strlen(text));
}

static int supervise(const char *path) {
    for (;;) {
        bool found = false;
        size_t count = 0;
        for (struct child **link = &children; *link;) {
            struct child *child = *link;
            struct aether_program_info state;
            int result = aether_program_info(child->handle, &state);
            if (result)
                return result;
            bool selected = path && uequal(child->path, path);
            if (state.state != AETHER_PROGRAM_DEAD) {
                found |= selected;
                ++count;
                link = &child->next;
                continue;
            }
            if (state.exit_reason != AETHER_EXIT_NORMAL || state.exit_code)
                report("exited", child->path, state.exit_code);
            *link = child->next;
            (void)aether_destroy_handle(child->handle);
            ufree(child);
            if (selected)
                return AETHER_OK;
        }
        if (path && !found)
            return AETHER_NOT_FOUND;
        if (!children)
            return AETHER_OK;
        aether_handle_t *anchors = ucalloc(count, sizeof(*anchors));
        if (!anchors)
            return AETHER_NO_MEMORY;
        size_t i = 0;
        for (struct child *child = children; child; child = child->next)
            anchors[i++] = child->handle;
        int result = aether_wait_programs(anchors, count, AETHER_WAIT_FOREVER);
        ufree(anchors);
        if (result && result != AETHER_INTERRUPTED)
            return result;
    }
}

static int64_t registry(void) {
    if (bus)
        return AETHER_EXISTS;
    int64_t queue = aether_queue_create(AETHER_QUEUE_MAX_CAPACITY);
    if (queue < 0)
        return queue;
    struct endpoint {
        uint64_t tag;
        aether_handle_t *out;
    } endpoints[] = {{AMBUS_PUBLIC_TAG, &bus},
                     {AMBUS_MANAGEMENT_TAG, &management},
                     {AMBUS_CLIENT_TAG, &client}};
    for (size_t i = 0; i < sizeof(endpoints) / sizeof(*endpoints); ++i) {
        int64_t handle = aether_channel_create_tagged((aether_handle_t)queue,
                                                      endpoints[i].tag);
        if (handle < 0) {
            while (i)
                (void)aether_destroy_handle(*endpoints[--i].out);
            (void)aether_destroy_handle((aether_handle_t)queue);
            return handle;
        }
        *endpoints[i].out = (aether_handle_t)handle;
    }
    return queue;
}

static int launch(const struct aether_bootstrap *boot, struct uline *line) {
    if (line->count < 2 || line->count - 1 > UINT32_MAX)
        return AETHER_INVALID;
    const char *action = line->words[0], *path = line->words[1];
    bool is_bus = uequal(action, "bus");
    if (!is_bus && !bus)
        return AETHER_NOT_FOUND;
    if (uequal(action, "await")) {
        int64_t endpoint = ambus_resolve(bus, path, UINT64_C(5000000000));
        return endpoint < 0 ? (int)endpoint
                            : aether_destroy_handle((aether_handle_t)endpoint);
    }
    if (uequal(action, "wait"))
        return supervise(path);
    bool platform = uequal(action, "platform");
    bool app = uequal(action, "program");
    if (!is_bus && !platform && !app && !uequal(action, "service"))
        return AETHER_INVALID;
    int64_t endpoint = is_bus ? registry() : (int64_t)(app ? client : bus);
    if (endpoint < 0)
        return (int)endpoint;
    size_t length = strlen(path) + 1;
    struct child *child = umalloc(sizeof(*child) + length);
    if (!child)
        return AETHER_NO_MEMORY;
    const char *env[] = {"PATH=/bin:/usr/bin", "HOME=/", "TERM=dumb",
                         "USER=root", "PWD=/"};
    const struct aether_spawn_options options = {
        .argument_count = (uint32_t)line->count - 1,
        .argv = (const char *const *)(line->words + 1),
        .environment_count = app ? sizeof(env) / sizeof(*env) : 0,
        .envp = app ? env : NULL,
        .stack_size = app ? 2U * 1024 * 1024 : 0,
        .image_memory = boot->initramfs,
        .archive = platform ? boot->initramfs : 0,
        .devices = platform ? boot->devices : 0,
        .management = platform ? management : 0,
        .reserved = app ? 0 : AETHER_SPAWN_SERVICE,
        .endpoint = (aether_handle_t)endpoint,
        .endpoint_rights = is_bus ? AETHER_RIGHT_READ | AETHER_RIGHT_MAP
                                  : AMBUS_CHANNEL_RIGHTS};
    int64_t handle = aether_process_spawn(&archive, path, &options);
    if (is_bus)
        (void)aether_destroy_handle((aether_handle_t)endpoint);
    if (handle < 0) {
        ufree(child);
        return (int)handle;
    }
    memcpy(child->path, path, length);
    child->handle = (aether_handle_t)handle;
    child->next = children;
    children = child;
    return AETHER_OK;
}

int aether_main(const struct aether_bootstrap *boot) {
    if (boot->version != AETHER_BOOT_VERSION || boot->size != sizeof(*boot))
        return AETHER_NOT_SUPPORTED;
    int status = uarchive_map(boot, &archive);
    struct aether_archive_entry configuration;
    if (!status)
        status = aether_archive_find(&archive, "etc/aether/boot.conf",
                                     &configuration);
    if (status) {
        report("cannot load", "/etc/aether/boot.conf", status);
        return status;
    }
    size_t cursor = 0;
    struct uline line;
    while ((status = uline_next(&configuration, &cursor, &line)) == AETHER_OK) {
        status = launch(boot, &line);
        if (status)
            report(line.words[0], line.count > 1 ? line.words[1] : "", status);
        uline_free(&line);
        if (status)
            return status;
    }
    if (status != AETHER_NOT_FOUND)
        return status;
    uarchive_unmap(&archive);
    if (bus)
        (void)aether_destroy_handle(bus);
    if (client)
        (void)aether_destroy_handle(client);
    if (management)
        (void)aether_destroy_handle(management);
    const char ready[] = "init: initramfs mounted; native services started";
    (void)aether_log_print(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
    return supervise(NULL);
}
