/* Eager ELF linking in the parent, before the child's first instruction.
 * The same source supplies executables and dependencies, whether an archive
 * or a filesystem driver. No code from an image runs in the caller. */
#include "link.h"
#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/library.h>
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
    DT_SONAME = 14,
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

struct symbol_table {
    word base, end, string_size;
    const uint8_t *strings, *symbols, *buckets, *chains;
    const char *soname;
    uint32_t symbol_count, bucket_count;
};

struct link_map {
    size_t count;
    struct symbol_table tables[];
};

struct module {
    struct module *next;
    struct aether_image image;
    const char *name;
    word base;
    bool mapped;
    struct aether_module hooks;
    struct module *parent;
    size_t visit;
    bool seen;
    struct writable *writable;
    word string_address, symbol_address, hash_address;
    struct symbol_table exports;
    struct {
        const uint8_t *data;
        size_t count;
    } tables[2];
};

struct borrowed_library {
    struct borrowed_library *next;
    struct aether_library *owner;
};

struct aether_library {
    struct module root;
    struct aether_modules *hooks;
    size_t hooks_size;
    size_t references;
    void (*finalize)(const struct aether_library *);
    struct borrowed_library *borrowed;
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
    word soname = 0;
    bool has_soname = false;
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
            m->exports.string_size = d.value;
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
        case DT_SONAME:
            soname = d.value;
            has_soname = true;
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
    if (i == count || !strings || !hash || !symbols || !m->exports.string_size)
        return AETHER_INVALID;
    m->string_address = strings;
    m->symbol_address = symbols;
    m->hash_address = hash;
    m->exports.base = m->base;
    m->exports.end = m->image.end;
    m->exports.strings = file_range(m, strings, m->exports.string_size);
    const uint8_t *table = file_range(m, hash, 8);
    if (!table || !m->exports.strings ||
        m->exports.strings[m->exports.string_size - 1] != 0)
        return AETHER_INVALID;
    m->exports.bucket_count = load32(table, 0);
    m->exports.symbol_count = load32(table, 1);
    uint64_t entries =
        (uint64_t)m->exports.bucket_count + m->exports.symbol_count + 2;
    if (!m->exports.bucket_count || !m->exports.symbol_count ||
        entries > SIZE_MAX / 4 ||
        (uint64_t)m->exports.symbol_count * sizeof(struct symbol) > SIZE_MAX ||
        !file_range(m, hash, (size_t)entries * 4))
        return AETHER_INVALID;
    m->exports.buckets = table + 8;
    m->exports.chains =
        m->exports.buckets + (size_t)m->exports.bucket_count * 4;
    m->exports.symbols = file_range(
        m, symbols, (size_t)m->exports.symbol_count * sizeof(struct symbol));
    if (!m->exports.symbols)
        return AETHER_INVALID;
    if (has_soname) {
        if (soname >= m->exports.string_size)
            return AETHER_INVALID;
        m->exports.soname = (const char *)m->exports.strings + soname;
    }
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

static bool startup_has(const struct link_map *map, const char *name) {
    if (map)
        for (size_t i = 0; i < map->count; ++i)
            if (map->tables[i].soname && same(map->tables[i].soname, name))
                return true;
    return false;
}

static bool loaded_has(const struct aether_library *library, const char *name) {
    for (const struct module *m = &library->root; m; m = m->next)
        if (m->exports.soname && same(m->exports.soname, name))
            return true;
    for (const struct borrowed_library *entry = library->borrowed; entry;
         entry = entry->next)
        if (loaded_has(entry->owner, name))
            return true;
    return false;
}

static int reuse_dependency(struct aether_library *library, const char *name,
                            struct aether_library *const *scope, size_t count) {
    if (!library)
        return AETHER_NOT_FOUND;
    for (struct borrowed_library *entry = library->borrowed; entry;
         entry = entry->next)
        if (loaded_has(entry->owner, name))
            return AETHER_OK;
    for (size_t index = 0; index < count; ++index) {
        struct aether_library *candidate = scope[index];
        const struct module *m = &candidate->root;
        while (m && (!m->exports.soname || !same(m->exports.soname, name)))
            m = m->next;
        if (!m)
            continue;
        struct borrowed_library *entry = scratch(sizeof(*entry));
        if (!entry)
            return AETHER_NO_MEMORY;
        aether_library_retain(candidate);
        *entry = (struct borrowed_library){.next = library->borrowed,
                                           .owner = candidate};
        library->borrowed = entry;
        return AETHER_OK;
    }
    return AETHER_NOT_FOUND;
}

static int collect(struct module *root,
                   const struct aether_image_source *source, uint64_t limit,
                   const struct link_map *startup, struct aether_library *lib,
                   struct aether_library *const *scope, size_t scope_count) {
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
        if (m == root && m->name && m->exports.soname)
            m->name = m->exports.soname;
        size_t count = m->image.dynamic_size / sizeof(struct dynamic);
        for (size_t i = 0; i < count; ++i) {
            struct dynamic d = tag_at(m, i);
            if (d.tag == DT_END)
                break;
            if (d.tag != DT_NEEDED)
                continue;
            if (d.value >= m->exports.string_size)
                return AETHER_INVALID;
            const char *name = (const char *)m->exports.strings + d.value;
            struct module *existing = root;
            while (existing && (!existing->name || !same(name, existing->name)))
                existing = existing->next;
            if (!existing && !startup_has(startup, name)) {
                status = reuse_dependency(lib, name, scope, scope_count);
                if (status == AETHER_NOT_FOUND)
                    status = dependency(source, &tail, name);
                if (status)
                    return status;
            }
        }
    }
    return AETHER_OK;
}

