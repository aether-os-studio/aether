#include "sysfs.h"
#include "hotplug.h"

#include "drmclient.h"
#include "inputclient.h"
#include "inet.h"
#include "nodes.h"
#include "uevent.h"
#include "vt.h"

#include <aether/display.h>
#include <aether/format.h>
#include <aether/info.h>
#include <aether/input.h>
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/umalloc.h>
#include <aether/syscall.h>

/* One mount of sysfs: the names it answers under. */
struct posix_sysfs_mount {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_mount_names names;
};

static struct posix_file_events active_vt_events;

/* How many places this filesystem is mounted at once is what its programs mount
 * rather than a number in this file: a mount lives in a pool that grows as it
 * runs dry, so a boot that mounts one more /sys is not one that cannot. */
#define SYSFS_MOUNT_CHUNK 1U
static struct session_pool sysfs_mount_pool = {
    .live = NULL,
    .free = NULL,
    .table = NULL,
    .table_capacity = 0,
    .next_id = 0,
    .id_limit = (size_t)-1,
    .element_size = sizeof(struct posix_sysfs_mount),
    .chunk = SYSFS_MOUNT_CHUNK,
    .live_count = 0};

/* What the machine is, said as classes. */

/* The names that are there whatever the machine has: the root, and one
 * directory for each thing this server can say something about. */
enum sysfs_static {
    SYSFS_ROOT,
    SYSFS_FS,
    SYSFS_FS_CGROUP,
    SYSFS_BUS,
    SYSFS_BUS_DRM,
    SYSFS_BUS_INPUT,
    SYSFS_BUS_PCI,
    SYSFS_BUS_PCI_DEVICES,
    SYSFS_BUS_PLATFORM,
    SYSFS_BUS_PLATFORM_DEVICES,
    SYSFS_DEVICES,
    SYSFS_DEVICES_VIRTUAL,
    SYSFS_DEVICES_VIRTUAL_INPUT,
    SYSFS_DEVICES_VIRTUAL_TTY,
    SYSFS_DEVICES_PLATFORM,
    SYSFS_CLASS,
    SYSFS_CLASS_DRM,
    SYSFS_CLASS_INPUT,
    SYSFS_DEV,
    SYSFS_DEV_TTY,
    SYSFS_DEV_CHAR,
    SYSFS_BUS_USB,
    SYSFS_BUS_USB_DEVICES,
    SYSFS_DEVICES_AETHER,
    SYSFS_CLASS_IEEE80211,
    SYSFS_DEVICES_SYSTEM,
    SYSFS_DEVICES_SYSTEM_CPU,
    SYSFS_STATIC_COUNT
};

static const char *const sysfs_static[SYSFS_STATIC_COUNT] = {
    "",
    "fs",
    "fs/cgroup",
    "bus",
    "bus/drm",
    "bus/input",
    "bus/pci",
    "bus/pci/devices",
    "bus/platform",
    "bus/platform/devices",
    "devices",
    "devices/virtual",
    "devices/virtual/input",
    "devices/virtual/tty",
    "devices/platform",
    "class",
    "class/drm",
    "class/tty",
    "class/input",
    "dev",
    "dev/char",
    "bus/usb",
    "bus/usb/devices",
    "devices/platform/aether",
    "class/ieee80211",
    "devices/system",
    "devices/system/cpu"};

/* The three names one device answers to, under its class: the device itself,
 * the text that says what device it is, and the link back to the class it is
 * filed under. */
#define SYSFS_DEVICE_NAMES 3U

/* And the fourth, which only a card has: the link to the bus device behind it.
 */
#define SYSFS_DEVICE_BUS_NAMES 1U

/* How many names one device answers to in the whole of this filesystem, which
 * is those four and the one it is given under `dev/char` as well. */
#define SYSFS_DEVICE_ENTRIES (SYSFS_DEVICE_NAMES + SYSFS_DEVICE_BUS_NAMES + 1U)

/* How many names the bus device behind a card takes: the directory itself, the
 * link to the bus, the five identifiers, the line that says where it sits, the
 * directory its DRM nodes are filed in, and one link per node. */
#define SYSFS_BUS_ENTRIES 10U

/* The room a PCI function's name and its attributes take. */
#define SYSFS_PCI_ADDRESS_MAX 16U

/* The kinds of event an input device can report, and the name each is filed
 * under inside its `capabilities` directory. */
#define SYSFS_CAPABILITY_KINDS 8U

static const struct {
    const char *name;
    uint32_t type;
} sysfs_capability_kinds[SYSFS_CAPABILITY_KINDS] = {
    {"key", AETHER_INPUT_EV_KEY}, {"rel", AETHER_INPUT_EV_REL},
    {"abs", AETHER_INPUT_EV_ABS}, {"msc", AETHER_INPUT_EV_MSC},
    {"sw", AETHER_INPUT_EV_SW},   {"led", AETHER_INPUT_EV_LED},
    {"snd", AETHER_INPUT_EV_SND}, {"ff", AETHER_INPUT_EV_FF},
};

/* How many names the capabilities of one device take: the directory itself,
 * `ev`, and one for each kind. */
#define SYSFS_CAPABILITY_NAMES (2U + SYSFS_CAPABILITY_KINDS)

/* The room a capability bitmap takes. */
#define SYSFS_CAPABILITY_MAX                                                   \
    (AETHER_INPUT_WORDS(AETHER_INPUT_KEY_BITS) / 2U * 17U + 2U)

#define SYSFS_NAME_MAX 128U

/* The classes a device can be filed under, and what is different about them. */
enum sysfs_class {
    SYSFS_CLASS_NONE = 0,
    SYSFS_CLASS_CARD,
    SYSFS_CLASS_TTY,
    SYSFS_CLASS_EVENT,
    SYSFS_CLASS_SOUND,
    SYSFS_CLASS_COUNT
};

static const struct {
    const char *directory;
    uint32_t major;
    /* The `DEVTYPE` line's value, or NULL for a class that has none. */
    const char *devtype;
} sysfs_classes[SYSFS_CLASS_COUNT] = {
    [SYSFS_CLASS_CARD] = {"drm", AETHER_MAJOR_DRM, "drm_minor"},
    [SYSFS_CLASS_TTY] = {"tty", AETHER_MAJOR_VT, "tty"},
    [SYSFS_CLASS_EVENT] = {"input", AETHER_MAJOR_INPUT, NULL},
    [SYSFS_CLASS_SOUND] = {"sound", AETHER_MAJOR_SOUND, NULL},
};

/* How many classes a call that walks the published devices walks, in the order
 * they are declared above. */
#define SYSFS_CLASS_FIRST SYSFS_CLASS_CARD

/* The two classes are counted apart because their devices are not the same
 * size: every device answers to the same names under its class, and only an
 * input device has capabilities to publish as well. */
/* What an entry is, which is what decides how it is answered: a directory is
 * read by listing it, a text is made again for every read, and a link is where
 * it points. */
enum sysfs_kind {
    SYSFS_DIRECTORY,
    SYSFS_UEVENT,
    SYSFS_SUBSYSTEM,
    /* A device under `dev/char`, named by its numbers rather than by where it
       is filed. */
    SYSFS_DEVNUMBER,
    /* What an input device can report, as a bitmap of codes of one kind. */
    SYSFS_CAPABILITY,
    /* A link to somewhere else in the tree, where it points worked out when the
       name was added rather than from the entry's own fields. */
    SYSFS_LINK,
    /* A text that says the same thing whoever reads it: what a bus device is,
       and where it sits. */
    SYSFS_ATTRIBUTE,
    SYSFS_ACTIVE_VT,
    SYSFS_NET_UEVENT,
    SYSFS_INPUT_UEVENT,
    SYSFS_SOUND_UEVENT,
};

/* The room a device's uevent text takes. */
#define SYSFS_UEVENT_MAX (AETHER_POSIX_NAME_MAX + 96U)

struct sysfs_name {
    /* The name this entry answers under, as a path from the mount root. */
    char path[SYSFS_NAME_MAX];
    /* The one string this entry carries, for the kinds that carry one: where a
     * link points, for the three kinds of link, and the text itself, for an
     * attribute. */
    char target[SYSFS_NAME_MAX];
    /* The name the device is reached by under /dev, which is what the uevent
     * text says as DEVNAME. */
    char device[AETHER_POSIX_NAME_MAX];
    uint32_t mode;
    uint8_t kind;
    /* Which class an entry is about, for the two that are about a device, and
     * SYSFS_CLASS_NONE for the entries that are about the tree itself. */
    uint8_t owner;
    /* Which device of that class an entry is about, by the minor of the number
     * the server published it under. */
    uint32_t minor;
    /* Which kind of event a capability entry is the bitmap of, as an evdev
     * type, and zero -- which is `EV_SYN` and not a kind's codes -- for every
     * entry that is not one. */
    uint8_t capability;
};

