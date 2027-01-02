#include "bus.h"
#include <aether/ambus.h>
#include <aether/exec.h>
#include <aether/process.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct instance *bus_owner(uint64_t program) {
    if (!program)
        return NULL;
    for (struct binding *b = platform.bindings; b; b = b->next) {
        if (b->primary.program == program)
            return &b->primary;
        for (struct instance *i = b->parents; i; i = i->next)
            if (i->program == program)
                return i;
    }
    return loaded_owner(program);
}

static int spawn(struct binding *b, struct instance *instance) {
    const struct aether_bootstrap *boot = platform.boot;
    const char *const *args = (const char *const *)(b->line.words + b->path);
    size_t count = b->line.count - b->path;
    const char **with_parent = NULL;
    if (b->per_parent) {
        if (count >= UINT32_MAX || count >= SIZE_MAX / sizeof(*args))
            return AETHER_LIMIT;
        with_parent = umalloc((count + 1) * sizeof(*args));
        if (!with_parent)
            return AETHER_NO_MEMORY;
        memcpy(with_parent, args, count * sizeof(*args));
        with_parent[count++] = instance->argument;
    }
    struct aether_spawn_options options = {
        .image_memory = boot->initramfs,
        .archive = b->archive ? boot->initramfs : 0,
        .endpoint = boot->endpoint,
        .endpoint_rights = AMBUS_CHANNEL_RIGHTS,
        .management = b->admin ? boot->management : 0,
        .ddi = platform.ddi.port.channel,
        .reserved = AETHER_SPAWN_SERVICE,
        .argument_count = (uint32_t)count,
        .argv = with_parent ? with_parent : args};
    int64_t child =
        aether_process_prepare(&platform.archive, args[0], &options);
    ufree(with_parent);
    if (child < 0)
        return (int)child;
    struct aether_program_info info;
    int status = aether_program_info((aether_handle_t)child, &info);
    if (!status)
        status = aether_unblock_thread((aether_handle_t)child);
    if (status) {
        (void)aether_stop_thread((aether_handle_t)child, status);
        (void)aether_destroy_handle((aether_handle_t)child);
        return status;
    }
    instance->child = (aether_handle_t)child;
    instance->program = info.identifier;
    instance->tried = true;
    bus_log("attached", args[0], 0);
    return AETHER_OK;
}

static bool available(const struct binding *b) {
    if (b->primary.eligible)
        return true;
    for (struct instance *i = b->parents; i; i = i->next)
        if (i->eligible)
            return true;
    return false;
}

static int start(struct binding *b) {
    if (!b->per_parent)
        return b->primary.child || !available(b) ? AETHER_OK
                                                 : spawn(b, &b->primary);
    int result = AETHER_OK;
    /* Probe once per parent. An unsupported filesystem remains dormant
     * until the disk is replaced. One bad volume cannot hide another. */
    for (struct instance *i = b->parents; i; i = i->next)
        if (i->eligible && !i->tried && !i->child) {
            int status = spawn(b, i);
            if (status)
                result = status;
        }
    return result;
}

/* A miss may need to bring the parent bus up before any matching device
 * exists. Keep that interest across hotplug and deduplicate shared needs. */
static int start_pending(void) {
    for (struct binding *b = platform.last; b; b = b->previous) {
        if (!b->pending)
            continue;
        b->wanted = true;
        for (struct dependency *d = b->needs; d; d = d->next)
            d->provider->pending = true;
    }
    int result = AETHER_OK;
    for (struct binding *b = platform.bindings; b; b = b->next) {
        if (!b->pending)
            continue;
        b->pending = false;
        int status = start(b);
        if (status) {
            bus_log("cannot attach", b->line.words[b->path], status);
            result = status;
        }
    }
    return result;
}

int activate(const char *name) {
    struct binding *exact = name ? exact_provider(name) : NULL;
    for (struct binding *b = platform.bindings; b; b = b->next)
        b->pending = name ? (exact ? exact == b : provides(b, name))
                          : b->wanted && available(b);
    return start_pending();
}

static void stop(struct instance *i) {
    if (!i->child)
        return;
    (void)aether_stop_program(i->child, AETHER_CLOSED);
    (void)aether_destroy_handle(i->child);
    i->child = 0;
    i->program = 0;
}

static struct instance **parent_slot(struct binding *b, const char *name) {
    struct instance **at = &b->parents;
    while (*at && !uequal((*at)->name, name))
        at = &(*at)->next;
    return at;
}

void published(const char *name, uint64_t program, bool present) {
    struct instance *source = bus_owner(program);
    if (!program || (present && (!source || !provides(source->binding, name))))
        return;
    for (struct binding *b = platform.bindings; b; b = b->next) {
        if (!accepts(b, name))
            continue;
        struct instance **at = parent_slot(b, name);
        struct instance *parent = *at;
        if (parent && !parent->parent)
            continue; /* Firmware resources cannot be replaced via ambus. */
        bool replaced = parent && present && parent->parent != program;
        bool withdrawn = parent && !present && parent->parent == program;
        if (replaced || withdrawn) {
            *at = parent->next;
            if (parent->eligible)
                ++b->revision;
            stop(parent);
            ufree(parent);
            parent = NULL;
            if (!available(b))
                stop(&b->primary);
        }
        if (present && !parent) {
            parent = ucalloc(1, sizeof(*parent));
            if (!parent) {
                bus_log("cannot record parent", name, AETHER_NO_MEMORY);
                continue;
            }
            memcpy(parent->name, name, strlen(name) + 1);
            parent->binding = b;
            parent->argument = parent->name;
            parent->parent = program;
            parent->eligible = !b->filters;
            *at = parent;
            if (parent->eligible)
                ++b->revision;
            b->pending = parent->eligible && b->wanted;
        }
    }
    (void)start_pending();
}

/* A report may race the registration notice on the other IPC queue.
 * The reporter can retry until the registry confirms ownership. */
int report_alias(uint64_t program, const char *name, const char *alias) {
    struct instance *source = bus_owner(program);
    if (!source || !provides(source->binding, name))
        return AETHER_DENIED;
    int result = AETHER_OK;
    for (struct binding *b = platform.bindings; b; b = b->next) {
        if (!b->filters || !accepts(b, name) || !matches_alias(b, alias))
            continue;
        struct instance *parent = *parent_slot(b, name);
        if (!parent || parent->parent != program) {
            result = AETHER_BUSY;
            continue;
        }
        if (!parent->eligible) {
            parent->eligible = true;
            ++b->revision;
            b->pending = b->wanted;
        }
    }
    (void)start_pending();
    return result;
}

static void collect(struct binding *b, struct instance *instance) {
    struct aether_program_info info;
    if (!instance->child || aether_program_info(instance->child, &info) ||
        info.state != AETHER_PROGRAM_DEAD)
        return;
    bus_log("detached", b->line.words[b->path], info.exit_code);
    (void)aether_destroy_handle(instance->child);
    instance->child = 0;
    instance->program = 0;
}

void reap(void) {
    for (struct binding *b = platform.bindings; b; b = b->next) {
        collect(b, &b->primary);
        for (struct instance *i = b->parents; i; i = i->next)
            collect(b, i);
    }
}
