#include "uevent.h"
#include "hotplug.h"

#include "nodes.h"
#include "inet.h"
#include "sysfs.h"
#include "socket.h"
#include <aether/format.h>
#include <aether/input.h>
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/umalloc.h>

/* The room one record takes: the longest every part of it can be, added up. */
#define UEVENT_PATH_MAX                                                        \
    (sizeof("/class/") + POSIX_DEVICE_SUBSYSTEM_MAX + 1U +                     \
     AETHER_POSIX_NAME_MAX)
/* What an event says happened, which is the first word of every record. */
#define UEVENT_ACTION_ADD "add"
#define UEVENT_ACTION_CHANGE "change"
#define UEVENT_ACTION_REMOVE "remove"
#define UEVENT_ACTION_MAX (sizeof(UEVENT_ACTION_REMOVE) - 1U)
#define UEVENT_ACTION UEVENT_ACTION_ADD
/* Twenty is the most digits a 64-bit value has in decimal, and there are three
 * numbers a record ends with. */
#define UEVENT_NUMBER_MAX 20U
#define UEVENT_RECORD_MAX                                                      \
    (sizeof(UEVENT_ACTION) + 1U + UEVENT_PATH_MAX + /* header */               \
     sizeof("ACTION=" UEVENT_ACTION) + sizeof("DEVPATH=") + UEVENT_PATH_MAX +  \
     sizeof("SUBSYSTEM=") + POSIX_DEVICE_SUBSYSTEM_MAX + sizeof("DEVNAME=") +  \
     AETHER_POSIX_NAME_MAX + (sizeof("MAJOR=") + UEVENT_NUMBER_MAX) +          \
     (sizeof("MINOR=") + UEVENT_NUMBER_MAX) + sizeof("DEVTYPE=drm_minor") +    \
     (sizeof("SEQNUM=") + UEVENT_NUMBER_MAX))

/* Where the last record's number is. */
static _Atomic uint64_t uevent_sequence;

/* The last part of a path, which is what a device's place in the device tree
 * is named by: `/dev/dri/card0` is `card0`, under `drm`. */
static const char *basename_of(const char *name) {
    const char *base = name;
    for (const char *at = name; *at != 0; ++at) {
        if (*at == '/')
            base = at + 1;
    }
    return base;
}

/* Add a fixed piece of a record, and a number as a decimal. */
static size_t append(char *record, size_t used, const char *part) {
    while (*part != 0)
        record[used++] = *part++;
    return used;
}

static size_t append_number(char *record, size_t used, uint64_t value) {
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (int)(value % 10U));
        value /= 10U;
    } while (value != 0);
    while (count != 0)
        record[used++] = digits[--count];
    return used;
}

static bool drm_subsystem(const char *subsystem) {
    static const char name[] = "drm";
    for (size_t index = 0; index < sizeof(name); ++index) {
        if (subsystem[index] != name[index])
            return false;
        if (name[index] == 0)
            return true;
    }
    return false;
}

/* One record, as the kernel writes it. */
static size_t build(char *record, const struct posix_device *device,
                    const char *action, uint64_t sequence) {
    char path[UEVENT_PATH_MAX];
    if (AETHER_DEVICE_MAJOR(device->device) == AETHER_MAJOR_INPUT)
        posix_sysfs_input_path(AETHER_DEVICE_MINOR(device->device), true, path);
    else if (AETHER_DEVICE_MAJOR(device->device) == AETHER_MAJOR_SOUND)
        posix_sysfs_sound_path(AETHER_DEVICE_MINOR(device->device),
                               device->name, path, sizeof(path));
    else
        usnprintf(path, sizeof(path), "class/%s/%s", device->subsystem,
                  basename_of(device->name));
    size_t used = 0;
    used = append(record, used, action);
    used = append(record, used, "@/");
    used = append(record, used, path);
    record[used++] = 0;

    used = append(record, used, "ACTION=");
    used = append(record, used, action);
    record[used++] = 0;

    used = append(record, used, "DEVPATH=/");
    used = append(record, used, path);
    record[used++] = 0;

    used = append(record, used, "SUBSYSTEM=");
    used = append(record, used, device->subsystem);
    record[used++] = 0;

    /* DRM class nodes carry the kernel's `drm_minor` type. */
    if (drm_subsystem(device->subsystem)) {
        used = append(record, used, "DEVTYPE=drm_minor");
        record[used++] = 0;
    }

    /* The name under `/dev` rather than the whole path: DEVNAME is what a
     * program opens, and it is opened through the devtmpfs, which is mounted
     * wherever the program's root says. */
    used = append(record, used, "DEVNAME=");
    used = append(record, used, device->name);
    record[used++] = 0;

    used = append(record, used, "MAJOR=");
    used = append_number(record, used, AETHER_DEVICE_MAJOR(device->device));
    record[used++] = 0;

    used = append(record, used, "MINOR=");
    used = append_number(record, used, AETHER_DEVICE_MINOR(device->device));
    record[used++] = 0;

    used = append(record, used, "SEQNUM=");
    used = append_number(record, used, sequence);
    record[used++] = 0;
    return used;
}

