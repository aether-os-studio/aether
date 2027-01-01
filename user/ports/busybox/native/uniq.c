#include "command.h"

static int emit(const struct bytes *line, uint64_t count, bool counts,
                unsigned filter) {
    if (!count || (filter == 'd' && count == 1) ||
        (filter == 'u' && count != 1))
        return AETHER_OK;
    int status =
        counts ? print("%7llu ", (unsigned long long)count) : AETHER_OK;
    return status ? status
                  : aether_output_write(&output, line->data, line->size);
}

int command(int argc, const char *const *argv) {
    bool counts = false;
    unsigned filter = 0;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        const char *option = argv[i++] + 1;
        if (uequal(option, "-"))
            break;
        for (; *option; ++option) {
            if (*option == 'c')
                counts = true;
            else if (*option == 'd' || *option == 'u')
                filter = (unsigned char)*option;
            else
                return error("usage: uniq [-cdu] [FILE]", AETHER_INVALID);
        }
    }
    if (argc - i > 1)
        return error("usage: uniq [-cdu] [FILE]", AETHER_INVALID);
    const char *path = i < argc ? argv[i] : "-";
    struct reader reader = {0};
    int status = input_open(&reader.input, path);
    if (status)
        return error(path, status);
    struct bytes prev = {0}, current = {0};
    uint64_t count = 0;
    int64_t n = 0;
    while (!status && (n = next_line(&reader, &current)) > 0) {
        size_t first =
            prev.size ? prev.size - (prev.data[prev.size - 1] == '\n') : 0;
        size_t second = current.size - (current.data[current.size - 1] == '\n');
        if (count && first == second &&
            !memcmp(prev.data, current.data, first)) {
            if (count == UINT64_MAX)
                status = AETHER_LIMIT;
            else
                ++count;
            continue;
        }
        status = emit(&prev, count, counts, filter);
        struct bytes swap = prev;
        prev = current;
        current = swap;
        count = 1;
    }
    if (!status)
        status = n < 0 ? (int)n : emit(&prev, count, counts, filter);
    ufree(prev.data);
    ufree(current.data);
    reader_close(&reader);
    return status ? error(path, status) : 0;
}