static struct sysfs_name *sysfs_names;
static size_t sysfs_name_capacity;
static size_t sysfs_name_count;
/* How many devices of each class the table was built from, which is what says
 * whether it is still right: see `sysfs_names_build`. */
static size_t sysfs_name_devices[SYSFS_CLASS_COUNT];

/* The directory a name's parent is, as the part of it before the last
 * separator: an entry belongs to the directory that holds it and to no other,
 * so a listing of /sys/fs must not also offer `cgroup`. */
static size_t sysfs_parent_length(const char *path) {
    size_t length = strlen(path);
    while (length > 0 && path[length - 1] != '/')
        --length;
    return length > 0 ? length - 1 : 0;
}

/* Add a name to the table, and say whether there was room. */
static bool sysfs_same_path(const char *left, const char *right);

static bool sysfs_name_add_(enum sysfs_kind kind, const char *path,
                            uint32_t mode, uint8_t owner, uint32_t minor,
                            const char *device, const char *target) {
    size_t length = strlen(path);
    if (length >= SYSFS_NAME_MAX)
        return false;
    size_t index = 0;
    for (; index < sysfs_name_count; ++index)
        if (sysfs_same_path(sysfs_names[index].path, path))
            break;
    if (index == sysfs_name_count) {
        if (sysfs_name_count == sysfs_name_capacity) {
            size_t capacity =
                sysfs_name_capacity != 0 ? sysfs_name_capacity * 2U : 32U;
            if (capacity < sysfs_name_capacity ||
                capacity > SIZE_MAX / sizeof(*sysfs_names))
                return false;
            struct sysfs_name *grown =
                urealloc(sysfs_names, capacity * sizeof(*sysfs_names));
            if (grown == NULL)
                return false;
            sysfs_names = grown;
            sysfs_name_capacity = capacity;
        }
        ++sysfs_name_count;
    }
    struct sysfs_name *name = &sysfs_names[index];
    memcpy(name->path, path, length + 1);
    name->mode = mode;
    name->kind = (uint8_t)kind;
    name->owner = owner;
    /* The minor is kept whole, which the width of the field says and this line
     * is where that has to be true: a device's number is one number, and a
     * machine whose devices reached a second hundred would otherwise have the
     * two of them answer to the same name. */
    name->minor = minor;
    name->device[0] = 0;
    if (device != NULL) {
        size_t position = 0;
        while (device[position] != 0 && position + 1 < AETHER_POSIX_NAME_MAX) {
            name->device[position] = device[position];
            ++position;
        }
        name->device[position] = 0;
    }
    name->target[0] = 0;
    if (target != NULL) {
        size_t position = 0;
        while (target[position] != 0 && position + 1 < SYSFS_NAME_MAX) {
            name->target[position] = target[position];
            ++position;
        }
        name->target[position] = 0;
    }
    return true;
}

/* Add one capability entry, which is a name like every other except that it
 * also remembers which kind of event it is the bitmap of. */
static bool sysfs_capability_add(enum sysfs_kind kind, const char *path,
                                 uint32_t mode, uint8_t owner, uint32_t minor,
                                 uint32_t type) {
    if (!sysfs_name_add_(kind, path, mode, owner, minor, NULL, NULL))
        return false;
    for (size_t i = 0; i < sysfs_name_count; ++i)
        if (sysfs_same_path(sysfs_names[i].path, path))
            sysfs_names[i].capability = (uint8_t)type;
    return true;
}

/* The name a device is reached by, without the directory it is reached through:
 * `input/event0` is `event0`. */
static const char *sysfs_basename(const char *device) {
    const char *last = device;
    for (const char *at = device; *at != 0; ++at)
        if (*at == '/')
            last = at + 1;
    return last;
}

/* Write the name of one of a device's entries under its class:
 * `class/<class>/<name>` and whatever leaf is wanted under it. */
static void sysfs_device_path(uint8_t owner, const char *device,
                              const char *leaf, char *path) {
    size_t used = 0;
    static const char head[] = "class/";
    for (size_t index = 0; index < sizeof(head) - 1U; ++index)
        path[used++] = head[index];
    const char *directory = sysfs_classes[owner].directory;
    for (size_t index = 0; directory[index] != 0; ++index)
        path[used++] = directory[index];
    path[used++] = '/';
    const char *short_name = sysfs_basename(device);
    for (size_t index = 0; short_name[index] != 0; ++index)
        path[used++] = short_name[index];
    for (size_t index = 0; leaf[index] != 0; ++index)
        path[used++] = leaf[index];
    path[used] = 0;
}

/* Written where it is defined, which is below the entries that are made out of
 * it: the name a device has under `dev/char` is the one entry here built from
 * the numbers rather than from the device's own name. */
static bool sysfs_devnumber_path(uint8_t owner, uint32_t minor, char *path);

/* Where a device's `subsystem` link points, for the same reason: it is built
 * out of the class and is defined with the rest of the links below. */
static const char *sysfs_subsystem_target(uint8_t owner);

/* Text appended to a buffer, for the same reason again: the bus device's
 * `uevent` is made out of its address and is defined below with the other
 * texts. */
static size_t sysfs_append(char *text, size_t used, const char *part);
static size_t sysfs_append_number(char *text, size_t used, uint32_t value);

void posix_sysfs_input_path(uint32_t minor, bool event,
                            char path[POSIX_SYSFS_INPUT_PATH_MAX]) {
    uint32_t index = minor - AETHER_DEVICE_MINOR(AETHER_DEVICE_INPUT_EVENT(0));
    if (event)
        usnprintf(path, POSIX_SYSFS_INPUT_PATH_MAX,
                  "devices/virtual/input/input%u/event%u", index, index);
    else
        usnprintf(path, POSIX_SYSFS_INPUT_PATH_MAX,
                  "devices/virtual/input/input%u", index);
}

/* Two pieces of a path joined into one, and whether there was room. */
static bool sysfs_join(char *out, const char *head, const char *tail) {
    size_t used = 0;
    while (head[used] != 0) {
        if (used + 1U >= SYSFS_NAME_MAX)
            return false;
        out[used] = head[used];
        ++used;
    }
    size_t at = 0;
    while (tail[at] != 0) {
        if (used + at + 1U >= SYSFS_NAME_MAX)
            return false;
        out[used + at] = tail[at];
        ++at;
    }
    out[used + at] = 0;
    return true;
}

/* Whether two names are the same path. */
static bool sysfs_same_path(const char *left, const char *right) {
    size_t length = strlen(left);
    return strlen(right) == length && memcmp(left, right, length) == 0;
}

/* Where a PCI function sits, as the name it is filed under: the segment, the
 * bus, the slot and the function, separated the way Linux separates them. */
static void sysfs_pci_address(const struct aether_display_identity *identity,
                              char *address) {
    static const char digits[] = "0123456789abcdef";
    size_t used = 0;
    for (size_t index = 0; index < 4U; ++index)
        address[used++] =
            digits[(identity->segment >> (4U * (3U - (uint32_t)index))) & 0xfU];
    address[used++] = ':';
    address[used++] = digits[(identity->bus >> 4) & 0xfU];
    address[used++] = digits[identity->bus & 0xfU];
    address[used++] = ':';
    address[used++] = digits[(identity->slot >> 4) & 0xfU];
    address[used++] = digits[identity->slot & 0xfU];
    address[used++] = '.';
    /* A function number is three bits, so it is one decimal digit and always
     * has been: a device with eight functions is the widest PCI allows. */
    address[used++] = (char)('0' + (int)(identity->function % 10U));
    address[used] = 0;
}

static bool sysfs_pci_directory(const char *address, char *directory) {
    char path[SYSFS_NAME_MAX];
    if (!sysfs_join(path, "bus/pci/devices/", address))
        return false;
    struct aether_archive_entry entry;
    static const char root[] = "/sys/";
    return posix_hotplug_lookup(path, &entry) == AETHER_OK && entry.data &&
           entry.size >= sizeof(root) - 1 &&
           memcmp(entry.data, root, sizeof(root) - 1) == 0 &&
           sysfs_join(directory, "",
                      (const char *)entry.data + sizeof(root) - 1);
}

