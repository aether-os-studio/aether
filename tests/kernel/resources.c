#include "aether_test.h"

#if CONFIG_SELFTEST

#include <arch/mmu.h>
#include <kernel/address_space.h>
#include <kernel/cpu.h>
#include <kernel/handle.h>
#include <kernel/heap.h>

/* Three pages at the top of user space, well clear of the addresses the user
 * payload itself is loaded at. */
#define SHARED_ADDRESS (USER_LIMIT - UINT64_C(0x400000))
#define ALIAS_ADDRESS (USER_LIMIT - UINT64_C(0x600000))
#define REPLACE_ADDRESS (USER_LIMIT - UINT64_C(0x800000))
#define TEST_TIMEOUT UINT64_C(10000000000)
#define READ_WRITE (AETHER_PROT_READ | AETHER_PROT_WRITE)
#define PHASE_ABORT UINT32_MAX

static struct address_space *shared_space;
static struct memory *shared_memory;
static struct memory *original_memory;
static struct memory *replacement_memory;
static struct handle_space *shared_handles;
static aether_handle_t memory_anchor;
static struct cpu *coordinator;
static atomic_uint ready;
static atomic_uint invalidated;
static atomic_uint retirement_ready;
static atomic_uint phase;

static bool asid_isolation(void) {
    uint32_t count = MIN(arch_asid_capacity(), 300U);
    struct address_space **spaces = heap_alloc(count * sizeof(*spaces));
    struct memory *first = memory_create(PAGE_SIZE, READ_WRITE);
    struct memory *second = memory_create(PAGE_SIZE, READ_WRITE);
    if (spaces == NULL || first == NULL || second == NULL || count < 2)
        return false;
    *(uint8_t *)memory_page(first, 0) = 0x11;
    *(uint8_t *)memory_page(second, 0) = 0x22;
    for (uint32_t index = 0; index < count; ++index) {
        spaces[index] = address_space_create();
        if (spaces[index] == NULL)
            return false;
    }
    if (count == arch_asid_capacity() && address_space_create() != NULL)
        return false;
    uint32_t other = count > 256 ? 256 : count - 1;
    uint16_t original_asid = address_space_asid(spaces[0]);
    uint8_t value;
    if (address_space_map(spaces[0], SHARED_ADDRESS, first, 0, PAGE_SIZE,
                          READ_WRITE) != AETHER_OK ||
        address_space_map(spaces[other], SHARED_ADDRESS, second, 0, PAGE_SIZE,
                          READ_WRITE) != AETHER_OK ||
        !address_space_activate(spaces[0]) ||
        arch_probe_read8((void *)SHARED_ADDRESS, &value) != 0 ||
        value != 0x11 || !address_space_activate(spaces[other]) ||
        arch_probe_read8((void *)SHARED_ADDRESS, &value) != 0 ||
        value != 0x22 || !address_space_activate(spaces[0]) ||
        arch_probe_read8((void *)SHARED_ADDRESS, &value) != 0 ||
        value != 0x11 || !address_space_activate(NULL))
        return false;
    if (address_space_protect(spaces[0], SHARED_ADDRESS, 2 * PAGE_SIZE, 0) !=
            AETHER_NOT_FOUND ||
        address_space_read(spaces[0], &value, SHARED_ADDRESS, 1) != AETHER_OK ||
        value != 0x11 ||
        address_space_map(spaces[0], ALIAS_ADDRESS, first, 0, PAGE_SIZE,
                          AETHER_PROT_READ) != AETHER_OK ||
        address_space_protect(spaces[0], ALIAS_ADDRESS, PAGE_SIZE,
                              READ_WRITE) != AETHER_DENIED ||
        address_space_protect(spaces[0], SHARED_ADDRESS, PAGE_SIZE, 0) !=
            AETHER_OK ||
        address_space_read(spaces[0], &value, SHARED_ADDRESS, 1) !=
            AETHER_DENIED ||
        !address_space_activate(spaces[0]) ||
        arch_probe_read8((void *)SHARED_ADDRESS, &value) == 0 ||
        address_space_protect(spaces[0], SHARED_ADDRESS, PAGE_SIZE,
                              READ_WRITE) != AETHER_OK ||
        arch_probe_read8((void *)SHARED_ADDRESS, &value) != 0 ||
        value != 0x11 || memory_seal(first) != AETHER_BUSY ||
        address_space_protect(spaces[0], SHARED_ADDRESS, PAGE_SIZE,
                              AETHER_PROT_READ) != AETHER_OK ||
        memory_seal(first) != AETHER_OK ||
        address_space_protect(spaces[0], SHARED_ADDRESS, PAGE_SIZE,
                              READ_WRITE) != AETHER_DENIED ||
        arch_probe_write8((void *)SHARED_ADDRESS, 0) == 0 ||
        !address_space_activate(NULL))
        return false;
    resource_put(address_space_resource(spaces[0]));
    while (resource_reap(64) != 0) {
    }
    spaces[0] = address_space_create();
    if (spaces[0] == NULL || address_space_asid(spaces[0]) != original_asid ||
        !address_space_activate(spaces[0]) ||
        arch_probe_read8((void *)SHARED_ADDRESS, &value) == 0 ||
        address_space_map(spaces[0], SHARED_ADDRESS, second, 0, PAGE_SIZE,
                          READ_WRITE) != AETHER_OK ||
        arch_probe_read8((void *)SHARED_ADDRESS, &value) != 0 ||
        value != 0x22 || !address_space_activate(NULL))
        return false;
    for (uint32_t index = 0; index < count; ++index)
        resource_put(address_space_resource(spaces[index]));
    resource_put(&first->resource);
    resource_put(&second->resource);
    while (resource_reap(64) != 0) {
    }
    return heap_free(spaces);
}

