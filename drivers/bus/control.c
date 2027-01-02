#include "bus.h"
#include <aether/bus-control.h>
#include <aether/process.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <aether/umalloc.h>

struct loaded_driver {
    struct loaded_driver *next;
    struct binding binding;
    char *words[2];
};

struct driver_image {
    const void *data;
    size_t size;
    struct aether_image_source libraries;
};

static struct loaded_driver *loaded;

struct instance *loaded_owner(uint64_t program) {
    for (struct loaded_driver *driver = loaded; driver; driver = driver->next)
        if (driver->binding.primary.program == program)
            return &driver->binding.primary;
    return NULL;
}

static void dispose(struct loaded_driver *driver) {
    struct instance *instance = &driver->binding.primary;
    while (instance->grants) {
        struct grant *old = instance->grants;
        instance->grants = old->next;
        ufree(old);
    }
    if (instance->child)
        (void)aether_destroy_handle(instance->child);
    ufree(driver);
}

void reap_loaded(void) {
    for (struct loaded_driver **link = &loaded; *link;) {
        struct loaded_driver *driver = *link;
        struct instance *instance = &driver->binding.primary;
        struct aether_program_info info;
        if (aether_program_info(instance->child, &info) ||
            info.state != AETHER_PROGRAM_DEAD) {
            link = &driver->next;
            continue;
        }
        bus_log("detached", instance->name, info.exit_code);
        published(instance->name, instance->program, false);
        forget_driver(instance->program);
        *link = driver->next;
        dispose(driver);
    }
}

static int image_open(void *opaque, const char *path, const void **data,
                      size_t *size) {
    struct driver_image *image = opaque;
    if (uequal(path, "/driver")) {
        *data = image->data;
        *size = image->size;
        return AETHER_OK;
    }
    return image->libraries.open(image->libraries.context, path, data, size);
}

static void image_close(void *opaque, const void *data) {
    struct driver_image *image = opaque;
    if (data != image->data)
        image->libraries.close(image->libraries.context, data);
}

