/* Eager ELF linking in the parent, before the child's first instruction.
 * The same source supplies executables and dependencies, whether an archive
 * or a filesystem driver. No code from an image runs in the caller. */
#include "link.h"
#include <aether/exec.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

extern uint16_t aether_native_machine(void);
extern uint8_t aether_native_class(void);

typedef uintptr_t word;
struct dynamic {
    word tag, value;
};
struct symbol {
    uint32_t name;
#if UINTPTR_MAX == UINT32_MAX
    word value, size;
#endif
    uint8_t info, visibility;
    uint16_t section;
#if UINTPTR_MAX == UINT64_MAX
    word value, size;
#endif
};
struct relocation {
    word offset, info, addend;
};

enum {
    DT_END = 0,
    DT_NEEDED = 1,
    DT_PLTRELSZ = 2,
    DT_HASH = 4,
    DT_STRTAB = 5,
    DT_SYMTAB = 6,
    DT_RELA = 7,
    DT_RELASZ = 8,
    DT_RELAENT = 9,
    DT_STRSZ = 10,
    DT_SYMENT = 11,
    DT_INIT = 12,
    DT_FINI = 13,
    DT_REL = 17,
    DT_PLTREL = 20,
    DT_TEXTREL = 22,
    DT_JMPREL = 23,
    DT_INIT_ARRAY = 25,
    DT_FINI_ARRAY = 26,
    DT_INIT_ARRAYSZ = 27,
    DT_FINI_ARRAYSZ = 28,
    DT_RELR = 36,
    DT_VERSYM = 0x6ffffff0
};

struct writable {
    struct writable *next;
    uint64_t start, size;
    uintptr_t window;
    size_t length;
};
struct module {
    struct module *next;
    struct aether_image image;
    const char *name;
    word base;
    struct aether_module hooks;
    struct module *parent;
    size_t visit;
    bool seen;
    struct writable *writable;
    const uint8_t *strings, *symbols, *buckets, *chains;
    word string_size;
    uint32_t symbol_count, bucket_count;
    struct {
        const uint8_t *data;
        size_t count;
    } tables[2];
};

/* libsys itself cannot require a heap. Scratch objects are page-backed
 * and discarded with the link transaction. */
