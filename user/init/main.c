#include <aether/boot.h>
#include <aether/framebuffer.h>
#include <aether/exec.h>
#include <aether/process.h>
#include <aether/syscall.h>
#include <aether/ipc.h>
#include <aether/posix.h>
#include <stdbool.h>
#include <aether/ambus.h>
#include "program.h"

#define SERVICE_LIMIT 64
#define SERVICE_NAME_LIMIT 64
#define SERVICE_MESSAGE_LIMIT 256

static void report(const char *message) {
    size_t length = 0;
    while (message[length] != 0)
        ++length;
    (void)aether_log_print(AETHER_LOG_ERROR, message, length);
}

static void warn(const char *message) {
    size_t length = 0;
    while (message[length] != 0)
        ++length;
    (void)aether_log_print(AETHER_LOG_WARN, message, length);
}

static void append(char *text, size_t *length, const char *source) {
    while (*source != 0) {
        if (*length + 1 >= SERVICE_MESSAGE_LIMIT)
            return;
        text[(*length)++] = *source++;
    }
}

static void append_number(char *text, size_t *length, uint64_t value) {
    char digits[24];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count != 0) {
        if (*length + 1 >= SERVICE_MESSAGE_LIMIT)
            return;
        text[(*length)++] = digits[--count];
    }
}

static void report_error(const char *message, int64_t code) {
    char text[SERVICE_MESSAGE_LIMIT];
    size_t length = 0;
    append(text, &length, message);
    append(text, &length, " (");
    if (code < 0) {
        append(text, &length, "-");
        code = -code;
    }
    append_number(text, &length, (uint64_t)code);
    append(text, &length, ")");
    (void)aether_log_print(AETHER_LOG_ERROR, text, length);
}

static void warn_error(const char *message, int64_t code) {
    char text[SERVICE_MESSAGE_LIMIT];
    size_t length = 0;
    append(text, &length, message);
    append(text, &length, " (");
    if (code < 0) {
        append(text, &length, "-");
        code = -code;
    }
    append_number(text, &length, (uint64_t)code);
    append(text, &length, ")");
    (void)aether_log_print(AETHER_LOG_WARN, text, length);
}

static void report_exit(const char *service,
                        const struct aether_program_info *state) {
    char text[SERVICE_MESSAGE_LIMIT];
    size_t length = 0;
    append(text, &length, "init: ");
    append(text, &length, service);
    append(text, &length, " exited with reason ");
    append_number(text, &length, state->exit_reason);
    append(text, &length, " and code ");
    append_number(text, &length,
                  state->exit_code < 0 ? (uint64_t)(-state->exit_code)
                                       : (uint64_t)state->exit_code);
    (void)aether_log_print(AETHER_LOG_ERROR, text, length);
}

static bool starts_with(const uint8_t *data, size_t size, const char *prefix) {
    size_t index = 0;
    while (prefix[index] != 0) {
        if (index >= size || data[index] != (uint8_t)prefix[index])
            return false;
        ++index;
    }
    return true;
}

static bool same(const char *left, const char *right) {
    while (*left != 0 && *left == *right) {
        ++left;
        ++right;
    }
    return *left == *right;
}

