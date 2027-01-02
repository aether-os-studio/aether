#include <aether/ambus.h>
#include <aether/config.h>
#include <aether/exec.h>
#include <aether/format.h>
#include <aether/output.h>
#include <aether/process.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/tree.h>
#include <aether/tty.h>

struct child {
    struct child *next;
    aether_handle_t handle;
    char path[];
};

static struct child *children;
static struct aether_archive archive;
static aether_handle_t bus, management, client, driver;
static struct device_session root;

static char **environment;
static size_t variables;
static char *directory;

static bool identity_from(const char *uid, const char *gid,
                          struct aether_identity *identity) {
    uint64_t user, group;
    if (!udecimal(uid, &user) || !udecimal(gid, &group) ||
        user >= AETHER_ID_UNCHANGED || group >= AETHER_ID_UNCHANGED)
        return false;
    *identity = (struct aether_identity){(uint32_t)user, (uint32_t)group};
    return true;
}

static int ensure_directory(const struct uline *line) {
    struct aether_identity owner;
    const char *path = line->words[1];
    if (line->count != 5 || *path != '/' ||
        !identity_from(line->words[3], line->words[4], &owner))
        return AETHER_INVALID;
    unsigned mode = 0;
    for (const char *digit = line->words[2]; *digit; ++digit) {
        if (*digit < '0' || *digit > '7' || mode > 0777)
            return AETHER_INVALID;
        mode = mode * 8 + (unsigned)(*digit - '0');
    }
    struct device_session filesystem = {0};
    int status = tree_connect(&filesystem, bus, "fs/root", 0);
    if (status)
        return status;
    struct tree_info info;
    status = tree_create(&filesystem, path, TREE_DIRECTORY | mode, &info);
    if (status == AETHER_EXISTS) {
        status = tree_lookup(&filesystem, path, false, &info);
        if (!status && ((info.mode & TREE_KIND) != TREE_DIRECTORY ||
                        info.owner.uid != owner.uid || info.owner.gid != owner.gid))
            status = AETHER_DENIED;
    } else if (!status && (info.owner.uid != owner.uid || info.owner.gid != owner.gid)) {
        status = tree_set_owner(&filesystem, info.id, owner);
        if (status)
            (void)tree_remove(&filesystem, path, true);
    }
    device_disconnect(&filesystem);
    return status;
}