static void *scratch(size_t size) {
    if (size > SIZE_MAX - AETHER_PAGE_SIZE)
        return NULL;
    size_t length =
        (size + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    int64_t address = aether_map(&(struct aether_map_options){
        .version = AETHER_MAP_OPTIONS_VERSION,
        .flags = AETHER_MAP_ANONYMOUS,
        .length = length,
        .protections = AETHER_PROT_READ | AETHER_PROT_WRITE});
    return address < 0 ? NULL : (void *)(uintptr_t)address;
}

static void discard(void *p, size_t size) {
    (void)aether_unmap(0, (uintptr_t)p,
                       (size + AETHER_PAGE_SIZE - 1) &
                           ~(size_t)(AETHER_PAGE_SIZE - 1));
}

static const uint8_t *file_range(const struct module *m, word address,
                                 size_t length) {
    for (size_t i = 0; i < m->image.header_count; ++i) {
        struct aether_image_segment segment;
        if (aether_image_segment(&m->image, i, &segment) ||
            address < segment.address)
            continue;
        uint64_t offset = address - segment.address;
        if (offset <= segment.file_size && length <= segment.file_size - offset)
            return m->image.data + segment.offset + offset;
    }
    return NULL;
}

static uint32_t load32(const uint8_t *table, uint32_t index) {
    uint32_t value;
    memcpy(&value, table + (size_t)index * sizeof(value), sizeof(value));
    return value;
}

static struct dynamic tag_at(const struct module *m, size_t index) {
    struct dynamic tag;
    memcpy(&tag, m->image.data + m->image.dynamic_offset + index * sizeof(tag),
           sizeof(tag));
    return tag;
}

static int parse(struct module *m) {
    word strings = 0, symbols = 0, hash = 0;
    word rela[] = {0, 0}, sizes[] = {0, 0};
    size_t count = m->image.dynamic_size / sizeof(struct dynamic);
    size_t i;
    for (i = 0; i < count; ++i) {
        struct dynamic d = tag_at(m, i);
        if (d.tag == DT_END)
            break;
        switch (d.tag) {
        case DT_HASH:
            hash = d.value;
            break;
        case DT_STRTAB:
            strings = d.value;
            break;
        case DT_STRSZ:
            m->string_size = d.value;
            break;
        case DT_SYMTAB:
            symbols = d.value;
            break;
        case DT_RELA:
            rela[0] = d.value;
            break;
        case DT_RELASZ:
            sizes[0] = d.value;
            break;
        case DT_JMPREL:
            rela[1] = d.value;
            break;
        case DT_PLTRELSZ:
            sizes[1] = d.value;
            break;
        case DT_PLTREL:
            if (d.value != DT_RELA)
                return AETHER_NOT_SUPPORTED;
            break;
        case DT_RELAENT:
            if (d.value != sizeof(struct relocation))
                return AETHER_INVALID;
            break;
        case DT_SYMENT:
            if (d.value != sizeof(struct symbol))
                return AETHER_INVALID;
            break;
        case DT_INIT:
            m->hooks.init = d.value;
            break;
        case DT_FINI:
            m->hooks.fini = d.value;
            break;
        case DT_INIT_ARRAY:
            m->hooks.init_array = d.value;
            break;
        case DT_FINI_ARRAY:
            m->hooks.fini_array = d.value;
            break;
        case DT_INIT_ARRAYSZ:
        case DT_FINI_ARRAYSZ:
            if (d.value % sizeof(word))
                return AETHER_INVALID;
            if (d.tag == DT_INIT_ARRAYSZ)
                m->hooks.init_count = d.value / sizeof(word);
            else
                m->hooks.fini_count = d.value / sizeof(word);
            break;
        case DT_REL:
        case DT_RELR:
        case DT_TEXTREL:
        case DT_VERSYM:
            return AETHER_NOT_SUPPORTED;
        }
    }
    if (i == count || !strings || !hash || !symbols || !m->string_size)
        return AETHER_INVALID;
    m->strings = file_range(m, strings, m->string_size);
    const uint8_t *table = file_range(m, hash, 8);
    if (!table || !m->strings || m->strings[m->string_size - 1] != 0)
        return AETHER_INVALID;
    m->bucket_count = load32(table, 0);
    m->symbol_count = load32(table, 1);
    uint64_t entries = (uint64_t)m->bucket_count + m->symbol_count + 2;
    if (!m->bucket_count || !m->symbol_count || entries > SIZE_MAX / 4 ||
        (uint64_t)m->symbol_count * sizeof(struct symbol) > SIZE_MAX ||
        !file_range(m, hash, (size_t)entries * 4))
        return AETHER_INVALID;
    m->buckets = table + 8;
    m->chains = m->buckets + (size_t)m->bucket_count * 4;
    m->symbols =
        file_range(m, symbols, (size_t)m->symbol_count * sizeof(struct symbol));
    if (!m->symbols)
        return AETHER_INVALID;
    for (i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        if (!sizes[i])
            continue;
        const uint8_t *bytes = file_range(m, rela[i], sizes[i]);
        if (!bytes || sizes[i] % sizeof(struct relocation))
            return AETHER_INVALID;
        m->tables[i].data = bytes;
        m->tables[i].count = sizes[i] / sizeof(struct relocation);
    }
    return AETHER_OK;
}

static bool same(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static int dependency(const struct aether_image_source *source,
                      struct module **tail, const char *name) {
    /* No search path in the environment and no traversal through DT_NEEDED. */
    if (!*name || *name == '.')
        return AETHER_INVALID;
    for (const char *p = name; *p; ++p)
        if (*p == '/')
            return AETHER_DENIED;
    const char prefix[] = "/lib/";
    size_t size = sizeof(prefix) + strlen(name);
    char *path = scratch(size);
    if (!path)
        return AETHER_NO_MEMORY;
    memcpy(path, prefix, sizeof(prefix) - 1);
    memcpy(path + sizeof(prefix) - 1, name, size - sizeof(prefix) + 1);
    const void *data;
    size_t bytes;
    int status = source->open(source->context, path, &data, &bytes);
    discard(path, size);
    if (status)
        return status;
    struct module *m = scratch(sizeof(*m));
    if (!m) {
        source->close(source->context, data);
        return AETHER_NO_MEMORY;
    }
    status = aether_image_dynamic(
        &m->image, data, bytes, aether_native_machine(), aether_native_class(),
        AETHER_PAGE_SIZE, UINTPTR_MAX, true);
    if (status) {
        source->close(source->context, data);
        discard(m, sizeof(*m));
        return status;
    }
    m->name = name;
    (*tail)->next = m;
    *tail = m;
    return AETHER_OK;
}

static int collect(struct module *root,
                   const struct aether_image_source *source, uint64_t limit) {
    struct module *tail = root;
    uint64_t base = AETHER_PAGE_SIZE;
    for (struct module *m = root; m; m = m->next) {
        if (base > limit || m->image.end > limit - base)
            return AETHER_LIMIT;
        m->base = (word)base;
        base += m->image.end + AETHER_PAGE_SIZE;
        int status = parse(m);
        if (status)
            return status;
        size_t count = m->image.dynamic_size / sizeof(struct dynamic);
        for (size_t i = 0; i < count; ++i) {
            struct dynamic d = tag_at(m, i);
            if (d.tag == DT_END)
                break;
            if (d.tag != DT_NEEDED)
                continue;
            if (d.value >= m->string_size)
                return AETHER_INVALID;
            const char *name = (const char *)m->strings + d.value;
            struct module *existing = root->next;
            while (existing && !same(name, existing->name))
                existing = existing->next;
            if (!existing) {
                status = dependency(source, &tail, name);
                if (status)
                    return status;
            }
        }
    }
    return AETHER_OK;
}

static int map_segments(struct module *m, aether_handle_t space,
                        const struct aether_image_source *source) {
    for (size_t i = 0; i < m->image.header_count; ++i) {
        struct aether_image_segment seg;
        if (aether_image_segment(&m->image, i, &seg))
            continue;
        size_t prefix = seg.address % AETHER_PAGE_SIZE;
        size_t length = (prefix + seg.memory_size + AETHER_PAGE_SIZE - 1) &
                        ~(size_t)(AETHER_PAGE_SIZE - 1);
        uint64_t address = m->base + seg.address - prefix;
        const void *data = m->image.data + seg.offset;
        if (!(seg.protections & AETHER_PROT_WRITE)) {
            int status =
                image_install_memory(space, address, length, seg.protections,
                                     data, seg.file_size, prefix, source);
            if (status)
                return status;
            continue;
        }
        struct writable *w = scratch(sizeof(*w));
        if (!w)
            return AETHER_NO_MEMORY;
        w->next = m->writable;
        m->writable = w;
        w->start = seg.address;
        w->size = seg.memory_size;
        w->length = length;
        int64_t mem = aether_memory_create(length, seg.protections);
        if (mem < 0)
            return (int)mem;
        aether_handle_t memory = (aether_handle_t)mem;
        int64_t window = aether_map_any(0, memory, 0, length, seg.protections);
        if (window < 0) {
            (void)aether_destroy_handle(memory);
            return (int)window;
        }
        w->window = (uintptr_t)window;
        memcpy((uint8_t *)w->window + prefix, data, seg.file_size);
        int status = aether_map_fixed(space, address, memory, 0, length,
                                      seg.protections);
        (void)aether_destroy_handle(memory);
        if (status)
            return status;
    }
    return AETHER_OK;
}

static bool symbol_at(const struct module *m, uint32_t index,
                      struct symbol *sym) {
    if (index >= m->symbol_count)
        return false;
    memcpy(sym, m->symbols + (size_t)index * sizeof(*sym), sizeof(*sym));
    return sym->name < m->string_size && (sym->info & 15U) <= 3;
}

static uint32_t elf_hash(const char *name) {
    uint32_t hash = 0;
    while (*name) {
        hash = (hash << 4) + (unsigned char)*name++;
        uint32_t hi = hash & UINT32_C(0xf0000000);
        hash ^= hi >> 24;
        hash &= ~hi;
    }
    return hash;
}

static int resolve(const struct module *root, const struct module *from,
                   uint32_t index, word *value) {
    struct symbol need;
    if (!symbol_at(from, index, &need))
        return AETHER_INVALID;
    if (need.section && (!(need.info >> 4) || (need.visibility & 3U))) {
        *value = from->base + need.value;
        return AETHER_OK;
    }
    const char *name = (const char *)from->strings + need.name;
    uint32_t hash = elf_hash(name);
    for (const struct module *m = root; m; m = m->next) {
        uint32_t i = load32(m->buckets, hash % m->bucket_count);
        for (uint32_t steps = 0; i; ++steps) {
            struct symbol sym;
            if (steps >= m->symbol_count || !symbol_at(m, i, &sym))
                return AETHER_INVALID;
            if (sym.section && (sym.info >> 4) && (sym.visibility & 3U) != 2 &&
                same(name, (const char *)m->strings + sym.name)) {
                if (sym.value > m->image.end ||
                    sym.size > m->image.end - sym.value)
                    return AETHER_INVALID;
                *value = m->base + sym.value;
                return AETHER_OK;
            }
            i = load32(m->chains, i);
        }
    }
    if ((need.info >> 4) == 2) {
        *value = 0;
        return AETHER_OK;
    }
    return AETHER_NOT_FOUND;
}

static int relocate(struct module *root, struct module *m,
                    struct relocation r) {
#if UINTPTR_MAX == UINT64_MAX
    uint32_t type = (uint32_t)r.info, index = (uint32_t)(r.info >> 32);
#else
    uint32_t type = r.info & 255, index = r.info >> 8;
#endif
    if (!type)
        return AETHER_OK;
    word value = 0;
    if (index) {
        int status = resolve(root, m, index, &value);
        if (status)
            return status;
    }
    switch (type) {
#if defined(__x86_64__)
    case 8:
        value = m->base + r.addend;
        break; /* R_X86_64_RELATIVE */
    case 1:
        value += r.addend;
        break; /* R_X86_64_64 */
    case 6:
    case 7:
        break; /* GLOB_DAT, JUMP_SLOT */
#elif defined(__aarch64__)
    case 1027:
        value = m->base + r.addend;
        break;
    case 257:
    case 1025:
    case 1026:
        value += r.addend;
        break;
#elif defined(__riscv)
    case 3:
        value = m->base + r.addend;
        break;
    case sizeof(word) / 4:
        value += r.addend;
        break;
    case 5:
        break;
#endif
    default:
        return AETHER_NOT_SUPPORTED;
    }
    for (struct writable *w = m->writable; w; w = w->next) {
        if (r.offset < w->start || w->size < sizeof(word) ||
            r.offset - w->start > w->size - sizeof(word))
            continue;
        size_t at = (size_t)(r.offset - w->start + w->start % AETHER_PAGE_SIZE);
        memcpy((void *)(w->window + at), &value, sizeof(value));
        return AETHER_OK;
    }
    return AETHER_DENIED;
}

static int fixup(struct module *root, struct module *m, aether_handle_t space) {
    for (size_t i = 0; i < sizeof(m->tables) / sizeof(*m->tables); ++i)
        for (size_t j = 0; j < m->tables[i].count; ++j) {
            struct relocation r;
            memcpy(&r, m->tables[i].data + j * sizeof(r), sizeof(r));
            int status = relocate(root, m, r);
            if (status)
                return status;
        }
    if (m->image.relro_size) {
        uint64_t begin = m->image.relro & ~(AETHER_PAGE_SIZE - 1);
        uint64_t end = m->image.relro + m->image.relro_size;
        if (end > m->image.end || end % AETHER_PAGE_SIZE)
            return AETHER_INVALID;
        return aether_protect(space, m->base + begin, end - begin,
                              AETHER_PROT_READ);
    }
    return AETHER_OK;
}

static bool module_address(struct module *m, word *address, size_t count) {
    if (!count) {
        *address = 0;
        return true;
    }
    if (!*address || *address % sizeof(word) ||
        !file_range(m, *address, count * sizeof(word)))
        return false;
    *address += m->base;
    return true;
}

static bool module_entry(struct module *m, word *address) {
    if (!*address)
        return true;
    for (size_t i = 0; i < m->image.header_count; ++i) {
        struct aether_image_segment seg;
        if (!aether_image_segment(&m->image, i, &seg) &&
            (seg.protections & AETHER_PROT_EXECUTE) &&
            *address >= seg.address && *address - seg.address < seg.file_size) {
            *address += m->base;
            return true;
        }
    }
    return false;
}

/* The child calls its own initializers after TLS and descriptors are ready.
 * Keep lookup order independent from dependency-first initialization order. */
static int install_hooks(struct module *root, aether_handle_t space,
                         uint64_t limit, uintptr_t *address) {
    size_t count = 0;
    uint64_t end = 0;
    *address = 0;
    for (struct module *m = root; m; m = m->next) {
        struct aether_module *h = &m->hooks;
        end = m->base + m->image.end;
        if (!module_address(m, &h->init_array, h->init_count) ||
            !module_address(m, &h->fini_array, h->fini_count) ||
            !module_entry(m, &h->init) || !module_entry(m, &h->fini))
            return AETHER_INVALID;
        if (h->init || h->init_array || h->fini || h->fini_array)
            ++count;
    }
    if (!count)
        return AETHER_OK;
    if (count > (SIZE_MAX - AETHER_PAGE_SIZE - sizeof(struct aether_modules)) /
                    sizeof(struct aether_module))
        return AETHER_LIMIT;
    size_t bytes =
        sizeof(struct aether_modules) + count * sizeof(struct aether_module);
    size_t length =
        (bytes + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    if (end > limit || length > limit - end)
        return AETHER_LIMIT;
    struct aether_modules *list = scratch(length);
    if (!list)
        return AETHER_NO_MEMORY;
    struct module *m = root;
    root->seen = true;
    while (m) {
        struct dynamic d = tag_at(m, m->visit++);
        if (d.tag == DT_END) {
            struct aether_module h = m->hooks;
            if (h.init || h.init_array || h.fini || h.fini_array)
                list->entries[list->count++] = h;
            m = m->parent;
        } else if (d.tag == DT_NEEDED) {
            const char *name = (const char *)m->strings + d.value;
            struct module *dep = root->next;
            while (dep && !same(name, dep->name))
                dep = dep->next;
            if (dep && !dep->seen) {
                dep->parent = m;
                dep->seen = true;
                m = dep;
            }
        }
    }
    int result = image_install_memory(space, end, length, AETHER_PROT_READ,
                                      list, bytes, 0, NULL);
    discard(list, length);
    if (!result)
        *address = (uintptr_t)end;
    return result;
}

int image_link(aether_handle_t space, struct aether_image *image,
               uint64_t limit, const struct aether_image_source *source,
               uintptr_t *modules) {
    struct module executable = {.image = *image};
    int status = collect(&executable, source, limit);
    for (struct module *m = &executable; !status && m; m = m->next) {
        status = map_segments(m, space, source);
        if (!status)
            status = fixup(&executable, m, space);
    }
    if (!status)
        status = install_hooks(&executable, space, limit, modules);
    if (!status)
        image->entry += executable.base;
    for (struct module *m = &executable, *next; m; m = next) {
        next = m->next;
        while (m->writable) {
            struct writable *w = m->writable;
            m->writable = w->next;
            if (w->window)
                (void)aether_unmap(0, w->window, w->length);
            discard(w, sizeof(*w));
        }
        if (m != &executable) {
            source->close(source->context, m->image.data);
            discard(m, sizeof(*m));
        }
    }
    return status;
}
