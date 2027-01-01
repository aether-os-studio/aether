#include "command.h"

struct line {
    struct line *next;
    struct bytes bytes;
};

static int lines(struct reader *reader, uint64_t count, bool from_start) {
    struct line *head = NULL, **end = &head;
    struct bytes line = {0};
    uint64_t retained = 0;
    int64_t n = 0;
    int status = AETHER_OK;
    while (!status && (n = next_line(reader, &line)) > 0) {
        if (from_start) {
            if (count <= 1)
                status = aether_output_write(&output, line.data, line.size);
            else
                --count;
            continue;
        }
        if (!count)
            continue;
        struct line *item;
        if (retained == count) {
            item = head;
            head = item->next;
            if (!head)
                end = &head;
        } else {
            item = ucalloc(1, sizeof(*item));
            if (!item) {
                status = AETHER_NO_MEMORY;
                break;
            }
            ++retained;
        }
        struct bytes swap = item->bytes;
        *item = (struct line){.bytes = line};
        line = swap;
        *end = item;
        end = &item->next;
    }
    if (!status && n < 0)
        status = (int)n;
    while (head) {
        struct line *item = head;
        head = item->next;
        if (!status)
            status = aether_output_write(&output, item->bytes.data,
                                         item->bytes.size);
        ufree(item->bytes.data);
        ufree(item);
    }
    ufree(line.data);
    return status;
}

static int bytes(struct input *in, uint64_t count, bool from_start) {
    size_t chunk = AETHER_PAGE_SIZE;
    unsigned char *buffer = umalloc(chunk);
    if (!buffer)
        return AETHER_NO_MEMORY;
    struct bytes retained = {0};
    size_t start = 0;
    int status = 0;
    int64_t n = 0;
    while (!status && (n = input_read(in, buffer, chunk)) > 0) {
        size_t size = (size_t)n;
        if (from_start) {
            size_t skip = count < size ? (size_t)count : size;
            count -= skip;
            status = aether_output_write(&output, buffer + skip, size - skip);
        } else if (count) {
            if (size >= count) {
                retained.size = start = 0;
                status = append(&retained, buffer + size - (size_t)count,
                                (size_t)count);
                continue;
            }
            uint64_t room = count - retained.size;
            size_t add = room < size ? (size_t)room : size;
            status = append(&retained, buffer, add);
            size_t replace = size - add;
            if (!status && replace) {
                size_t first = replace < retained.size - start
                                   ? replace
                                   : retained.size - start;
                memcpy(retained.data + start, buffer + add, first);
                memcpy(retained.data, buffer + add + first, replace - first);
                start = (start + replace) % retained.size;
            }
        }
    }
    if (!status && n < 0)
        status = (int)n;
    if (!status && retained.size) {
        status = aether_output_write(&output, retained.data + start,
                                     retained.size - start);
        if (!status)
            status = aether_output_write(&output, retained.data, start);
    }
    ufree(retained.data);
    ufree(buffer);
    return status;
}

int command(int argc, const char *const *argv) {
    uint64_t count = 10;
    bool byte_mode = false, from_start = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        const char *option = argv[i++] + 1;
        if (uequal(option, "-"))
            break;
        if (*option != 'n' && *option != 'c')
            return error("usage: tail [-n COUNT|-c COUNT] [FILE...]",
                         AETHER_INVALID);
        byte_mode = *option++ == 'c';
        if (!*option && i < argc)
            option = argv[i++];
        from_start = *option == '+';
        if (*option == '+' || *option == '-')
            ++option;
        if (!number(option, &count))
            return error(option, AETHER_INVALID);
    }
    int files = argc - i;
    int status = 0;
    do {
        const char *path = i < argc ? argv[i] : "-";
        struct reader reader = {0};
        int result = input_open(&reader.input, path);
        if (!result && files > 1)
            result =
                print("%s==> %s <==\n", i == argc - files ? "" : "\n", path);
        if (!result)
            result = byte_mode ? bytes(&reader.input,
                                       from_start && count ? count - 1 : count,
                                       from_start)
                               : lines(&reader, count, from_start);
        reader_close(&reader);
        if (result)
            status = error(path, result);
    } while (++i < argc);
    return status;
}