static bool cow_refresh_aliases(void) {
    const uint64_t addresses[] = {PAGE_SIZE, USER_LIMIT / 4,
                                  USER_LIMIT - UINT64_C(0x200000)};
    struct address_space *aliases[2] = {address_space_create(),
                                        address_space_create()};
    struct memory *memory = memory_create(3 * PAGE_SIZE, READ_WRITE);
    if (aliases[0] == NULL || aliases[1] == NULL || memory == NULL)
        return false;
    for (size_t index = 0; index < ARRAY_SIZE(addresses); ++index) {
        *(uint8_t *)memory_page(memory, index) = (uint8_t)(0x30 + index);
        for (size_t space = 0; space < ARRAY_SIZE(aliases); ++space)
            if (address_space_map(aliases[space], addresses[index], memory,
                                  index * PAGE_SIZE, PAGE_SIZE,
                                  READ_WRITE) != AETHER_OK)
                return false;
    }
    for (size_t space = 0; space < ARRAY_SIZE(aliases); ++space) {
        if (!address_space_activate(aliases[space]))
            return false;
        for (size_t index = 0; index < ARRAY_SIZE(addresses); ++index)
            if (arch_probe_write8((void *)addresses[index],
                                  (uint8_t)(0x30 + index)) != 0)
                return false;
    }
    struct memory *copy = memory_snapshot(memory);
    if (copy == NULL)
        return false;
    for (size_t space = 0; space < ARRAY_SIZE(aliases); ++space) {
        if (!address_space_activate(aliases[space]))
            return false;
        for (size_t index = 0; index < ARRAY_SIZE(addresses); ++index) {
            uint8_t value;
            if (arch_probe_read8((void *)addresses[index], &value) != 0 ||
                value != 0x30 + index ||
                arch_probe_write8((void *)addresses[index], 0xff) == 0)
                return false;
        }
    }
    for (size_t index = 0; index < ARRAY_SIZE(addresses); ++index) {
        uint8_t value = (uint8_t)(0x70 + index);
        if (address_space_write(aliases[0], addresses[index], &value, 1) !=
                AETHER_OK ||
            arch_probe_read8((void *)addresses[index], &value) != 0 ||
            value != 0x70 + index ||
            *(uint8_t *)memory_page_read(copy, index) != 0x30 + index)
            return false;
    }
    if (!address_space_activate(NULL))
        return false;
    for (size_t space = 0; space < ARRAY_SIZE(aliases); ++space)
        resource_put(address_space_resource(aliases[space]));
    resource_put(&memory->resource);
    resource_put(&copy->resource);
    while (resource_reap(64) != 0) {
    }
    return true;
}

