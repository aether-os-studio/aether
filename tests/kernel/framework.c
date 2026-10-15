#include "ktest.h"
#include <arch/platform.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/page.h>
#include <kernel/resource.h>

#define KTEST_TIMEOUT_NS UINT64_C(10000000000)

static atomic_uint phase;
static atomic_uint finished;
static atomic_uint errors;
static size_t current;
static size_t passed;
static size_t baseline;
static uint64_t started;
static atomic_bool asynchronous;

bool ktest_check_at(bool condition, const char *expression, const char *file,
                    unsigned int line) {
    if (!condition &&
        atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed) == 0)
        log_printf(LOG_ERROR, "KTEST FAIL: %s %s:%u CPU=%zu: %s",
                   ktest_cases[current].name, file, line,
                   arch_cpu_current()->index, expression);
    return condition;
}

NORETURN void ktest_abort(void) {
    log_printf(LOG_ERROR, "KTEST FAIL: %s", ktest_cases[current].name);
    log_printf(LOG_ERROR, "KTEST SUMMARY: %zu passed, 1 failed, %zu CPUs",
               passed, cpu_count());
    arch_shutdown();
}

static void complete(bool success) {
    if (!success || atomic_load_explicit(&errors, memory_order_acquire) != 0)
        ktest_abort();
    ++passed;
    log_printf(LOG_INFO, "KTEST PASS: %s", ktest_cases[current].name);
}

static void reap(void) {
    uint64_t start = arch_time_ns();
    while (page_available() != baseline &&
           arch_time_ns() - start < KTEST_TIMEOUT_NS) {
        (void)resource_reap(64);
        arch_relax();
    }
    if (!KTEST_CHECK(page_available() == baseline))
        ktest_abort();
}

static void execute_cpu(const struct ktest_case *test) {
    if (!test->run())
        (void)ktest_check_at(false, "case returned false", __FILE__, __LINE__);
    atomic_fetch_add_explicit(&finished, 1, memory_order_release);
}

void ktest_cpu(void) {
    unsigned int seen = 0;
    while (seen < ktest_case_count) {
        unsigned int next = atomic_load_explicit(&phase, memory_order_acquire);
        if (next == seen) {
            arch_relax();
            continue;
        }
        seen = next;
        const struct ktest_case *test = &ktest_cases[seen - 1];
        if (test->parallel)
            execute_cpu(test);
    }
}

static void advance(void) {
    while (current < ktest_case_count) {
        const struct ktest_case *test = &ktest_cases[current];
        baseline = page_available();
        started = arch_time_ns();
        atomic_store_explicit(&errors, 0, memory_order_relaxed);
        log_printf(LOG_INFO, "KTEST RUN: %s", test->name);
        if (test->prepare != NULL && !test->prepare())
            ktest_abort();
        if (test->start != NULL) {
            if (!KTEST_CHECK(test->poll != NULL &&
                             current + 1 == ktest_case_count))
                ktest_abort();
            atomic_store_explicit(&phase, (unsigned int)current + 1,
                                  memory_order_release);
            /* Publish only after setup; idle polling can run on other CPUs. */
            test->start();
            atomic_store_explicit(&asynchronous, true, memory_order_release);
            return;
        }
        atomic_store_explicit(&finished, 0, memory_order_relaxed);
        atomic_store_explicit(&phase, (unsigned int)current + 1,
                              memory_order_release);
        execute_cpu(test);
        unsigned int expected = test->parallel ? (unsigned int)cpu_count() : 1;
        while (atomic_load_explicit(&finished, memory_order_acquire) !=
               expected) {
            if (arch_time_ns() - started >= KTEST_TIMEOUT_NS)
                ktest_abort();
            arch_relax();
        }
        if (test->release != NULL)
            test->release();
        reap();
        complete(true);
        ++current;
    }
    log_printf(LOG_INFO, "KTEST SUMMARY: %zu passed, 0 failed, %zu CPUs",
               passed, cpu_count());
    arch_shutdown();
}

void ktest_run(void) { advance(); }

void ktest_poll(void) {
    if (!atomic_load_explicit(&asynchronous, memory_order_acquire))
        return;
    const struct ktest_case *test = &ktest_cases[current];
    enum ktest_status status = test->poll();
    if (arch_cpu_current()->index != 0)
        return;
    if (status == KTEST_PENDING) {
        if (arch_time_ns() - started >= KTEST_TIMEOUT_NS)
            ktest_abort();
        return;
    }
    atomic_store_explicit(&asynchronous, false, memory_order_release);
    if (test->release != NULL)
        test->release();
    reap();
    complete(status == KTEST_PASS);
    ++current;
    advance();
}
