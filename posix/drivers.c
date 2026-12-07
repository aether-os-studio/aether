#include "drivers.h"
#include "fsclient.h"
#include "loader.h"
#include "pci.h"
#include "usbclient.h"
#include "vfs.h"
#include "work.h"
#include <aether/ambus.h>
#include <aether/device.h>
#include <aether/exec.h>
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>

#define RULES "/etc/drivers.d"
#define SECOND UINT64_C(1000000000)
#define DRIVER_ATTEMPTS 3U
/* Request identifiers below 2 and the pager's high range are reserved. */
#define DRIVER_FS_COOKIE UINT64_C(1)

struct rule {
    struct rule *next;
    size_t priority;
    bool admin;
    char *alias, *program;
};

struct config_file {
    struct config_file *next;
    char name[AETHER_POSIX_NAME_MAX];
    char text[];
};

struct device {
    struct device *next;
    const struct rule *rule;
    aether_handle_t child;
    uint64_t retry;
    unsigned attempts;
    bool seen, present, pci;
    char name[AMBUS_NAME_SIZE];
};

static const struct aether_bootstrap *boot;
static aether_handle_t firmware;
static struct rule *rules;
static struct device *devices;

static void report(enum aether_log_level level, const char *verb,
                   const char *name, const char *path, int64_t status) {
    char message[256];
    int length = usnprintf(message, sizeof(message), "drivers: %s %s %s (%lld)",
                           verb, name, path, (long long)status);
    if (length > 0)
        (void)aether_log_print(level, message,
                               strnlen(message, sizeof(message)));
}

void posix_drivers_init(const struct aether_bootstrap *bootstrap,
                        const struct aether_archive *archive) {
    boot = bootstrap;
    struct aether_archive_entry directory;
    if (aether_archive_find(archive, "lib/firmware", &directory) != AETHER_OK)
        return;
    int64_t result = aether_duplicate_handle(
        boot->initramfs, 0,
        AETHER_RIGHT_READ | AETHER_RIGHT_MAP | AETHER_RIGHT_DUPLICATE |
            AETHER_RIGHT_TRANSFER);
    if (result > 0)
        firmware = (aether_handle_t)result;
    else
        report(AETHER_LOG_WARN, "cannot retain", "boot", "firmware", result);
}

/* A rule may grant native device capabilities. Only accept paths whose
 * ancestors and destination can be changed by root alone. */
static int trusted(char *path, uint32_t type,
                   struct aether_archive_entry *entry) {
    if (path[0] != '/' || !path[1])
        return AETHER_INVALID;
    char *part = path + 1;
    for (char *at = part;; ++at) {
        if (*at && *at != '/')
            continue;
        size_t length = (size_t)(at - part);
        if (!length || (length == 1 && part[0] == '.') ||
            (length == 2 && part[0] == '.' && part[1] == '.'))
            return AETHER_INVALID;
        char end = *at;
        *at = 0;
        int result = posix_vfs_lookup(path, entry);
        *at = end;
        if (result != AETHER_OK)
            return result;
        if (entry->uid || (entry->mode & 0022U) ||
            (entry->mode & 0170000U) != (end ? 0040000U : type))
            return AETHER_DENIED;
        if (!end)
            return AETHER_OK;
        part = at + 1;
    }
}

static int collect_configs(struct config_file **files) {
    struct aether_archive_entry entry;
    char directory[] = RULES;
    int result = trusted(directory, 0040000U, &entry);
    if (result != AETHER_OK)
        return result == AETHER_NOT_FOUND ? AETHER_OK : result;
    for (uint64_t cursor = 0;;) {
        char name[AETHER_POSIX_NAME_MAX] = {0};
        result = posix_vfs_next(directory, &cursor, &entry, name);
        if (result != AETHER_OK)
            return result == AETHER_NOT_FOUND ? AETHER_OK : result;
        size_t length = strnlen(name, sizeof(name));
        if (length <= 5 || length == sizeof(name) ||
            memcmp(name + length - 5, ".conf", 5))
            continue;
        char path[sizeof(RULES) + sizeof(name)];
        usnprintf(path, sizeof(path), "%s/%s", RULES, name);
        /* READDIR only carries the type and inode, without mode or size. */
        result = posix_vfs_lookup(path, &entry);
        if (result == AETHER_NOT_FOUND)
            continue;
        if (result != AETHER_OK)
            return result;
        if (entry.uid || (entry.mode & 0170022U) != 0100000U ||
            entry.size > AETHER_POSIX_TRANSFER_MAX) {
            report(AETHER_LOG_WARN, "ignoring config", name, "", AETHER_DENIED);
            continue;
        }
        struct config_file *file =
            umalloc(sizeof(*file) + (size_t)entry.size + 1);
        if (!file)
            return AETHER_NO_MEMORY;
        size_t bytes;
        result = posix_loader_head(&entry, (void *)file->text,
                                   entry.size ? (size_t)entry.size : 1, &bytes);
        if (result != AETHER_OK || bytes != entry.size) {
            ufree(file);
            return result != AETHER_OK ? result : AETHER_INVALID;
        }
        file->text[bytes] = 0;
        memcpy(file->name, name, sizeof(file->name));
        struct config_file **at = files;
        while (*at && memcmp((*at)->name, name, sizeof(name)) < 0)
            at = &(*at)->next;
        file->next = *at;
        *at = file;
    }
}

