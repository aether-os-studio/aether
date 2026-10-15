#ifndef USER_TEST_PROTOCOL_H
#define USER_TEST_PROTOCOL_H

#include <stdint.h>
#include <stdatomic.h>

#define TEST_TEXT 0x10000
#define TEST_DATA 0x100000
#define TEST_SHARED 0x200000
#define TEST_STACK 0x400000
#define TEST_STACK_SIZE 0x4000
#define TEST_WORKERS 4

struct user_test_results {
    atomic_uint done;
    atomic_uint errors;
    atomic_uint first_failure;
    atomic_uint stage;
    atomic_uint stop;
    atomic_uint redirected;
    atomic_uint ipc_done;
    atomic_uint forbidden;
    atomic_uint_fast64_t counters[TEST_WORKERS];
    uint32_t cpus;
    uint64_t text_handle;
    uint64_t text_size;
    uint64_t shared_handle;
};

#endif
