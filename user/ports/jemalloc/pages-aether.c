#include "jemalloc/internal/jemalloc_preamble.h"
#include "jemalloc/internal/pages.h"
#include "jemalloc/internal/jemalloc_internal_includes.h"

_Static_assert(PAGE == AETHER_PAGE_SIZE, "allocator page size mismatch");
const char *thp_mode_names[] = {"default", "always", "never", "not supported"};
thp_mode_t opt_thp = THP_MODE_DEFAULT;
thp_mode_t init_system_thp_mode = thp_mode_not_supported;

void *pages_map(void *addr, size_t size, size_t alignment, bool *commit) {
    size_t extra = !addr && alignment > PAGE ? alignment - PAGE : 0;
    if (size > SIZE_MAX - extra)
        return NULL;
    int64_t result = aether_map(&(struct aether_map_options){
        .version = AETHER_MAP_OPTIONS_VERSION,
        .flags = AETHER_MAP_ANONYMOUS | (addr ? AETHER_MAP_FIXED : 0),
        .hint = (uintptr_t)addr,
        .length = size + extra,
        .protections = AETHER_PROT_READ | AETHER_PROT_WRITE});
    if (result < 0)
        return NULL;
    uintptr_t start = result;
    size_t prefix = -start & (alignment - 1);
    if (prefix > extra) {
        aether_unmap(0, start, size + extra);
        return NULL;
    }
    if (prefix)
        aether_unmap(0, start, prefix);
    if (extra > prefix)
        aether_unmap(0, start + prefix + size, extra - prefix);
    *commit = true;
    return (void *)(start + prefix);
}

void pages_unmap(void *addr, size_t size) {
    if (aether_unmap(0, (uintptr_t)addr, size))
        abort();
}

bool pages_commit(void *addr, size_t size) {
    return aether_protect(0, (uintptr_t)addr, size,
                          AETHER_PROT_READ | AETHER_PROT_WRITE) != AETHER_OK;
}

bool pages_decommit(void *addr, size_t size) {
    return aether_discard(0, (uintptr_t)addr, size) ||
           aether_protect(0, (uintptr_t)addr, size, 0);
}

bool pages_purge_forced(void *addr, size_t size) {
    return aether_discard(0, (uintptr_t)addr, size) != AETHER_OK;
}

bool pages_purge_lazy(void *addr, size_t size) { return true; }
bool pages_huge(void *addr, size_t size) { return true; }
bool pages_nohuge(void *addr, size_t size) { return true; }
bool pages_dontdump(void *addr, size_t size) { return true; }
bool pages_dodump(void *addr, size_t size) { return true; }
bool pages_boot(void) { return false; }
void pages_set_thp_state(void *ptr, size_t size) {}

static void protect_guards(void *head, void *tail, uint32_t flags) {
    if ((head && aether_protect(0, (uintptr_t)head, PAGE, flags)) ||
        (tail && aether_protect(0, (uintptr_t)tail, PAGE, flags)))
        abort();
}

void pages_mark_guards(void *head, void *tail) {
    protect_guards(head, tail, 0);
}

void pages_unmark_guards(void *head, void *tail) {
    protect_guards(head, tail, AETHER_PROT_READ | AETHER_PROT_WRITE);
}

/* C23 sized deallocation uses the existing jemalloc sized-free API. */
JEMALLOC_EXPORT void je_free_sized(void *ptr, size_t size) {
    if (ptr)
        je_sdallocx(ptr, size, 0);
}

JEMALLOC_EXPORT void je_free_aligned_sized(void *ptr, size_t alignment,
                                           size_t size) {
    if (ptr)
        je_sdallocx(ptr, size, MALLOCX_LG_ALIGN(__builtin_ctzl(alignment)));
}