/* Where the device behind a card is filed, which is the one thing the two buses
 * this tree can describe do not agree on. */
static bool sysfs_bus_directory(const struct aether_display_identity *identity,
                                unsigned int card, char *directory,
                                char *name) {
    if (identity->pci) {
        char address[SYSFS_PCI_ADDRESS_MAX];
        sysfs_pci_address(identity, address);
        name[0] = 0;
        return sysfs_pci_directory(address, directory) ||
               sysfs_join(directory, "bus/pci/devices/", address);
    }
    size_t used = 0;
    while (used < AETHER_DISPLAY_NAME_MAX - 1U && identity->name[used] != 0)
        ++used;
    memcpy(name, identity->name, used);
    name[used++] = (char)('0' + (int)(card % 10U));
    name[used] = 0;
    return sysfs_join(directory, "devices/platform/", name);
}

/* For a tty device, it should be placed at /sys/devices/virtual/tty/ttyN */
static bool sysfs_virtual_device_directory(uint8_t owner, const char *device,
                                           const char *name,
                                           char *devices_path) {
    if (owner == SYSFS_CLASS_TTY) {
        char middle_path[SYSFS_NAME_MAX];
        if (!sysfs_join(middle_path, "devices/virtual/tty/", device))
            return false;
        return sysfs_join(devices_path, middle_path, name);
    }
    return false;
}

/* One of a bus device's identifiers, written the way sysfs writes one. */
static size_t sysfs_hex(char *text, uint32_t value) {
    static const char digits[] = "0123456789abcdef";
    size_t used = 0;
    text[used++] = '0';
    text[used++] = 'x';
    size_t count = 0;
    char reversed[8];
    do {
        reversed[count++] = digits[value & 0xfU];
        value >>= 4;
    } while (value != 0);
    while (count != 0)
        text[used++] = reversed[--count];
    text[used] = 0;
    return used;
}

/* The bus device behind a card, which is a second view of the same hardware
 * from a different direction. */
static bool sysfs_bus_device_add(const struct aether_display_identity *identity,
                                 unsigned int card) {
    char directory[SYSFS_NAME_MAX];
    char name[AETHER_DISPLAY_NAME_MAX + 8];
    if (!sysfs_bus_directory(identity, card, directory, name))
        return false;
    char path[SYSFS_NAME_MAX];
    /* PCI hotplug already supplies the parent and its bus attributes. Add
     * DRM's children under that same parent. */
    struct aether_archive_entry entry;
    if (identity->pci && posix_hotplug_lookup(directory, &entry) == AETHER_OK)
        return sysfs_join(path, directory, "/drm") &&
               sysfs_name_add_(SYSFS_DIRECTORY, path, 0040755U,
                               SYSFS_CLASS_NONE, 0, NULL, NULL);
    for (size_t index = 0; index < sysfs_name_count; ++index)
        if (sysfs_same_path(sysfs_names[index].path, directory))
            return true;
    if (!sysfs_name_add_(SYSFS_DIRECTORY, directory, 0040755U, SYSFS_CLASS_NONE,
                         0, NULL, NULL))
        return false;
    /* What the function belongs to. */
    if (sysfs_join(path, directory, "/subsystem"))
        (void)sysfs_name_add_(
            SYSFS_LINK, path, 0120777U, SYSFS_CLASS_NONE, 0, NULL,
            identity->pci ? "/sys/bus/pci" : "/sys/bus/platform");
    /* What the function is, in its revision and four driver identifiers. */
    if (identity->pci) {
        struct {
            const char *leaf;
            uint16_t value;
        } attributes[] = {
            {"/revision", identity->revision},
            {"/vendor", identity->vendor},
            {"/device", identity->device},
            {"/subsystem_vendor", identity->subsystem_vendor},
            {"/subsystem_device", identity->subsystem_device},
        };
        for (size_t index = 0;
             index < sizeof(attributes) / sizeof(attributes[0]); ++index) {
            char text[16];
            sysfs_hex(text, attributes[index].value);
            if (sysfs_join(path, directory, attributes[index].leaf))
                (void)sysfs_name_add_(SYSFS_ATTRIBUTE, path, 0100444U,
                                      SYSFS_CLASS_NONE, 0, NULL, text);
        }
    }
    /* And where it sits, which is the one line a program that has a number and
     * no path reads to learn the path -- and the only way back from a device
     * node to the function it is one of. */
    char uevent[SYSFS_NAME_MAX];
    size_t used;
    if (identity->pci) {
        char address[SYSFS_PCI_ADDRESS_MAX];
        sysfs_pci_address(identity, address);
        used = sysfs_append(uevent, 0, "PCI_SLOT_NAME=");
        used = sysfs_append(uevent, used, address);
        used = sysfs_append(uevent, used, "\n");
    } else {
        used = sysfs_append(uevent, 0, "OF_FULLNAME=");
        used = sysfs_append(uevent, used, name);
        used = sysfs_append(uevent, used, "\n");
        used = sysfs_append(uevent, used, "MODALIAS=platform:");
        used = sysfs_append(uevent, used, name);
        used = sysfs_append(uevent, used, "\n");
    }
    if (sysfs_join(path, directory, "/uevent"))
        (void)sysfs_name_add_(SYSFS_ATTRIBUTE, path, 0100444U, SYSFS_CLASS_NONE,
                              0, NULL, uevent);
    /* libdrm checks this directory to recognize DRM devices and enumerates its
     * nodes to find a card's corresponding primary or render node. */
    if (sysfs_join(path, directory, "/drm"))
        (void)sysfs_name_add_(SYSFS_DIRECTORY, path, 0040755U, SYSFS_CLASS_NONE,
                              0, NULL, NULL);
    return true;
}

/* "class/drm/card0" and the names under it, one after the other, which is how a
 * device appears in the class tree: the device itself, what it is, and what it
 * belongs to -- and, for a card, the bus device behind it. */
void posix_sysfs_sound_path(uint32_t minor, const char *device, char *path,
                            size_t capacity) {
    usnprintf(path, capacity, "devices/virtual/sound/card%u/%s", minor / 32U,
              sysfs_basename(device));
}

static void sysfs_sound_add(uint32_t minor, const char *device) {
    char card[SYSFS_NAME_MAX], node[AETHER_POSIX_NAME_MAX + 80];
    char path[SYSFS_NAME_MAX], target[SYSFS_NAME_MAX], text[32];
    uint8_t owner = SYSFS_CLASS_SOUND;
    usnprintf(card, sizeof(card), "devices/virtual/sound/card%u", minor / 32U);
    (void)sysfs_name_add_(SYSFS_DIRECTORY, "class/sound", 0040755U,
                          SYSFS_CLASS_NONE, 0, NULL, NULL);
    (void)sysfs_name_add_(SYSFS_DIRECTORY, "devices/virtual/sound", 0040755U,
                          SYSFS_CLASS_NONE, 0, NULL, NULL);
    (void)sysfs_name_add_(SYSFS_DIRECTORY, card, 0040755U, owner, minor, NULL,
                          NULL);
    usnprintf(path, sizeof(path), "class/sound/card%u", minor / 32U);
    sysfs_join(target, "/sys/", card);
    (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U, owner, minor, NULL,
                          target);
    sysfs_join(path, card, "/subsystem");
    (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U, owner, minor, NULL,
                          "/sys/class/sound");
    sysfs_join(path, card, "/uevent");
    (void)sysfs_name_add_(SYSFS_SOUND_UEVENT, path, 0100644U, owner,
                          minor / 32U, NULL, "");
    sysfs_join(path, card, "/id");
    usnprintf(text, sizeof(text), "Aether%u\n", minor / 32U);
    (void)sysfs_name_add_(SYSFS_ATTRIBUTE, path, 0100444U, owner, minor, NULL,
                          text);
    posix_sysfs_sound_path(minor, device, node, sizeof(node));
    (void)sysfs_name_add_(SYSFS_DIRECTORY, node, 0040755U, owner, minor, NULL,
                          NULL);
    sysfs_join(path, node, "/subsystem");
    (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U, owner, minor, NULL,
                          "/sys/class/sound");
    sysfs_join(path, node, "/uevent");
    (void)sysfs_name_add_(SYSFS_UEVENT, path, 0100644U, owner, minor, device,
                          NULL);
    sysfs_join(path, node, "/dev");
    usnprintf(text, sizeof(text), "%u:%u\n", AETHER_MAJOR_SOUND, minor);
    (void)sysfs_name_add_(SYSFS_ATTRIBUTE, path, 0100444U, owner, minor, NULL,
                          text);
    sysfs_join(target, "/sys/", node);
    sysfs_device_path(owner, device, "", path);
    (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U, owner, minor, NULL,
                          target);
    sysfs_devnumber_path(owner, minor, path);
    (void)sysfs_name_add_(SYSFS_DEVNUMBER, path, 0120777U, owner, minor, device,
                          target);
}