static int start(struct instance *instance, struct aether_identity who,
                 const struct device_cap *offer) {
    size_t bytes = (size_t)offer->length;
    size_t mapped =
        (bytes + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    int64_t seal =
        aether_memory_create(mapped, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (seal < 0)
        return (int)seal;
    aether_handle_t memory = (aether_handle_t)seal;
    int status = aether_memory_copy(offer->handle, 0, memory, 0, bytes);
    if (!status)
        status = aether_memory_seal(memory);
    int64_t address =
        status ? status
               : aether_map_any(0, memory, 0, mapped, AETHER_PROT_READ);
    (void)aether_destroy_handle(memory);
    if (address < 0)
        return (int)address;
    struct device_session tree = {0};
    status = tree_connect(&tree, platform.boot->endpoint, "fs/root", 0);
    if (!status) {
        struct tree_images images;
        struct driver_image image = {.data = (const void *)(uintptr_t)address,
                                     .size = bytes,
                                     .libraries =
                                         tree_images_open(&images, &tree)};
        images.trusted = true;
        struct aether_image_source source = {
            .context = &image, .open = image_open, .close = image_close};
        const char *argv[] = {"/driver"};
        struct aether_spawn_options options = {
            .endpoint = platform.boot->ddi,
            .endpoint_rights = AMBUS_CHANNEL_RIGHTS,
            .ddi = platform.ddi.port.channel,
            .reserved = AETHER_SPAWN_SERVICE | AETHER_SPAWN_IDENTITY,
            .identity = who,
            .argument_count = 1,
            .argv = argv};
        int64_t child =
            aether_process_prepare_source(&source, argv[0], &options);
        if (child < 0)
            status = (int)child;
        else
            instance->child = (aether_handle_t)child;
        device_disconnect(&tree);
    }
    (void)aether_unmap(0, (uint64_t)address, mapped);
    if (status)
        return status;
    struct aether_program_info info;
    status = aether_program_info(instance->child, &info);
    if (status)
        return status;
    instance->program = info.identifier;
    ambus_driver_name(instance->name, instance->program);
    return aether_unblock_thread(instance->child);
}

static bool uses(const struct instance *instance, const struct node *node) {
    for (const struct grant *grant = instance->grants; grant;
         grant = grant->next)
        if (!grant->ancestor &&
            (grant->node == node || grant->node->parent == node ||
             (node->parent && grant->node->parent == node->parent &&
              node->parent->info.kind == AETHER_DEVICE_PCI_FUNCTION)))
            return true;
    return false;
}

static bool occupied(const struct node *node) {
    for (struct binding *b = platform.bindings; b; b = b->next) {
        if (uses(&b->primary, node))
            return true;
        for (struct instance *i = b->parents; i; i = i->next)
            if (uses(i, node))
                return true;
    }
    for (const struct loaded_driver *driver = loaded; driver;
         driver = driver->next)
        if (uses(&driver->binding.primary, node))
            return true;
    return false;
}

static int load(struct device_peer *peer, struct device_rpc *rpc,
                const struct device_cap *offer) {
    uint64_t index = rpc->arg[0];
    if (!offer->handle || !offer->length ||
        offer->length > SIZE_MAX - AETHER_PAGE_SIZE ||
        (index != BUS_VIRTUAL && index >= UINT32_MAX))
        return AETHER_INVALID;
    int status = authorize_load(peer, index, rpc->arg[1]);
    if (status)
        return status;
    struct node *node = NULL;
    if (index != BUS_VIRTUAL) {
        node = platform.nodes;
        while (node && node->info.index != index)
            node = node->next;
        if (!node)
            return AETHER_NOT_FOUND;
        if (occupied(node))
            return AETHER_BUSY;
    }
    struct loaded_driver *driver = ucalloc(1, sizeof(*driver));
    if (!driver)
        return AETHER_NO_MEMORY;
    struct binding *binding = &driver->binding;
    struct instance *instance = &binding->primary;
    driver->words[1] = instance->name;
    binding->line = (struct uline){.words = driver->words, .count = 2};
    binding->path = 2;
    instance->loaded = true;
    instance->binding = binding;
    if (node)
        status = grant_hardware(instance, node);
    if (node && node->info.kind == AETHER_DEVICE_PCI_FUNCTION)
        for (struct node *bar = platform.nodes; bar && !status; bar = bar->next)
            if (bar->parent == node && bar->info.kind == AETHER_DEVICE_PCI_BAR)
                status = grant_hardware(instance, bar);
    if (!status)
        status = start(instance, peer->identity, offer);
    if (status) {
        if (instance->child)
            (void)aether_stop_program(instance->child, status);
        dispose(driver);
        return status;
    }
    driver->next = loaded;
    loaded = driver;
    rpc->arg[0] = instance->program;
    bus_log("attached", instance->name, 0);
    return AETHER_OK;
}

static int describe_node(struct device_rpc *rpc) {
    struct node *node = platform.nodes;
    uint64_t cursor = rpc->arg[0];
    while (node && cursor) {
        node = node->next;
        --cursor;
    }
    if (!node)
        return AETHER_NOT_FOUND;
    rpc->arg[1] = node->info.index;
    rpc->arg[2] = node->parent ? node->parent->info.index : BUS_VIRTUAL;
    rpc->arg[3] = node->info.kind;
    rpc->arg[4] = node->info.pci_vendor;
    rpc->arg[5] = node->info.pci_device;
    return AETHER_OK;
}

static void select_driver(const struct instance **next,
                          const struct instance *instance, uint64_t after) {
    if (instance->program > after &&
        (!*next || instance->program < (*next)->program))
        *next = instance;
}

static int describe_driver(struct device_rpc *rpc) {
    const struct instance *next = NULL;
    uint64_t after = rpc->arg[0];
    for (struct binding *b = platform.bindings; b; b = b->next) {
        select_driver(&next, &b->primary, after);
        for (struct instance *i = b->parents; i; i = i->next)
            select_driver(&next, i, after);
    }
    for (const struct loaded_driver *driver = loaded; driver;
         driver = driver->next)
        select_driver(&next, &driver->binding.primary, after);
    if (!next)
        return AETHER_NOT_FOUND;
    rpc->arg[0] = next->program;
    rpc->arg[1] = next->parent;
    rpc->arg[2] = BUS_VIRTUAL;
    for (const struct grant *grant = next->grants; grant; grant = grant->next)
        if (!grant->ancestor) {
            rpc->arg[2] = grant->node->info.index;
            break;
        }
    rpc->arg[3] = next->loaded;
    return AETHER_OK;
}

static int attach(struct device_peer *peer, uint32_t key,
                  enum device_direction direction, size_t capacity) {
    (void)peer;
    (void)capacity;
    return key == BUS_PASSWORD && direction == DEVICE_WINDOW ? AETHER_OK
                                                             : AETHER_DENIED;
}

static int control(struct device_peer *peer, struct device_rpc *rpc,
                   const struct device_cap *offer, struct device_cap *result) {
    (void)result;
    if (rpc->method == BUS_LOAD)
        return load(peer, rpc, offer);
    if (offer->handle)
        return AETHER_INVALID;
    if (rpc->method == BUS_NODE)
        return describe_node(rpc);
    if (rpc->method == BUS_DRIVER)
        return describe_driver(rpc);
    return AETHER_NOT_SUPPORTED;
}

const struct device_ops bus_control_ops = {
    .protocol = BUS_CONTROL_PROTOCOL, .attach = attach, .control = control};
