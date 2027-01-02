#include "bus.h"
#include <aether/format.h>
#include <aether/string.h>
#include <aether/umalloc.h>

static const char *value(const char *word, const char *key) {
    while (*key && *key == *word) {
        ++word;
        ++key;
    }
    return !*key && *word == '=' && word[1] ? word + 1 : NULL;
}

static bool matches_option(const struct binding *b, const char *key,
                           const char *name) {
    for (size_t i = 2; i < b->path; ++i) {
        const char *pattern = value(b->line.words[i], key);
        if (pattern && umatches(pattern, name))
            return true;
    }
    return false;
}

bool provides(struct binding *b, const char *name) {
    return umatches(b->line.words[1], name) || matches_option(b, "also", name);
}

bool accepts(struct binding *b, const char *name) {
    return matches_option(b, b->per_parent ? "per" : "on", name);
}

bool matches_alias(struct binding *b, const char *alias) {
    for (struct pattern *p = b->filters; p; p = p->next)
        if (umatches(p->text, alias))
            return true;
    return !b->filters;
}

/* An exact provider such as fs/root wins over a family wildcard. */
struct binding *exact_provider(const char *name) {
    for (struct binding *b = platform.bindings; b; b = b->next) {
        if (uequal(b->line.words[1], name))
            return b;
        for (size_t i = 2; i < b->path; ++i) {
            const char *alias = value(b->line.words[i], "also");
            if (alias && uequal(alias, name))
                return b;
        }
    }
    return NULL;
}

static int filter(struct binding *b, const char *pattern) {
    size_t length = strlen(pattern) + 1;
    if (length > SIZE_MAX - sizeof(struct pattern))
        return AETHER_LIMIT;
    struct pattern *p = umalloc(sizeof(*p) + length);
    if (!p)
        return AETHER_NO_MEMORY;
    memcpy(p->text, pattern, length);
    p->next = b->filters;
    b->filters = p;
    return AETHER_OK;
}

/* Each line in a driver alias list is one alternative, including aliases
 * extracted by modpost. An empty list must never broaden a binding. */
static int filters(struct binding *b, const char *path) {
    struct aether_archive_entry file;
    int status = aether_archive_find(&platform.archive, path, &file);
    if (status)
        return status;
    size_t cursor = 0;
    struct uline line;
    struct pattern *before = b->filters;
    while ((status = uline_next(&file, &cursor, &line)) == AETHER_OK) {
        status = line.count == 1 ? filter(b, line.words[0]) : AETHER_INVALID;
        uline_free(&line);
        if (status)
            return status;
    }
    return status != AETHER_NOT_FOUND ? status
           : before == b->filters     ? AETHER_INVALID
                                      : AETHER_OK;
}

int grant_hardware(struct instance *instance, struct node *node) {
    bool ancestor = false;
    while (node) {
        struct grant **at = &instance->grants;
        while (*at && (*at)->node != node)
            at = &(*at)->next;
        if (*at) {
            (*at)->ancestor &= ancestor;
            break;
        }
        *at = ucalloc(1, sizeof(**at));
        if (!*at)
            return AETHER_NO_MEMORY;
        (*at)->node = node;
        (*at)->ancestor = ancestor;
        node = node->parent;
        ancestor = true;
    }
    instance->eligible = true;
    return AETHER_OK;
}

/* PCI functions and their BARs share a slot. A driver bound per function
 * gets all of that function's BARs, with only config access to ancestors. */
static int bind_hardware(struct binding *b) {
    if (matches_option(b, "match", "virtual") ||
        (platform.dtb && matches_option(b, "match", "dtb")))
        b->primary.eligible = true;
    for (struct node *n = platform.nodes; n; n = n->next) {
        struct instance *target = &b->primary;
        if (b->per_parent) {
            if (!n->slot[0])
                continue;
            char name[sizeof("pci/") + sizeof(n->slot)];
            usnprintf(name, sizeof(name), "pci/%s", n->slot);
            if (!accepts(b, name) || !matches_alias(b, n->alias))
                continue;
            struct instance **at = &b->parents;
            while (*at && !uequal((*at)->name, name))
                at = &(*at)->next;
            if (!*at) {
                *at = ucalloc(1, sizeof(**at));
                if (!*at)
                    return AETHER_NO_MEMORY;
                (*at)->binding = b;
                (*at)->argument = n->slot;
                memcpy((*at)->name, name, strlen(name) + 1);
            }
            target = *at;
        } else if (!(n->type[0] && matches_option(b, "match", n->type)) &&
                   !(n->alias[0] && matches_option(b, "match", n->alias))) {
            continue;
        }
        int status = grant_hardware(target, n);
        if (status)
            return status;
    }
    return AETHER_OK;
}