static void sysfs_device_add(uint8_t owner, uint32_t minor,
                             const char *device) {
    if (owner == SYSFS_CLASS_SOUND) {
        sysfs_sound_add(minor, device);
        return;
    }
    static const struct {
        const char *leaf;
        enum sysfs_kind kind;
        uint32_t mode;
    } parts[SYSFS_DEVICE_NAMES] = {
        /* The device: a directory, because what it is made of are the files
         * inside it rather than anything of its own. */
        {"", SYSFS_DIRECTORY, 0040755U},
        /* What it is. */
        {"/uevent", SYSFS_UEVENT, 0100644U},
        /* What it belongs to. */
        {"/subsystem", SYSFS_SUBSYSTEM, 0120777U},
    };
    char node[SYSFS_NAME_MAX], input[POSIX_SYSFS_INPUT_PATH_MAX];
    sysfs_device_path(owner, device, "", node);
    if (owner == SYSFS_CLASS_EVENT) {
        char path[SYSFS_NAME_MAX], target[SYSFS_NAME_MAX];
        posix_sysfs_input_path(minor, false, input);
        posix_sysfs_input_path(minor, true, node);
        if (!sysfs_name_add_(SYSFS_DIRECTORY, input, 0040755U, owner, minor,
                             NULL, NULL) ||
            !sysfs_join(path, input, "/uevent") ||
            !sysfs_name_add_(SYSFS_INPUT_UEVENT, path, 0100644U, owner, minor,
                             NULL, NULL) ||
            !sysfs_join(path, input, "/subsystem") ||
            !sysfs_name_add_(SYSFS_SUBSYSTEM, path, 0120777U, owner, minor,
                             NULL, sysfs_subsystem_target(owner)) ||
            !sysfs_join(path, "class/input/", sysfs_basename(input)) ||
            !sysfs_join(target, "../../", input) ||
            !sysfs_name_add_(SYSFS_LINK, path, 0120777U, owner, minor, NULL,
                             target))
            return;
        sysfs_device_path(owner, device, "", path);
        if (!sysfs_join(target, "../../", node) ||
            !sysfs_name_add_(SYSFS_LINK, path, 0120777U, owner, minor, NULL,
                             target) ||
            !sysfs_join(path, node, "/device") ||
            !sysfs_name_add_(SYSFS_LINK, path, 0120777U, owner, minor, NULL,
                             ".."))
            return;
    }
    if (owner != SYSFS_CLASS_TTY) {
        for (size_t index = 0; index < SYSFS_DEVICE_NAMES; ++index) {
            char path[SYSFS_NAME_MAX];
            if (!sysfs_join(path, node, parts[index].leaf))
                return;
            const char *target = parts[index].kind == SYSFS_SUBSYSTEM
                                     ? sysfs_subsystem_target(owner)
                                     : NULL;
            if (!sysfs_name_add_(
                    parts[index].kind, path, parts[index].mode, owner, minor,
                    parts[index].kind == SYSFS_UEVENT ? device : NULL, target))
                return;
        }
    }

    /* For a tty, it(`/sys/class/tty/ttyN`) should be pointed at
     * `/sys/devices/virtual/tty/ttyN` */
    if (owner == SYSFS_CLASS_TTY) {
        /* Create a directory at `/sys/devices/virtual/tty/ttyN` */
        char rel_target[SYSFS_NAME_MAX];
        sysfs_virtual_device_directory(owner, device, "", rel_target);
        (void)sysfs_name_add_(SYSFS_DIRECTORY, rel_target, 0040755U, owner,
                              minor, device, NULL);
        char target[SYSFS_NAME_MAX];
        (void)sysfs_join(target, "../../", rel_target);
        /* Create a symlink from `/sys/class/tty/ttyN` to
         * `/sys/devices/virtual/tty/ttyN` */
        char class_path[SYSFS_NAME_MAX];
        sysfs_device_path(owner, device, "", class_path);
        (void)sysfs_name_add_(SYSFS_LINK, class_path, 0120777U, owner, minor,
                              device, target);

        if (sysfs_same_path(device, "tty0")) {
            char active_path[SYSFS_NAME_MAX];
            sysfs_virtual_device_directory(owner, device, "/active",
                                           active_path);
            (void)sysfs_name_add_(SYSFS_ACTIVE_VT, active_path, 0100444U, owner,
                                  minor, NULL, NULL);
        }
    }

    /* And, for a card, the bus device behind it: the second half of what a
     * program learns from a node's number. */
    if (owner == SYSFS_CLASS_CARD) {
        struct aether_display_identity identity;
        int card = posix_drmclient_card(minor);
        if (card >= 0 && posix_drmclient_identity(minor, &identity)) {
            char directory[SYSFS_NAME_MAX];
            char bus_name[AETHER_DISPLAY_NAME_MAX + 8];
            if (sysfs_bus_directory(&identity, (unsigned int)card, directory,
                                    bus_name)) {
                char target[SYSFS_NAME_MAX];
                if (sysfs_join(target, "/sys/", directory)) {
                    char path[SYSFS_NAME_MAX];
                    sysfs_device_path(owner, device, "/device", path);
                    (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U, owner,
                                          minor, NULL, target);
                }
            }
        }
    }
    /* And the name the device has where it is filed by its numbers rather than
     * by its class: `dev/char/13:64`, a link to the directory above. */
    char path[SYSFS_NAME_MAX];
    if (!sysfs_devnumber_path(owner, minor, path))
        return;
    char absolute[SYSFS_NAME_MAX];
    if (!sysfs_join(absolute, "/sys/", node))
        return;
    (void)sysfs_name_add_(SYSFS_DEVNUMBER, path, 0120777U, owner, minor, device,
                          absolute);

    /* Capabilities belong to the input device, alongside its event node. */
    if (owner != SYSFS_CLASS_EVENT)
        return;
    size_t words = 0;
    const uint32_t *reported =
        posix_inputclient_bits(AETHER_DEVICE(sysfs_classes[owner].major, minor),
                               AETHER_INPUT_EV_SYN, &words);
    if (reported == NULL)
        return;
    char directory[SYSFS_NAME_MAX];
    if (!sysfs_join(directory, input, "/capabilities") ||
        !sysfs_name_add_(SYSFS_DIRECTORY, directory, 0040755U, owner, minor,
                         NULL, NULL))
        return;
    char whole[SYSFS_NAME_MAX];
    if (!sysfs_join(whole, directory, "/ev") ||
        !sysfs_capability_add(SYSFS_CAPABILITY, whole, 0100444U, owner, minor,
                              AETHER_INPUT_EV_SYN))
        return;
    for (size_t index = 0; index < SYSFS_CAPABILITY_KINDS; ++index) {
        uint32_t type = sysfs_capability_kinds[index].type;
        if ((reported[type / 32U] & (1U << (type % 32U))) == 0)
            continue;
        char full[SYSFS_NAME_MAX];
        int length = usnprintf(full, sizeof(full), "%s/%s", directory,
                               sysfs_capability_kinds[index].name);
        if (length < 0 || (size_t)length >= sizeof(full) ||
            !sysfs_capability_add(SYSFS_CAPABILITY, full, 0100444U, owner,
                                  minor, type))
            return;
    }
    /* INPUT_PROP_*, which udev reads to tell touchscreens from touchpads. */
    char properties[SYSFS_NAME_MAX];
    if (sysfs_join(properties, input, "/properties"))
        (void)sysfs_capability_add(SYSFS_CAPABILITY, properties, 0100444U,
                                   owner, minor, POSIX_INPUT_PROPERTIES);
}

/* Work out the names again when the machine's devices have changed. */
static void sysfs_network_build(void);