static char *field(char **cursor) {
    char *start = *cursor;
    while (*start == ' ' || *start == '\t' || *start == '\r')
        ++start;
    char *end = start;
    while (*end && *end != ' ' && *end != '\t' && *end != '\r')
        ++end;
    *cursor = *end ? end + 1 : end;
    *end = 0;
    return start;
}

static void parse_configs(struct config_file *files) {
    size_t priority = 0;
    struct rule **tail = &rules;
    for (struct config_file *file = files; file; file = file->next) {
        char *line = file->text;
        while (*line) {
            char *rest = line;
            while (*rest && *rest != '\n')
                ++rest;
            char *next = *rest ? rest + 1 : rest;
            *rest = 0;
            for (rest = line; *rest && *rest != '#'; ++rest) {
            }
            *rest = 0;
            rest = line;
            char *alias = field(&rest);
            char *program = field(&rest);
            char *option = field(&rest);
            line = next;
            if (!*alias)
                continue;
            bool admin = strlen(option) == sizeof("admin") - 1 &&
                         !memcmp(option, "admin", sizeof("admin") - 1);
            if ((strlen(alias) < 4 ||
                 (memcmp(alias, "pci:", 4) && memcmp(alias, "usb:", 4))) ||
                program[0] != '/' || (option[0] && !admin) || *field(&rest)) {
                report(AETHER_LOG_WARN, "invalid rule", file->name, alias,
                       AETHER_INVALID);
                continue;
            }
            struct rule *rule = umalloc(sizeof(*rule));
            if (!rule) {
                report(AETHER_LOG_WARN, "cannot load config", file->name, "",
                       AETHER_NO_MEMORY);
                return;
            }
            *rule = (struct rule){.priority = priority++,
                                  .admin = admin,
                                  .alias = alias,
                                  .program = program};
            *tail = rule;
            tail = &rule->next;
        }
    }
}

/* Linux modalias patterns use literals, '?' and '*'. */
static bool matches(const char *alias, const char *pattern) {
    const char *star = NULL, *retry = NULL;
    while (*alias) {
        if (*pattern == '*') {
            star = ++pattern;
            retry = alias;
        } else if (*pattern == *alias || *pattern == '?') {
            ++pattern;
            ++alias;
        } else if (star) {
            pattern = star;
            alias = ++retry;
        } else {
            return false;
        }
    }
    while (*pattern == '*')
        ++pattern;
    return !*pattern;
}

static void consider(const char *name, const char *alias, bool pci) {
    size_t length = strlen(name) + 1;
    struct device *device = devices;
    while (device && memcmp(device->name, name, length))
        device = device->next;
    if (device) {
        device->seen = true;
        if (device->attempts || device->child)
            return;
    }
    for (const struct rule *rule = rules; rule; rule = rule->next) {
        if (device && rule->priority >= device->rule->priority)
            break;
        if (!matches(alias, rule->alias))
            continue;
        if (!device) {
            device = ucalloc(1, sizeof(*device));
            if (!device)
                return;
            memcpy(device->name, name, length);
            device->pci = pci;
            device->seen = true;
            device->next = devices;
            devices = device;
        }
        device->rule = rule;
        return;
    }
}

static bool scan_usb(void) {
    static struct posix_usb_match *matches;
    static size_t room;
    size_t count = posix_usbclient_matches(matches, room);
    if (count > room) {
        struct posix_usb_match *larger = ucalloc(count, sizeof(*matches));
        if (!larger)
            return false;
        ufree(matches);
        matches = larger;
        room = count;
        count = posix_usbclient_matches(matches, room);
        if (count > room)
            return false;
    }
    for (size_t index = 0; index < count; ++index)
        consider(matches[index].name, matches[index].alias, false);
    return true;
}

static void scan_pci(void) {
    if (!boot->devices)
        return;
    struct aether_device_info info;
    char previous[POSIX_PCI_SLOT_SIZE] = {0};
    for (uint64_t offset = 0;
         aether_get_kernel_info(AETHER_INFO_DEVICES, offset, &info,
                                sizeof(info)) == sizeof(info);
         offset += sizeof(info)) {
        if (info.kind != AETHER_DEVICE_PCI_BAR)
            continue;
        char slot[POSIX_PCI_SLOT_SIZE], alias[POSIX_PCI_ALIAS_SIZE];
        if (posix_pci_describe(boot->devices, &info, slot, alias) < 0 ||
            !memcmp(previous, slot, sizeof(previous)))
            continue;
        memcpy(previous, slot, sizeof(previous));
        consider(slot, alias, true);
    }
}

