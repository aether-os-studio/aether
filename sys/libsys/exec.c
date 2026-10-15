#include <aether/exec.h>
#include <aether/process.h>
#include <aether/string.h>

_Static_assert(sizeof(struct aether_exec_packet) == 32, "execution packet ABI");

static uint32_t read32(const uint8_t *data) {
    return (uint32_t)data[0] | (uint32_t)data[1] << 8 |
           (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

static int append(uint8_t *buffer, size_t capacity, size_t *cursor,
                  const char *string, uint32_t *offset) {
    if (string == NULL)
        return AETHER_INVALID;
    *offset = (uint32_t)*cursor;
    for (;;) {
        if (*cursor == capacity)
            return AETHER_LIMIT;
        uint8_t value = (uint8_t)*string++;
        buffer[(*cursor)++] = value;
        if (value == 0)
            return AETHER_OK;
    }
}

int64_t aether_exec_pack(void *buffer, size_t capacity, const char *path,
                         const struct aether_spawn_options *options) {
    if (buffer == NULL || path == NULL || path[0] == 0 || options == NULL ||
        options->reserved != 0 || options->abi > AETHER_EXEC_SYSV ||
        options->argument_count > AETHER_EXEC_MAX_VECTORS ||
        options->environment_count >
            AETHER_EXEC_MAX_VECTORS - options->argument_count ||
        (options->argument_count != 0 && options->argv == NULL) ||
        (options->environment_count != 0 && options->envp == NULL) ||
        options->stack_size > AETHER_EXEC_MAX_STACK)
        return AETHER_INVALID;
    if (capacity > AETHER_EXEC_MAX_BYTES)
        capacity = AETHER_EXEC_MAX_BYTES;
    size_t count = options->argument_count + options->environment_count;
    size_t cursor =
        sizeof(struct aether_exec_packet) + count * sizeof(uint32_t);
    if (capacity < cursor)
        return AETHER_LIMIT;
    uint8_t *bytes = buffer;
    struct aether_exec_packet header = {
        .version = AETHER_EXEC_VERSION,
        .abi = options->abi,
        .argument_count = options->argument_count,
        .environment_count = options->environment_count,
        .stack_size = options->stack_size};
    int result = append(bytes, capacity, &cursor, path, &header.path_offset);
    for (size_t index = 0; result == AETHER_OK && index < count; ++index) {
        const char *string =
            index < options->argument_count
                ? options->argv[index]
                : options->envp[index - options->argument_count];
        uint32_t offset;
        result = append(bytes, capacity, &cursor, string, &offset);
        if (result == AETHER_OK)
            memcpy(bytes + sizeof(header) + index * sizeof(offset), &offset,
                   sizeof(offset));
    }
    if (result != AETHER_OK)
        return result;
    memcpy(bytes, &header, sizeof(header));
    return (int64_t)cursor;
}

static const char *string_at(const uint8_t *bytes, size_t size, size_t first,
                             uint32_t offset) {
    if (offset < first || offset >= size)
        return NULL;
    for (size_t index = offset; index < size; ++index) {
        if (bytes[index] == 0)
            return (const char *)bytes + offset;
    }
    return NULL;
}

int aether_exec_decode(struct aether_exec_arguments *arguments,
                       const void *data, size_t size) {
    if (arguments == NULL || data == NULL ||
        size < sizeof(struct aether_exec_packet) ||
        size > AETHER_EXEC_MAX_BYTES)
        return AETHER_INVALID;
    const uint8_t *bytes = data;
    if (read32(bytes) != AETHER_EXEC_VERSION ||
        read32(bytes + 4) > AETHER_EXEC_SYSV || read32(bytes + 20) != 0)
        return AETHER_NOT_SUPPORTED;
    *arguments = (struct aether_exec_arguments){
        .abi = read32(bytes + 4),
        .argument_count = read32(bytes + 8),
        .environment_count = read32(bytes + 12),
        .stack_size = read32(bytes + 24) | (uint64_t)read32(bytes + 28) << 32};
    if (arguments->argument_count > AETHER_EXEC_MAX_VECTORS ||
        arguments->environment_count >
            AETHER_EXEC_MAX_VECTORS - arguments->argument_count ||
        arguments->stack_size > AETHER_EXEC_MAX_STACK)
        return AETHER_INVALID;
    size_t count = arguments->argument_count + arguments->environment_count;
    size_t first = sizeof(struct aether_exec_packet) + count * sizeof(uint32_t);
    if (first > size)
        return AETHER_INVALID;
    arguments->path = string_at(bytes, size, first, read32(bytes + 16));
    if (arguments->path == NULL || arguments->path[0] == 0)
        return AETHER_INVALID;
    for (size_t index = 0; index < count; ++index) {
        arguments->strings[index] =
            string_at(bytes, size, first,
                      read32(bytes + sizeof(struct aether_exec_packet) +
                             index * sizeof(uint32_t)));
        if (arguments->strings[index] == NULL)
            return AETHER_INVALID;
    }
    return AETHER_OK;
}
