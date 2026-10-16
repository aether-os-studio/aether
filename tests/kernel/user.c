#include "aether_test.h"
#include <kernel/wait.h>

#if CONFIG_SELFTEST
#include <kernel/thread.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/page.h>
#include "../user/protocol.h"

static struct thread *controller;
static struct address_space *space;
static struct handle_space *handles;
static struct memory *shared;
static uint64_t started;
static atomic_bool active;
static size_t baseline;
static atomic_bool cleaning;
static uint64_t cleanup_started;

static void require_at(bool condition, unsigned int line) {
    if (!condition) {
        (void)ktest_check_at(false, "user setup", __FILE__, line);
        ktest_abort();
    }
}

#define require(condition) require_at((condition), __LINE__)

static void map_memory(uint64_t address, size_t length, uint32_t protections) {
    struct memory *memory = memory_create(length, protections);
    require(memory != NULL);
    require(address_space_map(space, address, memory, 0, memory->size,
                              protections) == AETHER_OK);
    resource_put(&memory->resource);
}

static void snapshots(const struct aether_thread_options *options,
                      aether_handle_t self) {
    struct aether_registers registers;
    require(thread_snapshot_begin(controller, &registers) == AETHER_OK);
    require(thread_unblock(controller) == AETHER_BUSY);
    require(thread_set_registers(controller, &registers) == AETHER_BUSY);
    struct aether_registers duplicate;
    require(thread_snapshot_begin(controller, &duplicate) == AETHER_BUSY);
    struct program_snapshot snapshot = {0};
    require(program_snapshot_begin(controller, &snapshot) == AETHER_OK);
    struct address_space *other_space = address_space_create();
    struct handle_space *other_handles = handle_space_create();
    require(other_space != NULL && other_handles != NULL);
    int error;
    for (unsigned int combination = 0; combination < 3; ++combination) {
        struct address_space *selected_space =
            combination == 0 ? other_space : space;
        struct handle_space *selected_handles =
            combination == 1 ? other_handles : handles;
        require(thread_create(selected_space, selected_handles, options,
                              &error) == NULL &&
                error == AETHER_BUSY);
    }
    program_snapshot_end(&snapshot);
    require(thread_snapshot_end(controller) == AETHER_OK);
    for (unsigned int combination = 0; combination < 3; ++combination) {
        struct address_space *selected_space =
            combination == 0 ? other_space : space;
        struct handle_space *selected_handles =
            combination == 1 ? other_handles : handles;
        struct thread *sibling =
            thread_create(selected_space, selected_handles, options, &error);
        require(sibling != NULL);
        struct thread *cloned = thread_clone(controller, &error);
        if (combination == 2) {
            require(cloned != NULL && error == AETHER_OK);
            thread_stop(cloned, AETHER_EXIT_NORMAL, 0);
            resource_put(&cloned->resource);
        } else {
            require(cloned == NULL && error == AETHER_BUSY);
        }
        thread_stop(sibling, AETHER_EXIT_NORMAL, 0);
        resource_put(&sibling->resource);
    }
    resource_put(address_space_resource(other_space));
    resource_put(handle_space_resource(other_handles));
    aether_handle_t source_space;
    require(handle_install(handles, address_space_resource(space),
                           AETHER_RIGHT_ALL, &source_space) == AETHER_OK);
    struct thread *copy = thread_clone(controller, &error);
    require(copy != NULL && error == AETHER_OK);
    require(copy->identifier != controller->identifier);
    require(thread_get_registers(copy, &duplicate) == AETHER_OK);
    require(memcmp(&registers, &duplicate, sizeof(registers)) == 0);
    struct handle_space *copied_handles = thread_handle_space(copy);
    struct address_space *copied_space = thread_address_space(copy);
    require(copied_handles != handles && copied_space != space);
    struct resource *resource;
    require(handle_lookup(copied_handles, self, AETHER_THREAD, 0, &resource) ==
            AETHER_OK);
    require(resource == &copy->resource);
    resource_put(resource);
    require(handle_lookup(copied_handles, source_space, AETHER_ADDRESS_SPACE, 0,
                          &resource) == AETHER_OK);
    require(resource == address_space_resource(copied_space));
    resource_put(resource);
    uint32_t changed = UINT32_MAX;
    uint32_t original;
    require(address_space_write(copied_space, TEST_SHARED, &changed,
                                sizeof(changed)) == AETHER_OK);
    require(address_space_read(space, &original, TEST_SHARED,
                               sizeof(original)) == AETHER_OK);
    require(original != changed);
    require(thread_snapshot_begin(copy, &duplicate) == AETHER_OK);
    require(program_snapshot_begin(copy, &snapshot) == AETHER_OK);
    thread_stop(copy, AETHER_EXIT_NORMAL, 0);
    require(thread_snapshot_end(copy) == AETHER_CLOSED);
    require(thread_create(copied_space, copied_handles, options, &error) ==
                NULL &&
            error == AETHER_BUSY);
    program_snapshot_end(&snapshot);
    resource_put(&copy->resource);
    require(handle_close(handles, source_space) == AETHER_OK);
}