static void publish_device(const struct posix_device *device,
                           struct posix_socket *socket) {
    /* A device nobody said the class of is one nothing that searches by class
     * can find, and a record for it would say `SUBSYSTEM=` with nothing after
     * it -- a program parsing that is being told a device exists and being
     * given no way to say what it is. */
    if (device->subsystem[0] == 0)
        return;
    if (AETHER_DEVICE_MAJOR(device->device) == AETHER_MAJOR_INPUT) {
        char parent[POSIX_SYSFS_INPUT_PATH_MAX];
        posix_sysfs_input_path(AETHER_DEVICE_MINOR(device->device), false,
                               parent);
        (void)posix_uevent_bus("input", parent, "", UEVENT_ACTION_ADD, socket);
    }
    if (AETHER_DEVICE_MAJOR(device->device) == AETHER_MAJOR_SOUND) {
        char parent[80];
        usnprintf(parent, sizeof(parent), "devices/virtual/sound/card%u",
                  AETHER_DEVICE_MINOR(device->device) / 32U);
        (void)posix_uevent_bus("sound", parent, "", UEVENT_ACTION_ADD, socket);
    }
    char record[UEVENT_RECORD_MAX];
    size_t length = build(record, device, UEVENT_ACTION_ADD, ++uevent_sequence);
    posix_netlink_uevent(record, length, socket, NETLINK_GROUP_KERNEL);
}

void posix_uevent_publish(const struct posix_device *device) {
    publish_device(device, NULL);
}

/* Replaying is announcing, one device at a time, to one socket instead of every
 * socket. */
struct uevent_replay {
    struct posix_socket *socket;
};

static void replay_one(const struct posix_device *device, void *context) {
    const struct uevent_replay *replay = context;
    publish_device(device, replay->socket);
}

void posix_uevent_replay(struct posix_socket *socket) {
    struct uevent_replay replay = {.socket = socket};
    posix_nodes_devices_each(replay_one, &replay);
    posix_hotplug_replay(socket);
    struct aether_net_interface *interfaces;
    size_t count = posix_inet_interfaces(&interfaces);
    for (size_t i = 0; i < count; ++i)
        (void)posix_uevent_network(interfaces[i].index, "add", socket);
    ufree(interfaces);
}

/* The word a caller wrote, and whether it is one this can say. */
static const char *action_of(const char *text, size_t length) {
    /* The write arrives with whatever the caller wrote, newline and all:
     * `udevadm trigger` writes the word and then a newline, and so does every
     * shell that ever did this with an echo. */
    size_t used = 0;
    while (used < length && text[used] != '\n' && text[used] != '\r' &&
           text[used] != ' ' && text[used] != '\t')
        ++used;
    struct {
        const char *word;
        size_t length;
    } static const known[] = {
        {UEVENT_ACTION_ADD, sizeof(UEVENT_ACTION_ADD) - 1U},
        {UEVENT_ACTION_CHANGE, sizeof(UEVENT_ACTION_CHANGE) - 1U},
        {UEVENT_ACTION_REMOVE, sizeof(UEVENT_ACTION_REMOVE) - 1U},
    };
    for (size_t index = 0; index < sizeof(known) / sizeof(known[0]); ++index) {
        if (used != known[index].length)
            continue;
        bool same = true;
        for (size_t at = 0; at < used && same; ++at)
            same = text[at] == known[index].word[at];
        if (same)
            return known[index].word;
    }
    return NULL;
}

/* The device the walk has found, if it is the one that was asked about. */
struct uevent_search {
    uint64_t device;
    const char *action;
    int result;
};

