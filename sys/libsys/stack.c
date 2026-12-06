#include <aether/exec.h>
#include <aether/process.h>
#include <aether/image.h>
#include <aether/info.h>
#include <aether/syscall.h>
#include <aether/string.h>

extern uint64_t aether_native_hwcap(void);
extern uint64_t aether_native_stack_alignment(void);

static int push_string(uint8_t *buffer, size_t *cursor, const char *string,
                       uint64_t base, uint64_t *address, size_t *total) {
    if (string == NULL)
        return AETHER_INVALID;
    size_t length = 0;
    while (length < AETHER_EXEC_MAX_BYTES - *total && string[length] != 0)
        ++length;
    if (length == AETHER_EXEC_MAX_BYTES - *total || length + 1 > *cursor)
        return AETHER_LIMIT;
    ++length;
    *cursor -= length;
    *total += length;
    memcpy(buffer + *cursor, string, length);
    *address = base + *cursor;
    return AETHER_OK;
}

int aether_initial_stack(void *buffer, size_t capacity, uint64_t top,
                         const char *path,
                         const struct aether_spawn_options *options,
                         const struct aether_image *image,
                         const struct aether_kernel_info *info,
                         uint64_t bootstrap, uint64_t interpreter_base,
                         struct aether_stack_layout *layout) {
    if (buffer == NULL || path == NULL || options == NULL || image == NULL ||
        info == NULL || layout == NULL || options->abi > AETHER_EXEC_SYSV ||
        ((uintptr_t)buffer & (sizeof(uintptr_t) - 1)) != 0 ||
        (options->argument_count != 0 && options->argv == NULL) ||
        (options->environment_count != 0 && options->envp == NULL) ||
        (top & (aether_native_stack_alignment() - 1)) != 0 ||
        (capacity & (aether_native_stack_alignment() - 1)) != 0)
        return AETHER_INVALID;
    uint32_t argc = options->argument_count != 0 ? options->argument_count : 1;
    uint32_t envc = options->environment_count;
    if (options->stack_size > top ||
        (options->stack_size != 0 && options->stack_size < capacity))
        return AETHER_INVALID;
    if (argc > AETHER_EXEC_MAX_VECTORS ||
        envc > AETHER_EXEC_MAX_VECTORS - argc || top < capacity)
        return AETHER_LIMIT;
    uint64_t addresses[AETHER_EXEC_MAX_VECTORS];
    size_t cursor = capacity;
    size_t total = 0;
    uint64_t base = top - capacity;
    uint64_t executable;
    int result = push_string(buffer, &cursor, path, base, &executable, &total);
    /* Push in reverse so the strings occupy increasing addresses in argv,
     * followed immediately by the environment strings. */
    for (uint32_t count = argc + envc; result == AETHER_OK && count != 0;) {
        uint32_t index = --count;
        const char *string =
            index < argc
                ? (options->argument_count != 0 ? options->argv[index] : path)
                : options->envp[index - argc];
        result = push_string(buffer, &cursor, string, base, &addresses[index],
                             &total);
    }
    if (result != AETHER_OK)
        return result;
    uint64_t random = 0;
    if (options->abi == AETHER_EXEC_SYSV) {
        const size_t length = 16;
        if (cursor < length)
            return AETHER_LIMIT;
        cursor -= length;
        int64_t received = aether_get_kernel_info(
            AETHER_INFO_RANDOM, 0, (uint8_t *)buffer + cursor, length);
        if (received != (int64_t)length)
            return received < 0 ? (int)received : AETHER_INVALID;
        random = base + cursor;
    }
    const uint64_t auxiliary[][2] = {
        {3, image->program_headers},
        {4, 56},
        {5, image->header_count},
        {6, info->page_size},
        {7, interpreter_base},
        {9, image->entry},
        {11, options->uid},
        {12, options->euid},
        {13, options->gid},
        {14, options->egid},
        {16, aether_native_hwcap()},
        {23, options->uid != options->euid || options->gid != options->egid},
        {25, random},
        {31, executable},
        {AETHER_AT_BOOTSTRAP, bootstrap},
        {AETHER_AT_STACK_BASE, top - options->stack_size},
        {AETHER_AT_STACK_SIZE, options->stack_size},
        {0, 0}};
    /* The table the program is handed is one of target-sized words, because
     * the startup code of an ilp32 program loads it a word at a time. */
    size_t words =
        1 + argc + 1 + envc + 1 + sizeof(auxiliary) / sizeof(auxiliary[0]) * 2;
    if (words * sizeof(uintptr_t) > cursor)
        return AETHER_LIMIT;
    cursor = (cursor - words * sizeof(uintptr_t)) &
             ~(aether_native_stack_alignment() - 1);
    uintptr_t *table = (void *)((uint8_t *)buffer + cursor);
    size_t index = 0;
    table[index++] = argc;
    layout->argv = base + cursor + index * sizeof(uintptr_t);
    for (uint32_t argument = 0; argument < argc; ++argument)
        table[index++] = (uintptr_t)addresses[argument];
    table[index++] = 0;
    layout->envp = base + cursor + index * sizeof(uintptr_t);
    for (uint32_t environment = 0; environment < envc; ++environment)
        table[index++] = (uintptr_t)addresses[argc + environment];
    table[index++] = 0;
    layout->auxv = base + cursor + index * sizeof(uintptr_t);
    for (size_t entry = 0; entry < sizeof(auxiliary) / sizeof(auxiliary[0]);
         ++entry) {
        if (auxiliary[entry][0] == 25 && random == 0)
            continue;
        /* Callers constructing only a stack image may not know the mapping
         * extent. The process loader always supplies the resolved size. */
        if ((auxiliary[entry][0] == AETHER_AT_STACK_BASE ||
             auxiliary[entry][0] == AETHER_AT_STACK_SIZE) &&
            options->stack_size == 0)
            continue;
        table[index++] = (uintptr_t)auxiliary[entry][0];
        table[index++] = (uintptr_t)auxiliary[entry][1];
    }
    layout->pointer = base + cursor;
    layout->argument_count = argc;
    layout->environment_count = envc;
    return AETHER_OK;
}