void selftest_user_start(void) {
    baseline = page_available();
    extern const unsigned char user_text_start[], user_text_end[];
    space = address_space_create();
    handles = handle_space_create();
    require(space != NULL && handles != NULL);
    size_t text_size = (size_t)(user_text_end - user_text_start);
    struct memory *text =
        memory_create(text_size, AETHER_PROT_READ | AETHER_PROT_EXECUTE);
    require(text != NULL);
    for (size_t offset = 0; offset < text_size; offset += PAGE_SIZE)
        memcpy(memory_page(text, offset / PAGE_SIZE), user_text_start + offset,
               MIN(PAGE_SIZE, text_size - offset));
    require(address_space_map(space, TEST_TEXT, text, 0, text->size,
                              AETHER_PROT_READ | AETHER_PROT_EXECUTE) ==
            AETHER_OK);
    map_memory(TEST_DATA, TEST_DATA_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    shared = memory_create(PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    require(shared != NULL);
    require(address_space_map(space, TEST_SHARED, shared, 0, PAGE_SIZE,
                              AETHER_PROT_READ | AETHER_PROT_WRITE) ==
            AETHER_OK);
    struct user_test_results *results = memory_page(shared, 0);
    results->cpus = (uint32_t)cpu_count();
    require(handle_install(handles, &text->resource, AETHER_RIGHT_ALL,
                           &results->text_handle) == AETHER_OK);
    results->text_size = text->size;
    resource_put(&text->resource);
    require(handle_install(handles, &shared->resource, AETHER_RIGHT_ALL,
                           &results->shared_handle) == AETHER_OK);
    for (size_t index = 0; index <= TEST_WORKERS; ++index)
        map_memory(TEST_STACK + (index + 1) * 0x10000 - TEST_STACK_SIZE,
                   TEST_STACK_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    struct aether_thread_options options = {
        .entry = TEST_TEXT,
        .stack =
            arch_test_entry_stack(TEST_STACK + (TEST_WORKERS + 1) * 0x10000),
        .cpu = 0};
    int error;
    controller = thread_create(space, handles, &options, &error);
    require(controller != NULL);
    aether_handle_t handle;
    require(handle_install(handles, &controller->resource, AETHER_RIGHT_ALL,
                           &handle) == AETHER_OK);
    snapshots(&options, handle);
    started = arch_time_ns();
    atomic_store_explicit(&active, true, memory_order_release);
    require(thread_unblock(controller) == AETHER_OK);
}

enum ktest_status selftest_user_poll(void) {
    if (!atomic_load_explicit(&active, memory_order_acquire))
        return KTEST_PENDING;
    bool reclaiming = atomic_load_explicit(&cleaning, memory_order_acquire);
    if (reclaiming)
        wait_cache_release();
    if (arch_cpu_current()->index != 0)
        return KTEST_PENDING;
    if (reclaiming) {
        if (page_available() == baseline) {
            return KTEST_PASS;
        }
        if (arch_time_ns() - cleanup_started > UINT64_C(1000000000)) {
            log_printf(LOG_ERROR,
                       "KTEST FAIL: retained pages: before=%zu after=%zu",
                       baseline, page_available());
            return KTEST_FAIL;
        }
        return KTEST_PENDING;
    }
    struct user_test_results *results = memory_page(shared, 0);
    struct aether_thread_info info;
    (void)thread_get_info(controller, &info);
    if (info.state != AETHER_THREAD_DEAD &&
        arch_time_ns() - started < UINT64_C(10000000000))
        return KTEST_PENDING;
    bool passed =
        info.state == AETHER_THREAD_DEAD &&
        info.exit_reason == AETHER_EXIT_NORMAL &&
        atomic_load_explicit(&results->done, memory_order_acquire) == 1 &&
        atomic_load_explicit(&results->errors, memory_order_relaxed) == 0;
    if (!passed) {
        log_printf(LOG_ERROR,
                   "KTEST FAIL: userspace line=%u stage=%u errors=%u state=%u "
                   "far=%llx "
                   "esr=%llx",
                   atomic_load(&results->first_failure),
                   atomic_load(&results->stage), atomic_load(&results->errors),
                   info.state, (unsigned long long)info.fault_address,
                   (unsigned long long)info.syndrome);
        return KTEST_FAIL;
    }
    resource_put(&controller->resource);
    resource_put(address_space_resource(space));
    resource_put(handle_space_resource(handles));
    resource_put(&shared->resource);
    while (resource_reap(64) != 0) {
    }
    cleanup_started = arch_time_ns();
    atomic_store_explicit(&cleaning, true, memory_order_release);
    return KTEST_PENDING;
}
#endif
