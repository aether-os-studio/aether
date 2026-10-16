#include <aether/exec.h>
#include <aether/boot.h>
#include <aether/posix.h>
#include <aether/syscall.h>

_Thread_local uint32_t startup_tls = UINT32_C(0x13579bdf);
_Thread_local uint8_t startup_tls_bss[64];

struct program_header {
    uint32_t type, flags;
    uint64_t offset, address, physical, file_size, memory_size, alignment;
};

static int same(const char *left, const char *right) {
    while (*left != 0 && *left == *right) {
        ++left;
        ++right;
    }
    return *left == *right;
}

/* The stack a program is started on is a table of the target's own words, so
 * a 32-bit build reads it a pointer at a time. */
int aether_test_startup(const uintptr_t *stack, uintptr_t finalizer) {
    if (((uintptr_t)stack & 15) != 0 || stack[0] != 3)
        return AETHER_INVALID;
    const char *const *arguments = (const void *)(stack + 1);
    const char *const *environment = arguments + 4;
    if (!same(arguments[0], "custom-name") || !same(arguments[1], "startup") ||
        !same(arguments[2], "last") || arguments[3] != NULL ||
        !same(environment[0], "CHECK=keep") || environment[1] != NULL)
        return AETHER_INVALID;
    const uintptr_t *auxiliary = (const void *)(environment + 2);
    const struct aether_bootstrap *bootstrap = NULL;
    const struct program_header *headers = NULL;
    uint64_t count = 0;
    uint64_t header_size = 0;
    const char *filename = NULL;
    uint64_t interpreter = 0;
    uint64_t entry = 0;
    for (unsigned int index = 0; index < 32; ++index) {
        uintptr_t type = auxiliary[index * 2];
        uintptr_t value = auxiliary[index * 2 + 1];
        if (type == 0)
            break;
        if (type == AETHER_AT_BOOTSTRAP)
            bootstrap = (void *)value;
        if (type == 3)
            headers = (void *)value;
        if (type == 4)
            header_size = value;
        if (type == 5)
            count = value;
        if (type == 7)
            interpreter = value;
        if (type == 9)
            entry = value;
        if (type == 31)
            filename = (void *)value;
    }
    if (bootstrap == NULL || headers == NULL || count == 0 || count > 128 ||
        header_size != sizeof(*headers) || filename == NULL ||
        !same(filename, "/tests/startup.elf") ||
        bootstrap->argument_count != 3 ||
        bootstrap->argv != (uintptr_t)arguments ||
        bootstrap->envp != (uintptr_t)environment ||
        bootstrap->auxv != (uintptr_t)auxiliary || interpreter == 0 ||
        finalizer < interpreter || finalizer - interpreter >= 65536 ||
        entry == 0)
        return AETHER_INVALID;
    uint64_t bias = 0;
    for (size_t index = 0; index < count; ++index) {
        if (headers[index].type == 6)
            bias = (uintptr_t)headers - headers[index].address;
    }
    if (bias == 0)
        return AETHER_INVALID;
    int tls = 0;
    for (size_t index = 0; index < count; ++index) {
        if (headers[index].type == 7) {
            if (headers[index].file_size < 4 ||
                headers[index].memory_size < 68 ||
                *(const uint32_t *)(uintptr_t)(bias + headers[index].address) !=
                    UINT32_C(0x13579bdf))
                return AETHER_INVALID;
            tls = 1;
        }
    }
    if (!tls)
        return AETHER_NOT_FOUND;
    ((void (*)(void))finalizer)();
    struct aether_posix_client client;
    int result = aether_posix_open(&client, bootstrap);
    if (result != AETHER_OK)
        return result;
    aether_posix_close(&client);
    return 42;
}