static void sysfs_names_build(void) {
    size_t shown[SYSFS_CLASS_COUNT];
    size_t capacity = 0;
    for (uint8_t owner = SYSFS_CLASS_FIRST; owner < SYSFS_CLASS_COUNT;
         ++owner) {
        shown[owner] = posix_nodes_devices(sysfs_classes[owner].major, NULL, 0);
        if (shown[owner] > capacity)
            capacity = shown[owner];
    }
    static bool initialized;
    bool same = initialized;
    for (uint8_t owner = SYSFS_CLASS_FIRST; owner < SYSFS_CLASS_COUNT; ++owner)
        if (shown[owner] != sysfs_name_devices[owner])
            same = false;
    if (same) {
        sysfs_network_build();
        return;
    }
    struct posix_device_identity *devices = NULL;
    if (capacity != 0) {
        if (capacity > SIZE_MAX / sizeof(*devices))
            return;
        devices = umalloc(capacity * sizeof(*devices));
        if (devices == NULL)
            return;
    }
    initialized = true;
    /* Entries are updated by path and new entries append. Inodes already
       held by open descriptors keep naming the same device. */
    for (size_t index = 0; index < SYSFS_STATIC_COUNT; ++index)
        (void)sysfs_name_add_(SYSFS_DIRECTORY, sysfs_static[index], 0040755U,
                              SYSFS_CLASS_NONE, 0, NULL, NULL);
    struct aether_kernel_info system;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &system, sizeof(system)) ==
            sizeof(system) &&
        system.cpu_count != 0) {
        char list[sizeof("0-4294967295\n")];
        if (system.cpu_count == 1)
            memcpy(list, "0\n", sizeof("0\n"));
        else
            usnprintf(list, sizeof(list), "0-%u\n", system.cpu_count - 1);
        (void)sysfs_name_add_(SYSFS_ATTRIBUTE, "devices/system/cpu/possible",
                              0100444U, SYSFS_CLASS_NONE, 0, NULL, list);
        (void)sysfs_name_add_(SYSFS_ATTRIBUTE, "devices/system/cpu/present",
                              0100444U, SYSFS_CLASS_NONE, 0, NULL, list);
        usnprintf(list, sizeof(list), "%u\n", system.cpu_count - 1);
        (void)sysfs_name_add_(SYSFS_ATTRIBUTE, "devices/system/cpu/kernel_max",
                              0100444U, SYSFS_CLASS_NONE, 0, NULL, list);
    }
    for (uint8_t owner = SYSFS_CLASS_FIRST; owner < SYSFS_CLASS_COUNT;
         ++owner) {
        size_t count =
            posix_nodes_devices(sysfs_classes[owner].major, devices, capacity);
        if (count > capacity)
            count = capacity;
        for (size_t index = 0; index < count; ++index)
            sysfs_device_add(owner, AETHER_DEVICE_MINOR(devices[index].device),
                             devices[index].name);
        sysfs_name_devices[owner] = count;
    }
    /* And the bus devices, after every class and every device in it. */
    size_t cards = posix_nodes_devices(AETHER_MAJOR_DRM, devices, capacity);
    if (cards > capacity)
        cards = capacity;
    for (size_t index = 0; index < cards; ++index) {
        uint32_t minor = AETHER_DEVICE_MINOR(devices[index].device);
        int card = posix_drmclient_card(minor);
        struct aether_display_identity identity;
        if (card >= 0 && posix_drmclient_identity(minor, &identity) &&
            sysfs_bus_device_add(&identity, (unsigned int)card)) {
            char directory[SYSFS_NAME_MAX];
            char bus_name[AETHER_DISPLAY_NAME_MAX + 8];
            char drm_directory[SYSFS_NAME_MAX];
            char path[SYSFS_NAME_MAX];
            char node[SYSFS_NAME_MAX];
            char target[SYSFS_NAME_MAX];
            const char *name = sysfs_basename(devices[index].name);
            sysfs_device_path(SYSFS_CLASS_CARD, devices[index].name, "", node);
            if (sysfs_bus_directory(&identity, (unsigned int)card, directory,
                                    bus_name) &&
                sysfs_join(drm_directory, directory, "/drm/") &&
                sysfs_join(path, drm_directory, name) &&
                sysfs_join(target, "/sys/", node))
                (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U,
                                      SYSFS_CLASS_CARD, minor, NULL, target);
        }
    }
    ufree(devices);
    sysfs_network_build();
}

static uint64_t sysfs_network_refresh;

/* Network devices have no /dev node. Their Linux identity is IFINDEX,
 * and their class links resolve to the device tree used by libudev. */
static void sysfs_network_build(void) {
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < sysfs_network_refresh)
        return;
    sysfs_network_refresh = now + UINT64_C(250000000);
    struct aether_net_interface *interfaces;
    size_t count = posix_inet_interfaces(&interfaces);
    if (count == 0)
        return;
    (void)sysfs_name_add_(SYSFS_DIRECTORY, "class/net", 0040755U, 0, 0, NULL,
                          NULL);
    (void)sysfs_name_add_(SYSFS_DIRECTORY, "devices/virtual/net", 0040755U, 0,
                          0, NULL, NULL);
    for (size_t i = 0; i < count; ++i) {
        const struct aether_net_interface *iface = &interfaces[i];
        char directory[SYSFS_NAME_MAX], path[SYSFS_NAME_MAX],
            target[SYSFS_NAME_MAX];
        bool loopback = sysfs_same_path(iface->name, "lo");
        char parent[SYSFS_NAME_MAX];
        if (loopback)
            memcpy(parent, "devices/virtual", sizeof("devices/virtual"));
        else if (iface->device.kind == AETHER_DEVICE_PCI_BAR) {
            struct aether_display_identity identity = {
                .segment = iface->device.pci_segment,
                .bus = iface->device.pci_bus,
                .slot = iface->device.pci_slot,
                .function = iface->device.pci_function};
            char address[SYSFS_PCI_ADDRESS_MAX];
            sysfs_pci_address(&identity, address);
            if (!sysfs_pci_directory(address, parent)) {
                (void)sysfs_join(parent, "devices/", address);
                (void)sysfs_name_add_(SYSFS_DIRECTORY, parent, 0040755U, 0, 0,
                                      NULL, NULL);
            }
        } else {
            (void)sysfs_join(parent, "devices/platform/", iface->name);
            (void)sysfs_name_add_(SYSFS_DIRECTORY, parent, 0040755U, 0, 0, NULL,
                                  NULL);
        }
        (void)sysfs_join(directory, parent, "/net");
        (void)sysfs_name_add_(SYSFS_DIRECTORY, directory, 0040755U, 0, 0, NULL,
                              NULL);
        (void)sysfs_join(path, directory, "/");
        (void)sysfs_join(directory, path, iface->name);
        (void)sysfs_name_add_(SYSFS_DIRECTORY, directory, 0040755U, 0, 0, NULL,
                              NULL);
        (void)sysfs_join(path, "class/net/", iface->name);
        (void)sysfs_join(target, "/sys/", directory);
        (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U, 0, 0, NULL, target);
        (void)sysfs_join(path, directory, "/subsystem");
        (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U, 0, 0, NULL,
                              "/sys/class/net");
        if (!loopback) {
            (void)sysfs_join(path, directory, "/device");
            (void)sysfs_join(target, "/sys/", parent);
            (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U, 0, 0, NULL,
                                  target);
        }
        uint32_t phy;
        bool wireless = (iface->flags & AETHER_NET_INTERFACE_WIRELESS) != 0;
        if (wireless && posix_inet_wifi_phy(iface->index, &phy)) {
            (void)sysfs_join(path, directory, "/phy80211");
            usnprintf(target, sizeof(target), "/sys/class/ieee80211/phy%u",
                      phy);
            (void)sysfs_name_add_(SYSFS_LINK, path, 0120777U, 0, 0, NULL,
                                  target);
        }
        static const char *const attributes[] = {"ifindex",
                                                 "iflink",
                                                 "type",
                                                 "mtu",
                                                 "flags",
                                                 "carrier",
                                                 "operstate",
                                                 "address",
                                                 "addr_len",
                                                 "addr_assign_type",
                                                 "name_assign_type",
                                                 "uevent"};
        for (size_t attr = 0; attr < sizeof(attributes) / sizeof(attributes[0]);
             ++attr) {
            size_t used = 0;
            if (attr == 0 || attr == 1)
                used = sysfs_append_number(target, 0, iface->index);
            else if (attr == 2)
                used = sysfs_append_number(target, 0, loopback ? 772U : 1U);
            else if (attr == 3)
                used = sysfs_append_number(target, 0, iface->mtu);
            else if (attr == 4)
                used = sysfs_hex(
                    target, (loopback ? 8U : 0x1002U) |
                                ((iface->flags & 1U) != 0 ? 1U : 0U) |
                                ((iface->flags & 2U) != 0 ? 0x10040U : 0U));
            else if (attr == 5)
                used = sysfs_append_number(target, 0, (iface->flags >> 1) & 1U);
            else if (attr == 6)
                used = sysfs_append(target, 0,
                                    (iface->flags & 2U) != 0 ? "up" : "down");
            else if (attr == 7) {
                for (size_t byte = 0; byte < 6; ++byte) {
                    if (byte != 0)
                        target[used++] = ':';
                    target[used++] = "0123456789abcdef"[iface->mac[byte] >> 4];
                    target[used++] = "0123456789abcdef"[iface->mac[byte] & 15U];
                }
            } else if (attr == 8)
                used = sysfs_append_number(target, 0, 6);
            else if (attr == 11) {
                used = sysfs_append(target, 0, "INTERFACE=");
                used = sysfs_append(target, used, iface->name);
                used = sysfs_append(target, used, "\nIFINDEX=");
                used = sysfs_append_number(target, used, iface->index);
                if (wireless)
                    used = sysfs_append(target, used, "\nDEVTYPE=wlan");
            } else
                used = sysfs_append_number(target, 0, 0);
            target[used++] = '\n';
            target[used] = 0;
            char prefix[SYSFS_NAME_MAX];
            (void)sysfs_join(prefix, directory, "/");
            (void)sysfs_join(path, prefix, attributes[attr]);
            (void)sysfs_name_add_(attr == 11 ? SYSFS_NET_UEVENT
                                             : SYSFS_ATTRIBUTE,
                                  path, attr == 11 ? 0100644U : 0100444U, 0,
                                  iface->index, NULL, target);
        }
    }
    ufree(interfaces);
}

