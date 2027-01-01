#include "link.h"
#include <aether/exec.h>
#include <aether/process.h>
#include <aether/string.h>

extern uint64_t aether_native_stack_alignment(void);

/* argc, argv/envp terminators, bootstrap, ELF metadata, executable path, stack
 * extent and AT_NULL. */
static size_t table_words(const struct aether_spawn_options *options) {
    return 3 + (options->stack_size ? 7 : 5) * 2;
}

int aether_stack_required(const char *path,
                          const struct aether_spawn_options *options,
                          size_t *bytes) {
    if (!path || !options || !bytes ||
        (options->argument_count && !options->argv) ||
        (options->environment_count && !options->envp))
        return AETHER_INVALID;
    uint32_t argc = options->argument_count ? options->argument_count : 1;
    uint64_t words =
        table_words(options) + (uint64_t)argc + options->environment_count;
    if (words > SIZE_MAX / sizeof(uintptr_t))
        return AETHER_LIMIT;
    size_t size = (size_t)words * sizeof(uintptr_t);
    size_t path_length = strlen(path);
    if (path_length >= SIZE_MAX - size)
        return AETHER_LIMIT;
    size += path_length + 1;
    for (unsigned group = 0; group < 2; ++group) {
        uint32_t count = group ? options->environment_count : argc;
        const char *const *list = group                     ? options->envp
                                  : options->argument_count ? options->argv
                                                            : &path;
        for (uint32_t i = 0; i < count; ++i) {
            if (!list[i])
                return AETHER_INVALID;
            size_t length = strlen(list[i]);
            if (length >= SIZE_MAX - size)
                return AETHER_LIMIT;
            size += length + 1;
        }
    }
    size_t mask = (size_t)aether_native_stack_alignment() - 1;
    if (size > SIZE_MAX - mask)
        return AETHER_LIMIT;
    *bytes = (size + mask) & ~mask;
    return AETHER_OK;
}

/* Place pointers directly in the target-sized startup table. There is no
 * temporary pointer vector on the parent's stack. */
int initial_stack_with_link_map(void *buffer, size_t capacity, uint64_t top,
                                const char *path,
                                const struct aether_spawn_options *options,
                                uint64_t bootstrap, uintptr_t modules,
                                uintptr_t link_map,
                                struct aether_stack_layout *layout) {
    size_t required;
    int result = aether_stack_required(path, options, &required);
    if (result)
        return result;
    size_t mask = (size_t)aether_native_stack_alignment() - 1;
    if (!buffer || !layout || ((uintptr_t)buffer & (sizeof(uintptr_t) - 1)) ||
        (top & mask) || (capacity & mask) || top > UINTPTR_MAX ||
        options->stack_size > top ||
        (options->stack_size && options->stack_size < capacity))
        return AETHER_INVALID;
    if (top < capacity || required > capacity)
        return AETHER_LIMIT;
    uint32_t argc = options->argument_count ? options->argument_count : 1;
    uint32_t envc = options->environment_count;
    *layout = (struct aether_stack_layout){.pointer = top - required,
                                           .argument_count = argc,
                                           .environment_count = envc};
    uintptr_t *table = (void *)((uint8_t *)buffer + (capacity - required));
    size_t cursor = (table_words(options) + argc + envc) * sizeof(*table);
    size_t at = 0;
    table[at++] = argc;
    for (unsigned group = 0; group < 2; ++group) {
        uint64_t address = layout->pointer + at * sizeof(*table);
        if (group)
            layout->envp = address;
        else
            layout->argv = address;
        uint32_t count = group ? envc : argc;
        const char *const *list = group                     ? options->envp
                                  : options->argument_count ? options->argv
                                                            : &path;
        for (uint32_t i = 0; i < count; ++i) {
            const char *value = list[i];
            size_t length = strnlen(value, required - cursor);
            if (length == required - cursor)
                return AETHER_LIMIT;
            table[at++] = (uintptr_t)layout->pointer + cursor;
            memcpy((uint8_t *)table + cursor, value, length + 1);
            cursor += length + 1;
        }
        table[at++] = 0;
    }
    layout->auxv = layout->pointer + at * sizeof(*table);
    table[at++] = AETHER_AT_BOOTSTRAP;
    table[at++] = (uintptr_t)bootstrap;
    table[at++] = AETHER_AT_MODULES;
    table[at++] = modules;
    table[at++] = AETHER_AT_LINK_MAP;
    table[at++] = link_map;
    table[at++] = AETHER_AT_EXEC_PATH;
    table[at++] = (uintptr_t)layout->pointer + cursor;
    memcpy((uint8_t *)table + cursor, path, strlen(path) + 1);
    if (options->stack_size) {
        table[at++] = AETHER_AT_STACK_BASE;
        table[at++] = (uintptr_t)(top - options->stack_size);
        table[at++] = AETHER_AT_STACK_SIZE;
        table[at++] = (uintptr_t)options->stack_size;
    }
    table[at++] = 0;
    table[at] = 0;
    return AETHER_OK;
}

int aether_initial_stack(void *buffer, size_t capacity, uint64_t top,
                         const char *path,
                         const struct aether_spawn_options *options,
                         uint64_t bootstrap, uintptr_t modules,
                         struct aether_stack_layout *layout) {
    return initial_stack_with_link_map(buffer, capacity, top, path, options,
                                       bootstrap, modules, 0, layout);
}