int posix_uevent_bus(const char *bus, const char *relative,
                     const char *properties, const char *action,
                     struct posix_socket *socket) {
    const char *word = action_of(action, strlen(action));
    if (!word)
        return AETHER_INVALID;
    size_t size = sizeof("@/\0ACTION=\0DEVPATH=/\0SUBSYSTEM=\0SEQNUM=") +
                  2 * (strlen(word) + strlen(relative)) + strlen(bus) +
                  strlen(properties) + UEVENT_NUMBER_MAX + 1;
    char *record = umalloc(size);
    if (!record)
        return AETHER_NO_MEMORY;
    size_t n = append(record, 0, word);
    n = append(record, n, "@/");
    n = append(record, n, relative);
    record[n++] = 0;
    n = append(record, n, "ACTION=");
    n = append(record, n, word);
    record[n++] = 0;
    n = append(record, n, "DEVPATH=/");
    n = append(record, n, relative);
    record[n++] = 0;
    n = append(record, n, "SUBSYSTEM=");
    n = append(record, n, bus);
    record[n++] = 0;
    for (const char *p = properties; *p; ++p)
        record[n++] = *p == '\n' ? 0 : *p;
    if (record[n - 1] != 0)
        record[n++] = 0;
    n = append(record, n, "SEQNUM=");
    n = append_number(record, n, ++uevent_sequence);
    record[n++] = 0;
    posix_netlink_uevent(record, n, socket, NETLINK_GROUP_KERNEL);
    ufree(record);
    return AETHER_OK;
}

static void announce_one(const struct posix_device *device, void *context) {
    struct uevent_search *search = context;
    if (device->device != search->device)
        return;
    if (device->subsystem[0] == 0) {
        /* A device with no class is not one any record can be written about --
         * see `posix_uevent_publish` -- and this is the same fact reached from
         * the other end. */
        search->result = AETHER_NOT_FOUND;
        return;
    }
    char record[UEVENT_RECORD_MAX];
    size_t length = build(record, device, search->action, ++uevent_sequence);
    posix_netlink_uevent(record, length, NULL, NETLINK_GROUP_KERNEL);
    search->result = AETHER_OK;
}

int posix_uevent_action(uint64_t device, const char *action) {
    if (action == NULL)
        return AETHER_INVALID;
    const char *word = action_of(action, strlen(action));
    if (word == NULL)
        return AETHER_INVALID;
    struct uevent_search search = {
        .device = device, .action = word, .result = AETHER_NOT_FOUND};
    posix_nodes_devices_each(announce_one, &search);
    return search.result;
}

/* A net device's event, by the name and place it has or had. */
static void network_record(const char *word, const char *path, const char *name,
                           uint32_t index, bool wireless,
                           struct posix_socket *socket) {
    char record[512];
    size_t used = append(record, 0, word);
    record[used++] = '@';
    used = append(record, used, path);
    record[used++] = 0;
    used = append(record, used, "ACTION=");
    used = append(record, used, word);
    record[used++] = 0;
    used = append(record, used, "DEVPATH=");
    used = append(record, used, path);
    record[used++] = 0;
    used = append(record, used, "SUBSYSTEM=net");
    record[used++] = 0;
    if (wireless) {
        used = append(record, used, "DEVTYPE=wlan");
        record[used++] = 0;
    }
    used = append(record, used, "INTERFACE=");
    used = append(record, used, name);
    record[used++] = 0;
    used = append(record, used, "IFINDEX=");
    used = append_number(record, used, index);
    record[used++] = 0;
    used = append(record, used, "SEQNUM=");
    used = append_number(record, used, ++uevent_sequence);
    record[used++] = 0;
    posix_netlink_uevent(record, used, socket, NETLINK_GROUP_KERNEL);
}

int posix_uevent_network(uint32_t index, const char *action,
                         struct posix_socket *socket) {
    const char *word =
        action != NULL ? action_of(action, strlen(action)) : NULL;
    if (word == NULL)
        return AETHER_INVALID;
    struct aether_net_interface *interfaces;
    size_t count = posix_inet_interfaces(&interfaces);
    struct aether_net_interface iface = {0};
    for (size_t i = 0; i < count; ++i)
        if (interfaces[i].index == index)
            iface = interfaces[i];
    ufree(interfaces);
    if (iface.index == 0)
        return AETHER_NOT_FOUND;
    char path[128];
    int result = posix_sysfs_network_path(index, path, sizeof(path));
    if (result != AETHER_OK)
        return result;
    network_record(word, path, iface.name, index,
                   (iface.flags & AETHER_NET_INTERFACE_WIRELESS) != 0, socket);
    return AETHER_OK;
}

void posix_uevent_link(bool removed, uint32_t index, const char *name) {
    char path[128];
    if (removed) {
        if (posix_sysfs_network_forget(name, path, sizeof(path)) == AETHER_OK)
            network_record(UEVENT_ACTION_REMOVE, path, name, index, false,
                           NULL);
        return;
    }
    posix_sysfs_network_changed();
    (void)posix_uevent_network(index, UEVENT_ACTION_ADD, NULL);
}