/* What a card's uevent says, which is what a program reads to learn the node
 * name and the number of a device it found by searching. */
/* Add a fixed piece of the text below, and a number as a decimal. */
static size_t sysfs_append(char *text, size_t used, const char *part) {
    while (*part != 0)
        text[used++] = *part++;
    text[used] = 0;
    return used;
}

static size_t sysfs_append_number(char *text, size_t used, uint32_t value) {
    char digits[10];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (int)(value % 10));
        value /= 10;
    } while (value != 0);
    while (count != 0)
        text[used++] = digits[--count];
    text[used] = 0;
    return used;
}

/* `dev/char/<major>:<minor>`: the name a device has where it is filed by its
 * numbers. */
static bool sysfs_devnumber_path(uint8_t owner, uint32_t minor, char *path) {
    static const char head[] = "dev/char/";
    size_t used = 0;
    for (size_t index = 0; index < sizeof(head) - 1U; ++index)
        path[used++] = head[index];
    used = sysfs_append_number(path, used, sysfs_classes[owner].major);
    path[used++] = ':';
    used = sysfs_append_number(path, used, minor);
    path[used] = 0;
    return used < SYSFS_NAME_MAX;
}

static size_t sysfs_uevent(char *text, size_t index) {
    const struct sysfs_name *name = &sysfs_names[index];
    size_t used = 0;
    used = sysfs_append(text, used, "DEVNAME=");
    used = sysfs_append(text, used, name->device);
    used = sysfs_append(text, used, "\nMAJOR=");
    used = sysfs_append_number(text, used, sysfs_classes[name->owner].major);
    used = sysfs_append(text, used, "\nMINOR=");
    used = sysfs_append_number(text, used, name->minor);
    const char *devtype = sysfs_classes[name->owner].devtype;
    if (devtype != NULL) {
        used = sysfs_append(text, used, "\nDEVTYPE=");
        used = sysfs_append(text, used, devtype);
    }
    used = sysfs_append(text, used, "\n");
    return used;
}

/* The codes a device has of one kind, written the way sysfs writes a bitmap:
 * the map cut into machine words, the highest word first, and no leading zeros.
 */
static size_t sysfs_capability(char *text, const uint32_t *bits, size_t words) {
    size_t groups = (words + 1U) / 2U;
    uint64_t value = 0;
    size_t highest = groups;
    for (; highest > 0; --highest) {
        size_t group = highest - 1U;
        value = bits[group * 2U];
        if (group * 2U + 1U < words)
            value |= (uint64_t)bits[group * 2U + 1U] << 32;
        if (value != 0)
            break;
    }
    size_t used = 0;
    /* A device that reports none of a kind it was asked about is a device with
     * an empty map, and an empty map is written as one zero: leaving it blank
     * would be a file a reader could take for a file it failed to read. */
    if (highest == 0) {
        text[used++] = '0';
        text[used] = 0;
        return used;
    }
    for (size_t at = highest; at > 0; --at) {
        size_t group = at - 1U;
        value = bits[group * 2U];
        if (group * 2U + 1U < words)
            value |= (uint64_t)bits[group * 2U + 1U] << 32;
        if (at != highest)
            text[used++] = ' ';
        char digits[16];
        size_t count = 0;
        do {
            uint32_t nibble = (uint32_t)(value & 0xFU);
            digits[count++] =
                (char)(nibble < 10U ? '0' + nibble : 'a' + (nibble - 10U));
            value >>= 4;
        } while (value != 0);
        while (count != 0)
            text[used++] = digits[--count];
    }
    /* Ended the way every attribute in a sysfs is: with a newline. */
    text[used++] = '\n';
    text[used] = 0;
    return used;
}

/* One capability entry's text, out of the description the driver gave of the
 * device it belongs to. */
static size_t sysfs_capability_text(char *text, const struct sysfs_name *name) {
    size_t words = 0;
    const uint32_t *bits = posix_inputclient_bits(
        AETHER_DEVICE(sysfs_classes[name->owner].major, name->minor),
        name->capability, &words);
    if (bits == NULL)
        return 0;
    return sysfs_capability(text, bits, words);
}

/* The room a text entry takes, which is the wider of the two kinds of them: the
 * caller has one buffer and which kind it is looking at decides how much of it
 * is written. */
#define SYSFS_TEXT_MAX                                                         \
    (SYSFS_UEVENT_MAX > SYSFS_CAPABILITY_MAX ? SYSFS_UEVENT_MAX                \
                                             : SYSFS_CAPABILITY_MAX)

/* The text of one entry that has one. */
static size_t sysfs_text(char *text, size_t index) {
    if (sysfs_names[index].kind == SYSFS_CAPABILITY)
        return sysfs_capability_text(text, &sysfs_names[index]);
    if (sysfs_names[index].kind == SYSFS_ACTIVE_VT) {
        size_t used = sysfs_append(text, 0, "tty");
        used = sysfs_append_number(text, used, posix_vt_active());
        return sysfs_append(text, used, "\n");
    }
    /* An attribute is its own text and there is nothing to make: it was said
     * when the name was added, because what it says is the device's and the
     * device has already been asked. */
    if (sysfs_names[index].kind == SYSFS_ATTRIBUTE ||
        sysfs_names[index].kind == SYSFS_NET_UEVENT ||
        sysfs_names[index].kind == SYSFS_INPUT_UEVENT ||
        sysfs_names[index].kind == SYSFS_SOUND_UEVENT)
        return sysfs_append(text, 0, sysfs_names[index].target);
    return sysfs_uevent(text, index);
}

/* Where a device's `subsystem` link points. */
static const char *sysfs_subsystem_target(uint8_t owner) {
    static const char drm[] = "/sys/bus/drm";
    static const char input[] = "/sys/bus/input";
    return owner == SYSFS_CLASS_EVENT ? input : drm;
}