static int64_t start(const struct device *device) {
    const struct rule *rule = device->rule;
    int result = posix_fsclient_begin_serial(DRIVER_FS_COOKIE);
    if (result != AETHER_OK)
        return result;
    struct aether_archive_entry entry;
    char path[AETHER_POSIX_PATH_MAX];
    size_t length = strlen(rule->program);
    int64_t child = AETHER_INVALID;
    if (length < sizeof(path)) {
        memcpy(path, rule->program, length + 1);
        child = trusted(path, 0100000U, &entry);
    }
    if (child == AETHER_OK &&
        ((entry.mode & 0111U) == 0 ||
         (posix_vfs_mount_flags(path) & AETHER_POSIX_MOUNT_NOEXEC)))
        child = AETHER_DENIED;
    if (child == AETHER_OK) {
        struct posix_loader loader = {0};
        struct aether_image_source source;
        const char *argv[] = {path, device->name};
        child = posix_loader_source(NULL, &entry, &loader, &source);
        if (child == AETHER_OK)
            child = aether_process_prepare_source(
                &source, path,
                &(const struct aether_spawn_options){
                    .archive = firmware,
                    .initramfs_size = firmware ? boot->initramfs_size : 0,
                    .endpoint = boot->endpoint,
                    .endpoint_rights = AETHER_RIGHT_WRITE |
                                       AETHER_RIGHT_TRANSFER |
                                       AETHER_RIGHT_DUPLICATE,
                    .devices = device->pci ? boot->devices : 0,
                    .management = rule->admin ? boot->management : 0,
                    .reserved = AETHER_SPAWN_SERVICE,
                    .abi = AETHER_EXEC_NATIVE,
                    .argument_count = 2,
                    .argv = argv});
        posix_loader_release(&loader);
    }
    posix_fsclient_finish();
    if (child > 0) {
        result = aether_unblock_thread((aether_handle_t)child);
        if (result != AETHER_OK) {
            (void)aether_stop_thread((aether_handle_t)child, 0);
            (void)aether_destroy_handle((aether_handle_t)child);
            child = result;
        }
    }
    return child;
}

static void reconcile(uint64_t now, bool usb_scanned) {
    for (struct device **at = &devices; *at;) {
        struct device *device = *at;
        if (!device->pci && !usb_scanned) {
            at = &device->next;
            continue;
        }
        const char *path = device->rule->program;
        struct aether_program_info state;
        if (device->child &&
            aether_program_info(device->child, &state) == AETHER_OK &&
            state.state == AETHER_PROGRAM_DEAD) {
            report(AETHER_LOG_INFO, "exited", device->name, path,
                   state.exit_code);
            (void)aether_destroy_handle(device->child);
            device->child = 0;
            if (device->present && state.exit_reason == AETHER_EXIT_NORMAL &&
                state.exit_code == 0)
                device->attempts = DRIVER_ATTEMPTS;
            device->retry = now + 2 * SECOND;
        }
        if (!device->seen && !device->child) {
            *at = device->next;
            ufree(device);
            continue;
        }
        if (device->seen && !device->present) {
            device->attempts = 0;
            device->retry = now;
        }
        if (device->seen && !device->child && now >= device->retry &&
            device->attempts < DRIVER_ATTEMPTS) {
            int64_t child = start(device);
            if (child > 0) {
                device->child = (aether_handle_t)child;
                ++device->attempts;
                report(AETHER_LOG_INFO, "started", device->name, path, 0);
            } else if (child != AETHER_BUSY) {
                if (child != AETHER_TIMED_OUT && child != AETHER_CLOSED)
                    ++device->attempts;
                device->retry = now + 2 * SECOND;
                report(AETHER_LOG_WARN, "cannot start", device->name, path,
                       child);
            }
        }
        device->present = device->seen;
        device->seen = false;
        at = &device->next;
    }
}

static void delay(uint64_t duration) {
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    (void)aether_wait_queues(NULL, 0, now + duration);
}

void posix_drivers_run(void) {
    while (posix_vfs_image_is_root())
        delay(SECOND / 4);
    struct config_file *files = NULL;
    for (;;) {
        int result = posix_fsclient_begin_serial(DRIVER_FS_COOKIE);
        if (!result) {
            result = collect_configs(&files);
            posix_fsclient_finish();
        }
        if (!result)
            break;
        while (files) {
            struct config_file *next = files->next;
            ufree(files);
            files = next;
        }
        if (result != AETHER_BUSY && result != AETHER_TIMED_OUT) {
            report(AETHER_LOG_WARN, "cannot read", RULES, "", result);
            break;
        }
        delay(SECOND);
    }
    parse_configs(files);
    if (!rules) {
        while (files) {
            struct config_file *next = files->next;
            ufree(files);
            files = next;
        }
        if (firmware)
            (void)aether_destroy_handle(firmware);
        return;
    }
    for (;;) {
        scan_pci();
        bool usb_scanned = scan_usb();
        reconcile((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC), usb_scanned);
        delay(SECOND / 2);
    }
}