static int64_t inherit_directory(aether_handle_t handles, void *context) {
    const char *path = context;
    size_t length = strlen(path) + 1;
    struct aether_stdio_startup io = {
        .output = {.version = AETHER_OUTPUT_STARTUP,
                   .streams = {{.kind = AETHER_OUTPUT_CONSOLE},
                               {.kind = AETHER_OUTPUT_CONSOLE}}},
        .version = AETHER_STDIO_STARTUP,
        .input = {.kind = AETHER_OUTPUT_CONSOLE},
        .path_offset = sizeof(io),
        .path_length = length};
    if (length > SIZE_MAX - sizeof(io))
        return AETHER_LIMIT;
    int64_t memory = aether_memory_create(sizeof(io) + length,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return memory;
    aether_handle_t record = (aether_handle_t)memory;
    int64_t status = aether_memory_write(record, 0, &io, sizeof(io));
    if (!status)
        status = aether_memory_write(record, sizeof(io), path, length);
    if (!status)
        status = aether_duplicate_handle(record, handles, AETHER_RIGHT_READ);
    (void)aether_destroy_handle(record);
    return status;
}

static int terminal_owner(const struct uline *line) {
    uint64_t uid;
    if (line->count != 3 || !udecimal(line->words[2], &uid) ||
        uid >= AETHER_ID_UNCHANGED)
        return AETHER_INVALID;
    struct device_session terminal;
    int status = device_connect(&terminal, client, line->words[1], TTY_PROTOCOL, 0, 0);
    if (!status) {
        struct device_rpc rpc = {.method = TTY_SET_OWNER, .arg = {uid}};
        status = device_control(&terminal, &rpc);
        device_disconnect(&terminal);
    }
    return status;
}

static int set_variable(const char *entry) {
    size_t key = 0;
    while (entry[key] && entry[key] != '=')
        ++key;
    if (!key || entry[key] != '=')
        return AETHER_INVALID;
    size_t i = 0;
    while (i < variables && (strlen(environment[i]) <= key ||
                             memcmp(entry, environment[i], key + 1)))
        ++i;
    if (i == variables) {
        if (variables >= SIZE_MAX / sizeof(*environment) ||
            variables == UINT32_MAX)
            return AETHER_LIMIT;
        void *next =
            urealloc(environment, (variables + 1) * sizeof(*environment));
        if (!next)
            return AETHER_NO_MEMORY;
        environment = next;
        environment[variables++] = NULL;
    }
    size_t length = strlen(entry) + 1;
    char *value = umalloc(length);
    if (!value)
        return AETHER_NO_MEMORY;
    memcpy(value, entry, length);
    ufree(environment[i]);
    environment[i] = value;
    return AETHER_OK;
}

static int64_t spawn_from_root(const char *path,
                               const struct aether_spawn_options *options) {
    struct tree_images images;
    struct aether_image_source source = tree_images_open(&images, &root);
    int64_t handle = aether_process_prepare_source(&source, path, options);
    if (handle < 0)
        return handle;
    int status = aether_unblock_thread((aether_handle_t)handle);
    if (status) {
        (void)aether_stop_thread((aether_handle_t)handle, status);
        (void)aether_destroy_handle((aether_handle_t)handle);
        return status;
    }
    return handle;
}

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
        int result = aether_wait_programs(anchors, count, NULL, 0,
                                          AETHER_WAIT_FOREVER);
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
                     {AMBUS_CLIENT_TAG, &client},
                     {AMBUS_DRIVER_TAG, &driver}};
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
    if (uequal(action, "env"))
        return line->count == 2 ? set_variable(path) : AETHER_INVALID;
    bool is_bus = uequal(action, "bus");
    if (!is_bus && !bus)
        return AETHER_NOT_FOUND;
    if (uequal(action, "directory"))
        return ensure_directory(line);
    if (uequal(action, "tty-owner"))
        return terminal_owner(line);
    if (uequal(action, "cwd")) {
        if (line->count != 2 || *path != '/')
            return AETHER_INVALID;
        size_t length = strlen(path) + 1;
        char *next = umalloc(length);
        if (!next)
            return AETHER_NO_MEMORY;
        memcpy(next, path, length);
        ufree(directory);
        directory = next;
        return AETHER_OK;
    }
    if (uequal(action, "await")) {
        int64_t endpoint = ambus_resolve(bus, path, UINT64_C(5000000000));
        return endpoint < 0 ? (int)endpoint
                            : aether_destroy_handle((aether_handle_t)endpoint);
    }
    if (uequal(action, "wait"))
        return supervise(path);
    bool as_user = uequal(action, "user");
    size_t first = 1;
    struct aether_identity identity = {0};
    if (as_user) {
        if (line->count < 4 ||
            !identity_from(line->words[1], line->words[2], &identity))
            return AETHER_INVALID;
        first = 3;
        path = line->words[first];
    }
    bool platform = uequal(action, "platform");
    bool switching = uequal(action, "switch-root");
    bool run = uequal(action, "run");
    bool app = as_user || switching || run || uequal(action, "program");
    if (root.channel && (is_bus || platform || switching))
        return AETHER_DENIED;
    if (switching) {
        if (*path != '/')
            return AETHER_INVALID;
        int status = tree_connect(&root, bus, "fs/root", 0);
        if (status)
            return status;
    }
    if (!is_bus && !platform && !app && !uequal(action, "service"))
        return AETHER_INVALID;
    int64_t endpoint = is_bus ? registry() : (int64_t)(app ? client : bus);
    if (endpoint < 0)
        return (int)endpoint;
    size_t length = strlen(path) + 1;
    struct child *child = umalloc(sizeof(*child) + length);
    if (!child)
        return AETHER_NO_MEMORY;
    const struct aether_spawn_options options = {
        .argument_count = (uint32_t)(line->count - first),
        .argv = (const char *const *)(line->words + first),
        .environment_count = app ? (uint32_t)variables : 0,
        .envp = app ? (const char *const *)environment : NULL,
        .inherit = app && directory ? inherit_directory : NULL,
        .context = directory,
        .stack_size = app || root.channel ? 2U * 1024 * 1024 : 0,
        .image_memory = boot->initramfs,
        .archive = platform ? boot->initramfs : 0,
        .devices = platform ? boot->devices : 0,
        .ddi = platform ? driver : 0,
        .ddi_rights = platform ? AMBUS_CHANNEL_RIGHTS : 0,
        .management = platform    ? management
                      : switching ? bus
                                  : 0,
        .reserved = as_user ? AETHER_SPAWN_IDENTITY : app ? 0 : AETHER_SPAWN_SERVICE,
        .identity = identity,
        .endpoint = (aether_handle_t)endpoint,
        .endpoint_rights = is_bus ? AETHER_RIGHT_READ | AETHER_RIGHT_MAP
                                  : AMBUS_CHANNEL_RIGHTS};
    int64_t handle = root.channel
                         ? spawn_from_root(path, &options)
                         : aether_process_spawn(&archive, path, &options);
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
    return run ? supervise(path) : AETHER_OK;
}