/* The entry a number names. */
static int sysfs_entry_of(uint64_t identifier,
                          struct aether_archive_entry *entry) {
    if (identifier < POSIX_SYSFS_IDENTIFIER_BASE ||
        identifier - POSIX_SYSFS_IDENTIFIER_BASE >= sysfs_name_count)
        return AETHER_NOT_FOUND;
    size_t index = (size_t)(identifier - POSIX_SYSFS_IDENTIFIER_BASE);
    const struct sysfs_name *name = &sysfs_names[index];
    /* Only the root has an empty path; any other is a removed entry. */
    if (index != 0 && name->path[0] == 0)
        return AETHER_NOT_FOUND;
    *entry = (struct aether_archive_entry){.name = NULL,
                                           .data = NULL,
                                           .size = 0,
                                           .mode = name->mode,
                                           .uid = 0,
                                           .gid = 0,
                                           .links = 1,
                                           .modified = 0,
                                           .identifier = identifier};
    if (name->kind == SYSFS_DIRECTORY) {
        /* The two names a directory always has, and one for each directory
         * inside it: a link or a file under it is not a place a name can lead
         * to, so neither adds one. */
        uint32_t links = 2;
        size_t here = strlen(name->path);
        for (size_t other = 0; other < sysfs_name_count; ++other) {
            const struct sysfs_name *child = &sysfs_names[other];
            if (child->kind != SYSFS_DIRECTORY || child->path[0] == 0)
                continue;
            if (sysfs_parent_length(child->path) != here)
                continue;
            if (here != 0 && memcmp(child->path, name->path, here) != 0)
                continue;
            ++links;
        }
        entry->links = links;
        return AETHER_OK;
    }
    /* Both kinds of link are answered the same way, and out of the same place:
     * where a link points is worked out when the name is added, so that reading
     * one is reading what is kept rather than making the target again for every
     * reader. */
    if (name->kind == SYSFS_SUBSYSTEM || name->kind == SYSFS_DEVNUMBER ||
        name->kind == SYSFS_LINK) {
        entry->data = (const uint8_t *)(const void *)name->target;
        entry->size = strlen(name->target);
        return AETHER_OK;
    }
    char text[SYSFS_TEXT_MAX];
    entry->size = sysfs_text(text, index);
    return AETHER_OK;
}

static int sysfs_lookup(void *context, const char *path,
                        struct aether_archive_entry *entry) {
    const struct posix_sysfs_mount *mount = context;
    const char *relative = posix_vfs_name_relative(&mount->names, path);
    if (relative == NULL)
        return AETHER_NOT_FOUND;
    sysfs_names_build();
    size_t length = strlen(relative);
    for (size_t index = 0; index < sysfs_name_count; ++index) {
        const char *name = sysfs_names[index].path;
        if (strlen(name) == length && memcmp(relative, name, length) == 0)
            return sysfs_entry_of(POSIX_SYSFS_IDENTIFIER_BASE + index, entry);
    }
    return posix_hotplug_lookup(relative, entry);
}

/* One level at a time, like every other directory here: an entry is listed in
 * the directory that holds it, and the cursor counts the names of the directory
 * being read. */
int posix_sysfs_network_path(uint32_t index, char *path, size_t capacity) {
    sysfs_names_build();
    struct aether_net_interface *interfaces;
    size_t count = posix_inet_interfaces(&interfaces);
    char name[SYSFS_NAME_MAX];
    for (size_t i = 0; i < count; ++i) {
        if (interfaces[i].index != index)
            continue;
        (void)sysfs_join(name, "class/net/", interfaces[i].name);
        for (size_t n = 0; n < sysfs_name_count; ++n) {
            if (!sysfs_same_path(sysfs_names[n].path, name))
                continue;
            const char *target = sysfs_names[n].target + 4; /* /sys */
            size_t length = strlen(target);
            if (length >= capacity) {
                ufree(interfaces);
                return AETHER_NO_SPACE;
            }
            memcpy(path, target, length + 1);
            ufree(interfaces);
            return AETHER_OK;
        }
    }
    ufree(interfaces);
    return AETHER_NOT_FOUND;
}

void posix_sysfs_network_changed(void) { sysfs_network_refresh = 0; }

/* Entries keep their index, which is their inode, so a removed one is blanked
 * in place rather than taken out. */
static void sysfs_forget_tree(const char *prefix) {
    size_t length = strlen(prefix);
    for (size_t index = 1; index < sysfs_name_count; ++index) {
        char *path = sysfs_names[index].path;
        if (memcmp(path, prefix, length) == 0 &&
            (path[length] == 0 || path[length] == '/'))
            path[0] = 0;
    }
}

int posix_sysfs_network_forget(const char *name, char *path, size_t capacity) {
    char link[SYSFS_NAME_MAX];
    if (!sysfs_join(link, "class/net/", name))
        return AETHER_NOT_FOUND;
    for (size_t index = 0; index < sysfs_name_count; ++index) {
        if (!sysfs_same_path(sysfs_names[index].path, link))
            continue;
        const char *target = sysfs_names[index].target + 4; /* /sys */
        size_t length = strlen(target);
        if (length < 2 || length >= capacity)
            return AETHER_NO_SPACE;
        memcpy(path, target, length + 1);
        sysfs_names[index].path[0] = 0;
        /* A platform parent is the interface's own; a PCI one outlives it. */
        char parent[SYSFS_NAME_MAX];
        bool platform = sysfs_join(parent, "devices/platform/", name) &&
                        sysfs_join(link, "/", parent) &&
                        memcmp(path, link, strlen(link)) == 0;
        sysfs_forget_tree(platform ? parent : path + 1);
        sysfs_network_refresh = 0;
        return AETHER_OK;
    }
    return AETHER_NOT_FOUND;
}

static int sysfs_next(void *context, const char *path, uint64_t *position,
                      struct aether_archive_entry *entry,
                      char name[AETHER_POSIX_NAME_MAX]) {
    sysfs_names_build();
    struct aether_archive_entry directory;
    int result = sysfs_lookup(context, path, &directory);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    const struct posix_sysfs_mount *mount = context;
    const char *relative = posix_vfs_name_relative(&mount->names, path);
    if (relative == NULL)
        return AETHER_NOT_FOUND;
    size_t here = strlen(relative);
    size_t listed = 0;
    for (size_t index = 0; index < sysfs_name_count; ++index) {
        const char *full = sysfs_names[index].path;
        if (full[0] == 0 || sysfs_parent_length(full) != here)
            continue;
        if (here != 0 && memcmp(full, relative, here) != 0)
            continue;
        if (listed++ < (size_t)*position)
            continue;
        const char *leaf = full + strlen(full);
        while (leaf > full && leaf[-1] != '/')
            --leaf;
        size_t length = strlen(leaf);
        if (length >= AETHER_POSIX_NAME_MAX)
            return AETHER_LIMIT;
        memcpy(name, leaf, length + 1);
        *position = listed;
        return sysfs_entry_of(POSIX_SYSFS_IDENTIFIER_BASE + index, entry);
    }
    result = posix_hotplug_next(relative, *position - listed, entry, name);
    if (result == AETHER_OK)
        ++*position;
    return result;
}

static bool sysfs_owns(void *context, uint64_t identifier) {
    (void)context;
    return posix_hotplug_owns(identifier) ||
           (identifier >= POSIX_SYSFS_IDENTIFIER_BASE &&
            identifier - POSIX_SYSFS_IDENTIFIER_BASE < sysfs_name_count);
}

static int sysfs_stat(void *context, uint64_t identifier,
                      struct aether_archive_entry *entry) {
    (void)context;
    if (posix_hotplug_owns(identifier))
        return posix_hotplug_stat(identifier, entry);
    sysfs_names_build();
    return sysfs_entry_of(identifier, entry);
}

/* Read one of the texts. */
static int sysfs_read(void *context, uint64_t identifier, uint64_t offset,
                      aether_handle_t memory, uint64_t memory_offset,
                      size_t length, size_t *actual) {
    (void)context;
    if (posix_hotplug_owns(identifier))
        return posix_hotplug_read(identifier, offset, memory, memory_offset,
                                  length, actual);
    sysfs_names_build();
    if (identifier < POSIX_SYSFS_IDENTIFIER_BASE ||
        identifier - POSIX_SYSFS_IDENTIFIER_BASE >= sysfs_name_count)
        return AETHER_NOT_FOUND;
    size_t index = (size_t)(identifier - POSIX_SYSFS_IDENTIFIER_BASE);
    if (sysfs_names[index].kind == SYSFS_DIRECTORY)
        return AETHER_POSIX_IS_DIRECTORY;
    /* A link is not read: what a caller gets from opening one is the file it
     * leads to, which is the VFS's business and not this filesystem's. */
    if (sysfs_names[index].kind == SYSFS_SUBSYSTEM ||
        sysfs_names[index].kind == SYSFS_DEVNUMBER ||
        sysfs_names[index].kind == SYSFS_LINK)
        return AETHER_INVALID;
    /* Made again into the caller's own buffer and only from where it asked:
     * there is nowhere to keep it, and keeping it would be keeping a copy of
     * something the device already says. */
    char text[SYSFS_TEXT_MAX];
    size_t size = sysfs_text(text, index);
    size_t from = (size_t)offset < size ? (size_t)offset : size;
    size_t available = size - from;
    size_t taken = available < length ? available : length;
    if (taken != 0) {
        int result =
            aether_memory_write(memory, memory_offset, text + from, taken);
        if (result != AETHER_OK)
            return result;
    }
    *actual = taken;
    return AETHER_OK;
}