static int bind_line(struct uline line) {
    if (line.count < 4 || !uequal(line.words[0], "bind"))
        return AETHER_INVALID;
    if (exact_provider(line.words[1]))
        return AETHER_EXISTS;
    struct binding *b = ucalloc(1, sizeof(*b));
    if (!b)
        return AETHER_NO_MEMORY;
    b->line = line;
    b->primary.binding = b;
    if (platform.last)
        platform.last->next = b;
    else
        platform.bindings = b;
    platform.last = b;
    bool match = false, on = false;
    for (size_t i = 2; i < line.count; ++i) {
        const char *word = line.words[i];
        const char *pattern = value(word, "filter");
        const char *path = value(word, "filters");
        if (pattern || path) {
            int status = pattern ? filter(b, pattern) : filters(b, path);
            if (status)
                return status;
        } else if (uequal(word, "admin"))
            b->admin = true;
        else if (uequal(word, "archive"))
            b->archive = true;
        else if (value(word, "match"))
            match = true;
        else if (value(word, "on"))
            on = true;
        else if (value(word, "per"))
            b->per_parent = true;
        else if (uequal(word, "auto"))
            b->wanted = true;
        else if (*word == '/') {
            if (b->per_parent ? (on || match) : (!on && (!match || b->filters)))
                return AETHER_INVALID;
            if (line.count - i > UINT32_MAX)
                return AETHER_LIMIT;
            b->path = i;
            return bind_hardware(b);
        } else if (!value(word, "need") && !value(word, "also"))
            return AETHER_INVALID;
    }
    return AETHER_INVALID;
}

static int dependencies(struct binding *b) {
    for (size_t i = 2; i < b->path; ++i) {
        const char *name = value(b->line.words[i], "need");
        if (!name)
            continue;
        /* Backends absent from this configuration are optional. */
        struct binding *exact = exact_provider(name);
        for (struct binding *p = platform.bindings; p; p = p->next) {
            if (exact ? exact != p : !provides(p, name))
                continue;
            struct dependency *d = b->needs;
            while (d && d->provider != p)
                d = d->next;
            if (!d) {
                d = umalloc(sizeof(*d));
                if (!d)
                    return AETHER_NO_MEMORY;
                *d = (struct dependency){.next = b->needs, .provider = p};
                b->needs = d;
            }
        }
    }
    return AETHER_OK;
}

static bool ready_to_order(struct binding *b) {
    for (struct dependency *d = b->needs; d; d = d->next)
        if (!d->provider->ordered)
            return false;
    return true;
}

/* Resolve the graph before starting any child, including dormant rules.
 * Both validation and later activation are independent of stack depth. */
static int order_bindings(void) {
    for (struct binding *b = platform.bindings; b; b = b->next) {
        int result = dependencies(b);
        if (result)
            return result;
    }
    struct binding *remaining = platform.bindings;
    platform.bindings = platform.last = NULL;
    while (remaining) {
        struct binding **at = &remaining;
        while (*at && !ready_to_order(*at))
            at = &(*at)->next;
        if (!*at)
            return AETHER_CYCLE;
        struct binding *b = *at;
        *at = b->next;
        b->ordered = true;
        b->previous = platform.last;
        b->next = NULL;
        if (platform.last)
            platform.last->next = b;
        else
            platform.bindings = b;
        platform.last = b;
    }
    return AETHER_OK;
}

int load_bindings(const char *path) {
    struct aether_archive_entry file;
    int status = aether_archive_find(&platform.archive, path, &file);
    if (status)
        return status;
    size_t cursor = 0;
    struct uline line;
    while ((status = uline_next(&file, &cursor, &line)) == AETHER_OK) {
        status = bind_line(line);
        if (status)
            return status;
    }
    return status == AETHER_NOT_FOUND ? order_bindings() : status;
}