static bool free_range_search(void) {
    size_t span = (size_t)arch_pt_span(ARCH_PT_LEVELS - 2);
    uint64_t base = ALIGN_DOWN(USER_LIMIT / 4, span);
    struct address_space *space = address_space_create();
    struct memory *memory = memory_create(2 * span, READ_WRITE);
    if (space == NULL || memory == NULL)
        return false;
    uint64_t address;
    uint64_t hole = base + span - PAGE_SIZE;
    bool success =
        address_space_map(space, base, memory, 0, 2 * span, READ_WRITE) ==
            AETHER_OK &&
        address_space_protect(space, base, span + (size_t)PAGE_SIZE, 0) ==
            AETHER_OK &&
        address_space_replace(space, base + PAGE_SIZE, memory, 0, PAGE_SIZE,
                              READ_WRITE) == AETHER_OK &&
        address_space_map_any(space, base, memory, 0, PAGE_SIZE, READ_WRITE,
                              &address) == AETHER_OK &&
        address == base + 2 * span &&
        address_space_unmap(space, hole, PAGE_SIZE) == AETHER_OK &&
        address_space_map_any(space, base, memory, 0, 2 * PAGE_SIZE, READ_WRITE,
                              &address) == AETHER_OK &&
        address == base + 2 * span + PAGE_SIZE &&
        address_space_map_any(space, hole - PAGE_SIZE, memory, 0, PAGE_SIZE,
                              READ_WRITE, &address) == AETHER_OK &&
        address == hole &&
        address_space_unmap(space, hole, PAGE_SIZE) == AETHER_OK &&
        address_space_replace(space, hole, memory, 0, PAGE_SIZE, READ_WRITE) ==
            AETHER_OK &&
        address_space_map_any(space, base, memory, 0, PAGE_SIZE, READ_WRITE,
                              &address) == AETHER_OK &&
        address == base + 2 * span + 3 * PAGE_SIZE;
    resource_put(address_space_resource(space));
    resource_put(&memory->resource);
    while (resource_reap(64) != 0) {
    }
    return success;
}

bool selftest_resources_prepare(void) {
    if (!asid_isolation() || !cow_refresh_aliases() || !free_range_search())
        return false;
    coordinator = arch_cpu_current();
    shared_space = address_space_create();
    shared_handles = handle_space_create();
    shared_memory = memory_create(cpu_count() * PAGE_SIZE, READ_WRITE);
    original_memory = memory_create(PAGE_SIZE, READ_WRITE);
    replacement_memory = memory_create(PAGE_SIZE, READ_WRITE);
    if (shared_space == NULL || shared_handles == NULL ||
        shared_memory == NULL || original_memory == NULL ||
        replacement_memory == NULL)
        return false;
    *(uint8_t *)memory_page(original_memory, 0) = 0x31;
    *(uint8_t *)memory_page(replacement_memory, 0) = 0x72;
    /* `shared_memory` is written by the per-processor stage, which does it
     * through `arch_probe_write8` -- from the kernel, on the address a program
     * would have used. */
    if (memory_materialise(shared_memory) != AETHER_OK)
        return false;
    return handle_install(shared_handles, &shared_memory->resource,
                          AETHER_RIGHT_ALL, &memory_anchor) == AETHER_OK &&
           address_space_map(shared_space, SHARED_ADDRESS, shared_memory, 0,
                             shared_memory->size, READ_WRITE) == AETHER_OK &&
           address_space_map(shared_space, ALIAS_ADDRESS, shared_memory, 0,
                             shared_memory->size,
                             AETHER_PROT_READ) == AETHER_OK &&
           address_space_map(shared_space, REPLACE_ADDRESS, original_memory, 0,
                             PAGE_SIZE, READ_WRITE) == AETHER_OK;
}

static bool wait_value(atomic_uint *counter, unsigned int minimum) {
    uint64_t started = arch_time_ns();
    while (atomic_load_explicit(counter, memory_order_acquire) < minimum) {
        if (atomic_load_explicit(&phase, memory_order_acquire) == PHASE_ABORT ||
            arch_time_ns() - started > TEST_TIMEOUT) {
            atomic_store_explicit(&phase, PHASE_ABORT, memory_order_release);
            return false;
        }
        arch_relax();
    }
    return atomic_load_explicit(&phase, memory_order_acquire) != PHASE_ABORT;
}

static bool handle_stress(void) {
    for (unsigned int iteration = 0; iteration < 500; ++iteration) {
        size_t size = (size_t)1 << (iteration % 14);
        uint8_t *allocation = heap_alloc(size);
        if (allocation == NULL)
            return false;
        bool zeroed = allocation[0] == 0 && allocation[size - 1] == 0;
        memset(allocation, 0x5a, size);
        if (!heap_free(allocation) || !zeroed)
            return false;
        aether_handle_t handle;
        if (handle_duplicate(shared_handles, memory_anchor, shared_handles,
                             AETHER_RIGHT_READ, &handle) != AETHER_OK)
            return false;
        struct resource *pin = NULL;
        if (handle_lookup(shared_handles, handle, AETHER_MEMORY,
                          AETHER_RIGHT_WRITE, &pin) != AETHER_DENIED ||
            handle_lookup(shared_handles, handle, AETHER_MEMORY,
                          AETHER_RIGHT_READ, &pin) != AETHER_OK)
            return false;
        bool same = pin == &shared_memory->resource;
        resource_put(pin);
        if (!same || handle_close(shared_handles, handle) != AETHER_OK ||
            handle_close(shared_handles, handle) != AETHER_BAD_HANDLE)
            return false;
    }
    return true;
}