static struct posix_file_events *sysfs_events(void *context,
                                              uint64_t identifier) {
    (void)context;
    if (identifier < POSIX_SYSFS_IDENTIFIER_BASE ||
        identifier - POSIX_SYSFS_IDENTIFIER_BASE >= sysfs_name_count)
        return NULL;
    return sysfs_names[identifier - POSIX_SYSFS_IDENTIFIER_BASE].kind ==
                   SYSFS_ACTIVE_VT
               ? &active_vt_events
               : NULL;
}

void posix_sysfs_active_vt_changed(void) {
    posix_file_events_notify(&active_vt_events);
}

/* Writing to a device's uevent, which is how a program asks the machine to say
 * again what it said when the device appeared. */
static int sysfs_write(void *context, const struct posix_process *process,
                       uint64_t identifier, uint64_t offset,
                       aether_handle_t memory, uint64_t memory_offset,
                       size_t length, size_t *actual) {
    (void)context;
    (void)process;
    *actual = 0;
    sysfs_names_build();
    const struct sysfs_name *name = NULL;
    if (!posix_hotplug_owns(identifier)) {
        if (identifier < POSIX_SYSFS_IDENTIFIER_BASE ||
            identifier - POSIX_SYSFS_IDENTIFIER_BASE >= sysfs_name_count)
            return AETHER_NOT_FOUND;
        name = &sysfs_names[(size_t)(identifier - POSIX_SYSFS_IDENTIFIER_BASE)];
        if (name->kind != SYSFS_UEVENT && name->kind != SYSFS_NET_UEVENT &&
            name->kind != SYSFS_INPUT_UEVENT &&
            name->kind != SYSFS_SOUND_UEVENT)
            return AETHER_POSIX_READ_ONLY;
    }
    /* A uevent is written whole and at the beginning: what goes in it is one
     * word, and a word written at an offset is not a word. */
    if (offset != 0)
        return AETHER_INVALID;
    /* The text is copied rather than parsed where it lies, because what the
     * caller wrote is not terminated -- it is a length and a pointer into the
     * caller's own memory -- and what is being read out of it is a word. */
    char text[SYSFS_UEVENT_MAX];
    size_t room = length < sizeof(text) - 1U ? length : sizeof(text) - 1U;
    if (room != 0) {
        int copied = aether_memory_read(memory, memory_offset, text, room);
        if (copied != AETHER_OK)
            return copied;
    }
    text[room] = 0;
    /* The device is named by its number, which is what the uevent this write is
     * usually a reply to reported: a program keeps MAJOR and MINOR and hands
     * them back rather than remembering a path. */
    char input[POSIX_SYSFS_INPUT_PATH_MAX];
    if (name != NULL && name->kind == SYSFS_INPUT_UEVENT)
        posix_sysfs_input_path(name->minor, false, input);
    if (name != NULL && name->kind == SYSFS_SOUND_UEVENT)
        usnprintf(input, sizeof(input), "devices/virtual/sound/card%u",
                  name->minor);
    int result =
        name == NULL ? posix_hotplug_trigger(identifier, text)
        : name->kind == SYSFS_NET_UEVENT
            ? posix_uevent_network(name->minor, text, NULL)
        : name->kind == SYSFS_INPUT_UEVENT
            ? posix_uevent_bus("input", input, name->target, text, NULL)
        : name->kind == SYSFS_SOUND_UEVENT
            ? posix_uevent_bus("sound", input, "", text, NULL)
            : posix_uevent_action(
                  AETHER_DEVICE(sysfs_classes[name->owner].major, name->minor),
                  text);
    if (result != AETHER_OK)
        return result;
    *actual = length;
    return AETHER_OK;
}

/* A sysfs has no room to report, and that is what it says -- as procfs does,
 * and for the same reason: nothing is stored in it, so there is no space a
 * caller could fill and no block to run out of. */
static int sysfs_stats(void *context, struct posix_filesystem_space *space) {
    (void)context;
    sysfs_names_build();
    *space = (struct posix_filesystem_space){.block_size = 0,
                                             .blocks = 0,
                                             .free_blocks = 0,
                                             .reserved_blocks = 0,
                                             .inodes = sysfs_name_count,
                                             .free_inodes = 0};
    return AETHER_OK;
}

/* Name an entry that is already open, the way procfs and the node filesystems
 * do and for the same reason: a directory that is being listed is named again
 * for every call, and once it is open all that is left of it is an inode. */
static int sysfs_path(void *context, uint64_t identifier, char *path,
                      size_t capacity) {
    const struct posix_sysfs_mount *mount = context;
    if (mount->names.count == 0)
        return AETHER_NOT_FOUND;
    char hotplug_path[POSIX_MOUNT_PATH_MAX];
    const char *relative;
    if (posix_hotplug_owns(identifier)) {
        int result =
            posix_hotplug_path(identifier, hotplug_path, sizeof(hotplug_path));
        if (result != AETHER_OK)
            return result;
        relative = hotplug_path;
    } else {
        if (identifier < POSIX_SYSFS_IDENTIFIER_BASE ||
            identifier - POSIX_SYSFS_IDENTIFIER_BASE >= sysfs_name_count)
            return AETHER_NOT_FOUND;
        relative = sysfs_names[identifier - POSIX_SYSFS_IDENTIFIER_BASE].path;
    }
    size_t counted = strlen(relative);
    size_t base = mount->names.lengths[0];
    if (base + counted + 2 > capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(path, mount->names.paths[0], base);
    size_t used = base;
    if (counted != 0) {
        /* The root's own name already ends in a separator. */
        if (path[used - 1] != '/')
            path[used++] = '/';
        memcpy(path + used, relative, counted);
        used += counted;
    }
    path[used] = 0;
    return AETHER_OK;
}

static int sysfs_attach(void *context, const char *path) {
    return posix_vfs_name_add(&((struct posix_sysfs_mount *)context)->names,
                              path);
}

static int sysfs_detach(void *context, const char *path) {
    return posix_vfs_name_remove(&((struct posix_sysfs_mount *)context)->names,
                                 path);
}

/* Read-only, and with no create or unlink of its own: what the filesystem does
 * not implement it refuses, so nothing can be made in a tree that is meant to
 * describe a machine rather than to hold anything. */
/* Not a read-only filesystem, and the one name that takes a write is why: a
 * device's uevent is writable, and a mount marked read-only refuses the
 * descriptor before the write can be looked at. */
static const struct posix_filesystem sysfs_filesystem = {.name = "sysfs",
                                                         .read_only = false,
                                                         .lookup = sysfs_lookup,
                                                         .next = sysfs_next,
                                                         .owns = sysfs_owns,
                                                         .stat = sysfs_stat,
                                                         .read = sysfs_read,
                                                         .events = sysfs_events,
                                                         .write = sysfs_write,
                                                         .stats = sysfs_stats,
                                                         .path = sysfs_path,
                                                         .attach = sysfs_attach,
                                                         .detach =
                                                             sysfs_detach};

int posix_sysfs_mount(const char *path,
                      const struct posix_mount_origin *origin) {
    if (path == NULL)
        return AETHER_LIMIT;
    /* The slot is taken last, after the only thing that can refuse without
     * needing one, and given back on either way the mount can fail -- so a
     * mount that was never made holds nothing. */
    size_t id = 0;
    struct posix_sysfs_mount *mount =
        session_pool_acquire(&sysfs_mount_pool, &id);
    if (mount == NULL)
        return AETHER_LIMIT;
    int result = posix_vfs_name_add(&mount->names, path);
    if (result != AETHER_OK) {
        session_pool_release(&sysfs_mount_pool, mount);
        return result;
    }
    result = posix_vfs_mount(path, &sysfs_filesystem, mount, origin);
    if (result != AETHER_OK) {
        session_pool_release(&sysfs_mount_pool, mount);
        return result;
    }
    return AETHER_OK;
}