/* Whether the boot has been handed to the POSIX init. */
static bool handed_over;

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size != sizeof(*bootstrap))
        return AETHER_NOT_SUPPORTED;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return AETHER_INVALID;
    struct aether_framebuffer_info framebuffer;
    bool has_framebuffer =
        aether_get_kernel_info(AETHER_INFO_FRAMEBUFFER, 0, &framebuffer,
                               sizeof(framebuffer)) == sizeof(framebuffer);
    uint64_t length = (bootstrap->initramfs_size + info.page_size - 1) &
                      ~((uint64_t)info.page_size - 1);
    int64_t image =
        aether_map_any(0, bootstrap->initramfs, 0, length, AETHER_PROT_READ);
    if (image < 0)
        return (int)image;
    struct aether_archive archive;
    int result = aether_archive_open(&archive, (void *)(uintptr_t)image,
                                     bootstrap->initramfs_size);
    if (result != AETHER_OK)
        return result;
    struct aether_archive_entry configuration;
    result =
        aether_archive_find(&archive, "etc/aether/boot.conf", &configuration);
    if (result != AETHER_OK) {
        report("init: missing /etc/aether/boot.conf");
        return result;
    }
    aether_handle_t services[SERVICE_LIMIT];
    static char names[SERVICE_LIMIT][SERVICE_NAME_LIMIT];
    size_t count = 0;
    aether_handle_t bus_queue = 0;
    aether_handle_t bus_channel = 0;
    aether_handle_t management_channel = 0;
    size_t cursor = 0;
    while (cursor < configuration.size) {
        size_t start = cursor;
        while (cursor < configuration.size &&
               configuration.data[cursor] != '\n')
            ++cursor;
        size_t end = cursor;
        if (cursor < configuration.size)
            ++cursor;
        while (start < end && (configuration.data[start] == ' ' ||
                               configuration.data[start] == '\t'))
            ++start;
        while (end > start && (configuration.data[end - 1] == '\r' ||
                               configuration.data[end - 1] == ' '))
            --end;
        if (start == end || configuration.data[start] == '#')
            continue;
        bool firmware_selected = true;
        if (starts_with(configuration.data + start, end - start, "dtb ")) {
            firmware_selected = info.firmware_source == AETHER_FIRMWARE_DTB;
            start += 4;
        } else if (starts_with(configuration.data + start, end - start,
                               "acpi ")) {
            firmware_selected = info.firmware_source == AETHER_FIRMWARE_ACPI;
            start += 5;
        } else if (starts_with(configuration.data + start, end - start,
                               "framebuffer ")) {
            firmware_selected = has_framebuffer;
            start += 12;
        }
        if (!firmware_selected)
            continue;
        bool optional = false;
        bool sysv = false;
        bool admin = false;
        /* Modifiers may be written in either order (`optional admin driver` and `admin optional driver` are equivalent), while duplicate modifiers remain configuration errors. */
        for (;;) {
            if (starts_with(configuration.data + start, end - start,
                            "optional ")) {
                if (optional)
                    return AETHER_INVALID;
                optional = true;
                start += 9;
            } else if (starts_with(configuration.data + start, end - start,
                                   "sysv ")) {
                if (sysv)
                    return AETHER_INVALID;
                sysv = true;
                start += 5;
            } else if (starts_with(configuration.data + start, end - start,
                                   "admin ")) {
                if (admin)
                    return AETHER_INVALID;
                admin = true;
                start += 6;
            } else {
                break;
            }
        }
        bool is_bus =
            starts_with(configuration.data + start, end - start, "bus ");
        bool wait_service =
            starts_with(configuration.data + start, end - start, "await ");
        bool wait_exit =
            starts_with(configuration.data + start, end - start, "wait ");
        bool is_driver =
            starts_with(configuration.data + start, end - start, "driver ");
        bool is_stdio =
            starts_with(configuration.data + start, end - start, "stdio ");
        bool is_session =
            starts_with(configuration.data + start, end - start, "session ");
        bool is_init = is_session || starts_with(configuration.data + start,
                                                 end - start, "init ");
        bool is_program = is_init || starts_with(configuration.data + start,
                                                 end - start, "program ");
        bool is_environment =
            starts_with(configuration.data + start, end - start, "env ");
        if (optional && is_bus)
            return AETHER_INVALID;
        if (admin && (is_bus || is_stdio || is_program || is_environment ||
                      wait_service || wait_exit))
            return AETHER_INVALID;
        if (sysv && (is_stdio || is_program || is_environment || wait_service ||
                     wait_exit))
            return AETHER_INVALID;
        if (is_bus)
            start += 4;
        else if (wait_service)
            start += 6;
        else if (wait_exit)
            start += 5;
        else if (is_driver)
            start += 7;
        else if (is_stdio)
            start += 6;
        else if (is_program)
            start += is_init && !is_session ? 5 : 8;
        else if (is_environment)
            start += 4;
        else if (starts_with(configuration.data + start, end - start,
                             "service "))
            start += 8;
        else
            return AETHER_INVALID;
        if (is_bus) {
            if (bus_queue != 0)
                return AETHER_EXISTS;
            int64_t created = aether_queue_create(64);
            if (created < 0)
                return (int)created;
            bus_queue = (uint64_t)created;
            created = aether_channel_create(bus_queue);
            if (created < 0)
                return (int)created;
            bus_channel = (uint64_t)created;
            created =
                aether_channel_create_tagged(bus_queue, AMBUS_MANAGEMENT_TAG);
            if (created < 0)
                return (int)created;
            management_channel = (uint64_t)created;
        } else if (bus_channel == 0) {
            return AETHER_NOT_FOUND;
        }
        char path[256];
        if (end - start >= sizeof(path) ||
            (!wait_service && !wait_exit && !is_stdio && !is_program &&
             !is_environment && count == SERVICE_LIMIT)) {
            report("init: boot configuration exceeds capacity");
            return AETHER_LIMIT;
        }
        for (size_t index = 0; index < end - start; ++index)
            path[index] = (char)configuration.data[start + index];
        path[end - start] = 0;
        /* `wait` stops the boot until a service that was started earlier has finished, and then forgets it: the handle is released here rather than kept for the monitoring loop below, because a service that was waited for has already been accounted for and reporting it a second time as a death would be wrong. */
        if (wait_exit) {
            size_t index = 0;
            while (index < count && !same(names[index], path))
                ++index;
            if (index == count) {
                report("init: no such started service to wait for");
                report(path);
                return AETHER_NOT_FOUND;
            }
            for (;;) {
                struct aether_program_info state;
                result = aether_program_info(services[index], &state);
                if (result != AETHER_OK)
                    return result;
                if (state.state == AETHER_PROGRAM_DEAD) {
                    if (state.exit_reason != AETHER_EXIT_NORMAL ||
                        state.exit_code != 0)
                        report_exit(names[index], &state);
                    break;
                }
                (void)aether_wait_queues(
                    NULL, 0,
                    (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                        UINT64_C(100000000));
            }
            (void)aether_destroy_handle(services[index]);
            --count;
            services[index] = services[count];
            for (size_t name = 0; name < SERVICE_NAME_LIMIT; ++name)
                names[index][name] = names[count][name];
            continue;
        }
        if (is_stdio || is_program || is_environment) {
            uint32_t flags =
                is_init ? AETHER_POSIX_SPAWN_INIT | AETHER_POSIX_SPAWN_SETSID : 0;
            if (is_session)
                flags |= AETHER_POSIX_SPAWN_CTTY;
            result = is_environment ? init_program_environment(path)
                     : is_stdio ? init_standard_streams(bootstrap, bus_channel,
                                                        path, info.page_size)
                                : init_program_start(path, flags);
            if (result != AETHER_OK) {
                if (!optional) {
                    report_error("init: cannot configure or start POSIX program", result);
                    report(path);
                    return result;
                }
                warn_error("init: optional POSIX entry unavailable", result);
                warn(path);
            }
            if (is_init && result == AETHER_OK && !handed_over) {
                (void)aether_unmap(0, (uint64_t)image, length);
                (void)aether_destroy_handle(bootstrap->initramfs);
                handed_over = true;
                const char handed[] =
                    "init: the boot is handed over; the initramfs was released";
                (void)aether_log_print(AETHER_LOG_INFO, handed,
                                       sizeof(handed) - 1);
            }
            continue;
        }
        if (wait_service) {
            int64_t endpoint =
                ambus_resolve(bus_channel, path,
                              optional ? UINT64_C(2000000000) :
                                         UINT64_C(5000000000));
            if (endpoint < 0) {
                if (!optional) {
                    report_error("init: service readiness failed", endpoint);
                    report(path);
                    return (int)endpoint;
                }
                warn_error("init: optional service is unavailable", endpoint);
                warn(path);
                continue;
            }
            (void)aether_destroy_handle((uint64_t)endpoint);
            continue;
        }
        /* A service is a program off the image in memory, and once the boot has been handed over that image is gone -- both the mapping it was read through and the archive this would be named in. */
        if (handed_over) {
            report("init: no initramfs left to start this service from");
            report(path);
            return AETHER_NOT_FOUND;
        }
        /* Native services can choose their boot policy through arguments,
           just as a POSIX session can. The archive lookup uses argv[0]. */
        const char *service_arguments[sizeof(path) / 2U];
        uint32_t service_argument_count = 0;
        char *word = path;
        while (*word != 0) {
            while (*word == ' ' || *word == '\t') ++word;
            if (*word == 0) break;
            if (service_argument_count == sizeof(service_arguments) / sizeof(service_arguments[0]))
                return AETHER_LIMIT;
            service_arguments[service_argument_count++] = word;
            while (*word != 0 && *word != ' ' && *word != '\t') ++word;
            if (*word != 0) *word++ = 0;
        }
        const struct aether_spawn_options options = {
            .argument_count = service_argument_count,
            .argv = service_arguments,
            .abi = sysv ? AETHER_EXEC_SYSV : AETHER_EXEC_NATIVE,
            .archive = is_driver || same(service_arguments[0], "/sbin/posix.elf")
                           ? bootstrap->initramfs : 0,
            .image_memory = bootstrap->initramfs,
            .devices = is_driver ? bootstrap->devices : 0,
            .management = admin ? management_channel : 0,
            .reserved = is_stdio || is_program || is_environment
                            ? 0
                            : AETHER_SPAWN_SERVICE,
            .endpoint = is_bus ? bus_queue : bus_channel,
            .endpoint_rights = is_bus ? AETHER_RIGHT_READ | AETHER_RIGHT_MAP
                                      : AETHER_RIGHT_WRITE |
                                            AETHER_RIGHT_TRANSFER |
                                            AETHER_RIGHT_DUPLICATE};
        int64_t handle = aether_process_spawn(&archive, path, &options);
        if (handle < 0) {
            if (!optional) {
                report_error("init: cannot start configured service", handle);
                report(path);
                return (int)handle;
            }
            warn_error("init: optional service unavailable", handle);
            warn(path);
            continue;
        }
        size_t name_length = end - start;
        if (name_length >= SERVICE_NAME_LIMIT)
            name_length = SERVICE_NAME_LIMIT - 1;
        for (size_t index = 0; index < name_length; ++index)
            names[count][index] = path[index];
        names[count][name_length] = 0;
        services[count++] = (uint64_t)handle;
    }
    if (bus_queue != 0)
        (void)aether_destroy_handle(bus_queue);
    if (bus_channel != 0)
        (void)aether_destroy_handle(bus_channel);
    if (management_channel != 0)
        (void)aether_destroy_handle(management_channel);
    const char ready[] = "init: initramfs mounted; native services started";
    (void)aether_log_print(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
    while (count != 0 || init_programs_pending()) {
        for (size_t index = 0; index < count;) {
            struct aether_program_info state;
            result = aether_program_info(services[index], &state);
            if (result != AETHER_OK)
                return result;
            if (state.state == AETHER_PROGRAM_DEAD) {
                if (state.exit_reason != AETHER_EXIT_NORMAL ||
                    state.exit_code != 0)
                    report_exit(names[index], &state);
                (void)aether_destroy_handle(services[index]);
                --count;
                services[index] = services[count];
                for (size_t name = 0; name < SERVICE_NAME_LIMIT; ++name)
                    names[index][name] = names[count][name];
            } else {
                ++index;
            }
        }
        bool failed;
        bool session_failed;
        uint32_t reaped;
        result = init_program_poll(&failed, &session_failed, &reaped);
        if (result != AETHER_OK) {
            report_error("init: cannot supervise POSIX programs", result);
            return result;
        }
        /* The bootstrap program is the first one this configuration started, and the machine exists to run it: when it exits there is nothing left to supervise, so init powers the machine off. */
        if (reaped != 0 && reaped == init_program_bootstrap_pid()) {
            char message[SERVICE_MESSAGE_LIMIT];
            size_t at = 0;
            append(message, &at,
                   "init: bootstrap program exited with wait status ");
            append_number(message, &at, init_program_bootstrap_status());
            append(message, &at, "; powering off");
            (void)aether_log_print(AETHER_LOG_INFO, message, at);
            /* Long enough for the console to show why the machine went off. */
            (void)aether_wait_queues(
                NULL, 0,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    UINT64_C(5000000000));
            aether_system_shutdown();
        }
        if (failed)
            report("init: POSIX program exited unsuccessfully");
        if (session_failed)
            warn("init: interactive session ended with a non-zero status");
        if (count != 0 || init_programs_pending())
            (void)aether_wait_queues(
                NULL, 0,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    UINT64_C(100000000));
    }
    return AETHER_OK;
}