int aether_main(const struct aether_bootstrap *boot) {
    if (boot->version != AETHER_BOOT_VERSION || boot->size != sizeof(*boot))
        return AETHER_NOT_SUPPORTED;
    struct aether_archive_entry configuration = {0};
    int status;
    const char *path = "/etc/aether/boot.conf";
    bool second = !boot->initramfs;
    if (second) {
        if (!boot->endpoint || !boot->management)
            return AETHER_DENIED;
        bus = boot->management;
        client = boot->endpoint;
        path = "/etc/aether/init.conf";
        status = tree_connect(&root, bus, "fs/root", 0);
        struct tree_info info;
        if (!status)
            status = tree_lookup(&root, path, true, &info);
        if (!status) {
            int64_t memory = tree_snapshot(&root, info.id, &info);
            if (memory < 0)
                status = (int)memory;
            else {
                if (!info.size || info.size > SIZE_MAX - AETHER_PAGE_SIZE)
                    status = AETHER_INVALID;
                else {
                    size_t length = ((size_t)info.size + AETHER_PAGE_SIZE - 1) &
                                    ~(size_t)(AETHER_PAGE_SIZE - 1);
                    int64_t address =
                        aether_map_any(0, (aether_handle_t)memory, 0, length,
                                       AETHER_PROT_READ);
                    if (address < 0)
                        status = (int)address;
                    else {
                        configuration.data = (const void *)(uintptr_t)address;
                        configuration.size = (size_t)info.size;
                    }
                }
                (void)aether_destroy_handle((aether_handle_t)memory);
            }
        }
    } else {
        status = uarchive_map(boot, &archive);
        if (!status)
            status = aether_archive_find(&archive, path + 1, &configuration);
    }
    if (status) {
        report("cannot load", path, status);
        return status;
    }
    const char *defaults[] = {"PATH=/bin:/usr/bin", "HOME=/", "TERM=dumb",
                              "USER=root", "PWD=/"};
    for (size_t i = 0; i < sizeof(defaults) / sizeof(*defaults); ++i) {
        status = set_variable(defaults[i]);
        if (status)
            return status;
    }
    size_t cursor = 0;
    struct uline line;
    while ((status = uline_next(&configuration, &cursor, &line)) == AETHER_OK) {
        status = launch(boot, &line);
        if (status) {
            size_t subject = uequal(line.words[0], "user") ? 3 : 1;
            report(line.words[0], line.count > subject ? line.words[subject] : "",
                   status);
        }
        uline_free(&line);
        if (status)
            return status;
        if (!second && root.channel) {
            status = AETHER_NOT_FOUND;
            break;
        }
    }
    for (size_t i = 0; i < variables; ++i)
        ufree(environment[i]);
    ufree(environment);
    ufree(directory);
    if (status != AETHER_NOT_FOUND)
        return status;
    if (root.channel)
        device_disconnect(&root);
    if (second)
        (void)aether_unmap(0, (uintptr_t)configuration.data,
                           (configuration.size + AETHER_PAGE_SIZE - 1) &
                               ~(size_t)(AETHER_PAGE_SIZE - 1));
    else {
        uarchive_unmap(&archive);
        (void)aether_destroy_handle(boot->initramfs);
    }
    if (bus)
        (void)aether_destroy_handle(bus);
    if (client)
        (void)aether_destroy_handle(client);
    if (management)
        (void)aether_destroy_handle(management);
    const char *ready =
        second ? "init: root filesystem services started"
               : "init: initramfs mounted; native services started";
    (void)aether_log_print(AETHER_LOG_INFO, ready, strlen(ready));
    return supervise(NULL);
}