static bool table_retirement_cpu(void) {
    struct memory *memory = memory_create(2 * PAGE_SIZE, READ_WRITE);
    if (memory == NULL || memory_materialise(memory) != AETHER_OK)
        return false;
    uint64_t span = arch_pt_span(ARCH_PT_LEVELS - 2);
    uint64_t address = ALIGN_DOWN(USER_LIMIT / 8, span) +
                       (arch_cpu_current()->index * 4 + 1) * span - PAGE_SIZE;
    atomic_fetch_add_explicit(&retirement_ready, 1, memory_order_release);
    bool success = wait_value(&retirement_ready, (unsigned int)cpu_count());
    for (unsigned int round = 0; success && round < 64; ++round) {
        uint8_t value;
        struct page_mapping mapping;
        success =
            address_space_map(shared_space, address, memory, 0, 2 * PAGE_SIZE,
                              READ_WRITE) == AETHER_OK &&
            arch_probe_write8((void *)address, 0x5a) == 0 &&
            arch_probe_write8((void *)(address + PAGE_SIZE), 0xa5) == 0 &&
            address_space_unmap(shared_space, address, 2 * PAGE_SIZE) ==
                AETHER_OK &&
            arch_probe_read8((void *)address, &value) != 0 &&
            arch_probe_read8((void *)(address + PAGE_SIZE), &value) != 0 &&
            address_space_lookup_page(shared_space, SHARED_ADDRESS, &mapping) ==
                AETHER_OK;
        if (success)
            resource_put(&mapping.memory->resource);
    }
    resource_put(&memory->resource);
    if (!success)
        atomic_store_explicit(&phase, PHASE_ABORT, memory_order_release);
    return success;
}

bool selftest_resources_cpu(void) {
    if (!handle_stress() || !address_space_activate(shared_space)) {
        atomic_store_explicit(&phase, PHASE_ABORT, memory_order_release);
        return false;
    }
    struct cpu *cpu = arch_cpu_current();
    uint64_t offset = cpu->index * PAGE_SIZE;
    uint8_t value = 0;
    uint8_t signature = (uint8_t)(cpu->index + 1);
    bool success =
        arch_probe_write8((void *)(SHARED_ADDRESS + offset), signature) == 0 &&
        arch_probe_read8((void *)(ALIAS_ADDRESS + offset), &value) == 0 &&
        value == signature &&
        arch_probe_write8((void *)(ALIAS_ADDRESS + offset), 0) != 0 &&
        arch_probe_read8((void *)REPLACE_ADDRESS, &value) == 0 && value == 0x31;
    if (!success) {
        atomic_store_explicit(&phase, PHASE_ABORT, memory_order_release);
        (void)address_space_activate(NULL);
        return false;
    }
    atomic_fetch_add_explicit(&ready, 1, memory_order_release);
    if (cpu == coordinator) {
        if (!wait_value(&ready, (unsigned int)cpu_count()) ||
            address_space_protect(shared_space, REPLACE_ADDRESS, PAGE_SIZE,
                                  0) != AETHER_OK) {
            atomic_store_explicit(&phase, PHASE_ABORT, memory_order_release);
        } else {
            atomic_store_explicit(&phase, 1, memory_order_release);
        }
    }
    if (!wait_value(&phase, 1)) {
        (void)address_space_activate(NULL);
        return false;
    }
    success = arch_probe_read8((void *)REPLACE_ADDRESS, &value) != 0;
    atomic_fetch_add_explicit(&invalidated, 1, memory_order_release);
    if (cpu == coordinator) {
        if (!wait_value(&invalidated, (unsigned int)cpu_count()) ||
            address_space_remap(shared_space, REPLACE_ADDRESS,
                                replacement_memory, 0, PAGE_SIZE,
                                READ_WRITE) != AETHER_OK) {
            atomic_store_explicit(&phase, PHASE_ABORT, memory_order_release);
        } else {
            atomic_store_explicit(&phase, 2, memory_order_release);
        }
    }
    if (!wait_value(&phase, 2)) {
        (void)address_space_activate(NULL);
        return false;
    }
    success &=
        arch_probe_read8((void *)REPLACE_ADDRESS, &value) == 0 && value == 0x72;
    success &= table_retirement_cpu();
    success &= address_space_activate(NULL);
    success &= arch_probe_read8((void *)REPLACE_ADDRESS, &value) != 0;
    return success;
}

void selftest_resources_release(void) {
    if (shared_handles != NULL)
        resource_put(handle_space_resource(shared_handles));
    if (shared_space != NULL)
        resource_put(address_space_resource(shared_space));
    if (shared_memory != NULL)
        resource_put(&shared_memory->resource);
    if (original_memory != NULL)
        resource_put(&original_memory->resource);
    if (replacement_memory != NULL)
        resource_put(&replacement_memory->resource);
}

#endif