static int map_segments(struct module *m, aether_handle_t space,
                        const struct aether_image_source *source,
                        bool replace) {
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
                replace ? image_install_reserved(address, length,
                                                 seg.protections, data,
                                                 seg.file_size, prefix, source)
                        : image_install_memory(space, address, length,
                                               seg.protections, data,
                                               seg.file_size, prefix, source);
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
        int status = image_map_segment(space, address, memory, length,
                                       seg.protections, replace);
        (void)aether_destroy_handle(memory);
        if (status)
            return status;
    }
    return AETHER_OK;
}

static bool symbol_at(const struct symbol_table *table, uint32_t index,
                      struct symbol *sym) {
    if (index >= table->symbol_count)
        return false;
    memcpy(sym, table->symbols + (size_t)index * sizeof(*sym), sizeof(*sym));
    return sym->name < table->string_size && (sym->info & 15U) <= 3;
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

static int exported_symbol(const struct symbol_table *table, const char *name,
                           uint32_t hash, word *value) {
    uint32_t i = load32(table->buckets, hash % table->bucket_count);
    for (uint32_t steps = 0; i; ++steps) {
        struct symbol sym;
        if (steps >= table->symbol_count || !symbol_at(table, i, &sym))
            return AETHER_INVALID;
        if (sym.section && (sym.info >> 4) && (sym.visibility & 3U) != 2 &&
            same(name, (const char *)table->strings + sym.name)) {
            if (sym.value > table->end || sym.size > table->end - sym.value)
                return AETHER_INVALID;
            *value = table->base + sym.value;
            return AETHER_OK;
        }
        i = load32(table->chains, i);
    }
    return AETHER_NOT_FOUND;
}

static int map_symbol(const struct link_map *map, const char *name,
                      uint32_t hash, word *value) {
    if (map)
        for (size_t index = 0; index < map->count; ++index) {
            int status =
                exported_symbol(&map->tables[index], name, hash, value);
            if (status != AETHER_NOT_FOUND)
                return status;
        }
    return AETHER_NOT_FOUND;
}

static int library_symbol(const struct aether_library *library,
                          const char *name, uint32_t hash, word *value) {
    for (const struct module *m = &library->root; m; m = m->next) {
        int status = exported_symbol(&m->exports, name, hash, value);
        if (status != AETHER_NOT_FOUND)
            return status;
    }
    for (const struct borrowed_library *entry = library->borrowed; entry;
         entry = entry->next) {
        int status = library_symbol(entry->owner, name, hash, value);
        if (status != AETHER_NOT_FOUND)
            return status;
    }
    return AETHER_NOT_FOUND;
}

static int resolve(const struct module *root, const struct module *from,
                   uint32_t index, word *value, const struct link_map *startup,
                   const struct borrowed_library *borrowed) {
    struct symbol need;
    if (!symbol_at(&from->exports, index, &need))
        return AETHER_INVALID;
    if (need.section && (!(need.info >> 4) || (need.visibility & 3U))) {
        *value = from->base + need.value;
        return AETHER_OK;
    }
    const char *name = (const char *)from->exports.strings + need.name;
    uint32_t hash = elf_hash(name);
    int status = map_symbol(startup, name, hash, value);
    if (status != AETHER_NOT_FOUND)
        return status;
    for (const struct module *m = root; m; m = m->next) {
        status = exported_symbol(&m->exports, name, hash, value);
        if (status != AETHER_NOT_FOUND)
            return status;
    }
    for (const struct borrowed_library *entry = borrowed; entry;
         entry = entry->next) {
        status = library_symbol(entry->owner, name, hash, value);
        if (status != AETHER_NOT_FOUND)
            return status;
    }
    if ((need.info >> 4) == 2) {
        *value = 0;
        return AETHER_OK;
    }
    return AETHER_NOT_FOUND;
}

static int relocate(struct module *root, struct module *m, struct relocation r,
                    const struct link_map *startup,
                    const struct borrowed_library *borrowed) {
#if UINTPTR_MAX == UINT64_MAX
    uint32_t type = (uint32_t)r.info, index = (uint32_t)(r.info >> 32);
#else
    uint32_t type = r.info & 255, index = r.info >> 8;
#endif
    if (!type)
        return AETHER_OK;
    word value = 0;
    if (index) {
        int status = resolve(root, m, index, &value, startup, borrowed);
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

static int fixup(struct module *root, struct module *m, aether_handle_t space,
                 const struct link_map *startup,
                 const struct borrowed_library *borrowed) {
    for (size_t i = 0; i < sizeof(m->tables) / sizeof(*m->tables); ++i)
        for (size_t j = 0; j < m->tables[i].count; ++j) {
            struct relocation r;
            memcpy(&r, m->tables[i].data + j * sizeof(r), sizeof(r));
            int status = relocate(root, m, r, startup, borrowed);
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

/* Keep lookup order independent from dependency-first initialization order. */
static int prepare_hooks(struct module *root, struct aether_modules **out,
                         size_t *bytes) {
    size_t count = 0;
    *out = NULL;
    *bytes = 0;
    for (struct module *m = root; m; m = m->next) {
        struct aether_module *h = &m->hooks;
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
    *bytes =
        sizeof(struct aether_modules) + count * sizeof(struct aether_module);
    struct aether_modules *list = scratch(*bytes);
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
            const char *name = (const char *)m->exports.strings + d.value;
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
    *out = list;
    return AETHER_OK;
}

/* The child calls its own initializers after TLS and descriptors are ready. */
static int install_hooks(struct module *root, aether_handle_t space,
                         uint64_t limit, uintptr_t *address, uint64_t *next) {
    uint64_t end = 0;
    for (struct module *m = root; m; m = m->next)
        end = m->base + m->image.end;
    *address = 0;
    *next = end;
    struct aether_modules *list;
    size_t bytes;
    int result = prepare_hooks(root, &list, &bytes);
    if (result || !list)
        return result;
    size_t length =
        (bytes + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    result = end > limit || length > limit - end
                 ? AETHER_LIMIT
                 : image_install_memory(space, end, length, AETHER_PROT_READ,
                                        list, bytes, 0, NULL);
    discard(list, bytes);
    if (!result) {
        *address = (uintptr_t)end;
        *next += length;
    }
    return result;
}

static bool readable_range(const struct module *m, word address,
                           size_t length) {
    for (size_t i = 0; i < m->image.header_count; ++i) {
        struct aether_image_segment segment;
        if (aether_image_segment(&m->image, i, &segment) ||
            !(segment.protections & AETHER_PROT_READ) ||
            address < segment.address)
            continue;
        uint64_t offset = address - segment.address;
        if (offset <= segment.file_size && length <= segment.file_size - offset)
            return true;
    }
    return false;
}

static bool live_exports(const struct module *m, struct symbol_table *view) {
    size_t bucket_bytes = (size_t)m->exports.bucket_count * sizeof(uint32_t);
    size_t chain_bytes = (size_t)m->exports.symbol_count * sizeof(uint32_t);
    size_t symbol_bytes =
        (size_t)m->exports.symbol_count * sizeof(struct symbol);
    if (!readable_range(m, m->hash_address, 8 + bucket_bytes + chain_bytes) ||
        !readable_range(m, m->symbol_address, symbol_bytes) ||
        !readable_range(m, m->string_address, m->exports.string_size))
        return false;
    *view = m->exports;
    view->strings = (const uint8_t *)(m->base + m->string_address);
    view->symbols = (const uint8_t *)(m->base + m->symbol_address);
    view->buckets = (const uint8_t *)(m->base + m->hash_address + 8);
    view->chains = view->buckets + bucket_bytes;
    if (view->soname)
        view->soname = (const char *)view->strings +
                       (m->exports.soname - (const char *)m->exports.strings);
    return true;
}

/* Keep only live symbol metadata. The parent can release the image source
 * immediately and the program can still use its startup export scope. */
static int install_link_map(struct module *root, aether_handle_t space,
                            uint64_t address, uint64_t limit, uintptr_t *out) {
    size_t count = 0;
    for (struct module *m = root; m; m = m->next)
        ++count;
    if (count > (SIZE_MAX - AETHER_PAGE_SIZE - sizeof(struct link_map)) /
                    sizeof(struct symbol_table))
        return AETHER_LIMIT;
    size_t bytes =
        sizeof(struct link_map) + count * sizeof(struct symbol_table);
    size_t length =
        (bytes + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    if (address > limit || length > limit - address)
        return AETHER_LIMIT;
    struct link_map *map = scratch(length);
    if (!map)
        return AETHER_NO_MEMORY;
    for (struct module *m = root; m; m = m->next)
        if (live_exports(m, &map->tables[map->count]))
            ++map->count;
    int status = image_install_memory(space, address, length, AETHER_PROT_READ,
                                      map, bytes, 0, NULL);
    discard(map, length);
    if (status == AETHER_OK)
        *out = (uintptr_t)address;
    return status;
}

static const struct link_map *startup_link_map(void) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (boot && boot->auxv)
        for (const uintptr_t *aux = (const void *)(uintptr_t)boot->auxv; aux[0];
             aux += 2)
            if (aux[0] == AETHER_AT_LINK_MAP)
                return (const struct link_map *)aux[1];
    return NULL;
}

void *aether_startup_symbol(const char *name) {
    if (!name || !*name)
        return NULL;
    word address;
    return map_symbol(startup_link_map(), name, elf_hash(name), &address) ==
                   AETHER_OK
               ? (void *)address
               : NULL;
}

static void close_relocation_windows(struct module *m) {
    while (m->writable) {
        struct writable *w = m->writable;
        m->writable = w->next;
        if (w->window)
            (void)aether_unmap(0, w->window, w->length);
        discard(w, sizeof(*w));
    }
}

int image_link(aether_handle_t space, struct aether_image *image,
               uint64_t limit, const struct aether_image_source *source,
               uintptr_t *modules, uintptr_t *link_map) {
    struct module executable = {.image = *image};
    int status = collect(&executable, source, limit, NULL, NULL, NULL, 0);
    for (struct module *m = &executable; !status && m; m = m->next) {
        status = map_segments(m, space, source, false);
        if (!status)
            status = fixup(&executable, m, space, NULL, NULL);
    }
    uint64_t metadata_end;
    if (!status)
        status =
            install_hooks(&executable, space, limit, modules, &metadata_end);
    if (!status)
        status =
            install_link_map(&executable, space, metadata_end, limit, link_map);
    if (!status)
        image->entry += executable.base;
    for (struct module *m = &executable, *next; m; m = next) {
        next = m->next;
        close_relocation_windows(m);
        if (m != &executable) {
            source->close(source->context, m->image.data);
            discard(m, sizeof(*m));
        }
    }
    return status;
}

typedef void (*module_callback)(void);

static void call_initializers(const struct aether_modules *modules) {
    if (!modules)
        return;
    for (size_t i = 0; i < modules->count; ++i) {
        const struct aether_module *module = &modules->entries[i];
        if (module->init)
            ((module_callback)module->init)();
        const module_callback *callbacks = (const void *)module->init_array;
        for (size_t j = 0; j < module->init_count; ++j)
            callbacks[j]();
    }
}

static void call_finalizers(const struct aether_modules *modules) {
    if (!modules)
        return;
    for (size_t i = modules->count; i; --i) {
        const struct aether_module *module = &modules->entries[i - 1];
        const module_callback *callbacks = (const void *)module->fini_array;
        for (size_t j = module->fini_count; j; --j)
            callbacks[j - 1]();
        if (module->fini)
            ((module_callback)module->fini)();
    }
}

static int unmap_library(struct aether_library *library) {
    int result = AETHER_OK;
    for (struct module *m = &library->root; m; m = m->next) {
        if (m->mapped) {
            int status = aether_unmap(0, m->base, m->image.end);
            if (status == AETHER_OK)
                m->mapped = false;
            else if (result == AETHER_OK)
                result = status;
        }
    }
    return result;
}

static void discard_library(struct aether_library *library) {
    struct module *m = library->root.next;
    while (m) {
        struct module *next = m->next;
        discard(m, sizeof(*m));
        m = next;
    }
    if (library->hooks)
        discard(library->hooks, library->hooks_size);
    while (library->borrowed) {
        struct borrowed_library *entry = library->borrowed;
        library->borrowed = entry->next;
        (void)aether_library_close(entry->owner);
        discard(entry, sizeof(*entry));
    }
    discard(library, sizeof(*library));
}

static int map_library(struct aether_library *library,
                       const struct aether_image_source *source,
                       const struct link_map *startup) {
    struct module *root = &library->root;
    for (struct module *m = root; m; m = m->next) {
        const struct aether_map_options options = {
            .version = AETHER_MAP_OPTIONS_VERSION,
            .flags = AETHER_MAP_ANONYMOUS,
            .length = m->image.end};
        int64_t base = aether_map(&options);
        if (base < 0)
            return (int)base;
        m->base = (word)base;
        m->exports.base = m->base;
        m->mapped = true;
        int status = map_segments(m, 0, source, true);
        if (status)
            return status;
    }
    for (struct module *m = root; m; m = m->next) {
        int status = fixup(root, m, 0, startup, library->borrowed);
        if (status)
            return status;
    }
    int status = prepare_hooks(root, &library->hooks, &library->hooks_size);
    if (status)
        return status;
    for (struct module *m = root; m; m = m->next) {
        struct symbol_table exports;
        if (!live_exports(m, &exports))
            return AETHER_INVALID;
        m->exports = exports;
    }
    return AETHER_OK;
}

int aether_library_open(const struct aether_image_source *source,
                        const char *path, struct aether_library **out) {
    return aether_library_open_scoped(source, path, NULL, 0, out);
}

int aether_library_open_scoped(const struct aether_image_source *source,
                               const char *path,
                               struct aether_library *const *scope,
                               size_t count, struct aether_library **out) {
    if (!source || !source->open || !source->close || !path || !*path || !out)
        return AETHER_INVALID;
    if (count && !scope)
        return AETHER_INVALID;
    for (size_t i = 0; i < count; ++i)
        if (!scope[i])
            return AETHER_INVALID;
    *out = NULL;
    struct aether_library *library = scratch(sizeof(*library));
    if (!library)
        return AETHER_NO_MEMORY;
    library->references = 1;
    const void *data;
    size_t bytes;
    int status = source->open(source->context, path, &data, &bytes);
    if (status) {
        discard(library, sizeof(*library));
        return status;
    }

    uint64_t limit = UINTPTR_MAX;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) ==
        sizeof(info))
        limit = info.user_address_limit;
    struct module *root = &library->root;
    root->name = path;
    for (const char *p = path; *p; ++p)
        if (*p == '/')
            root->name = p + 1;
    status = aether_image_dynamic(
        &root->image, data, bytes, aether_native_machine(),
        aether_native_class(), AETHER_PAGE_SIZE, limit, true);
    const struct link_map *startup = startup_link_map();
    if (status == AETHER_OK)
        status = collect(root, source, limit, startup, library, scope, count);
    if (status == AETHER_OK)
        status = map_library(library, source, startup);
    for (struct module *m = root; m; m = m->next) {
        close_relocation_windows(m);
        source->close(source->context, m == root ? data : m->image.data);
    }
    if (status) {
        (void)unmap_library(library);
        discard_library(library);
        return status;
    }
    call_initializers(library->hooks);
    *out = library;
    return AETHER_OK;
}

void *aether_library_find(const struct aether_library *library,
                          const char *name) {
    if (!library || !name || !*name)
        return NULL;
    word address;
    return library_symbol(library, name, elf_hash(name), &address) == AETHER_OK
               ? (void *)address
               : NULL;
}

bool aether_library_contains(const struct aether_library *library,
                             const void *address) {
    for (const struct module *m = &library->root; m; m = m->next)
        if (m->mapped && (uintptr_t)address - m->base < m->image.end)
            return true;
    return false;
}

void aether_library_set_finalizer(
    struct aether_library *library,
    void (*finalize)(const struct aether_library *)) {
    library->finalize = finalize;
}

void aether_library_retain(struct aether_library *library) {
    __atomic_add_fetch(&library->references, 1, __ATOMIC_RELAXED);
}

int aether_library_close(struct aether_library *library) {
    if (!library)
        return AETHER_INVALID;
    if (__atomic_sub_fetch(&library->references, 1, __ATOMIC_ACQ_REL))
        return AETHER_OK;
    if (library->finalize) {
        library->finalize(library);
        library->finalize = NULL;
    }
    if (library->hooks) {
        call_finalizers(library->hooks);
        discard(library->hooks, library->hooks_size);
        library->hooks = NULL;
    }
    int status = unmap_library(library);
    if (status == AETHER_OK)
        discard_library(library);
    else
        __atomic_store_n(&library->references, 1, __ATOMIC_RELEASE);
    return status;
}
