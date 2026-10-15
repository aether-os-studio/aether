#include <aether/archive.h>

#define NEWC_HEADER 110U

static int hex_field(const uint8_t *text, uint32_t *value) {
    *value = 0;
    for (size_t index = 0; index < 8; ++index) {
        unsigned int digit = text[index];
        if (digit >= '0' && digit <= '9')
            digit -= '0';
        else if (digit >= 'a' && digit <= 'f')
            digit = digit - 'a' + 10;
        else if (digit >= 'A' && digit <= 'F')
            digit = digit - 'A' + 10;
        else
            return AETHER_INVALID;
        *value = (*value << 4) | digit;
    }
    return AETHER_OK;
}

static int same_name(const char *first, const char *second) {
    while (*first != 0 && *first == *second) {
        ++first;
        ++second;
    }
    return *first == *second;
}

int aether_archive_next(const struct aether_archive *archive, size_t *cursor,
                        struct aether_archive_entry *entry) {
    if (*cursor > archive->size || archive->size - *cursor < NEWC_HEADER)
        return AETHER_INVALID;
    const uint8_t *header = archive->data + *cursor;
    if (header[0] != '0' || header[1] != '7' || header[2] != '0' ||
        header[3] != '7' || header[4] != '0' ||
        (header[5] != '1' && header[5] != '2'))
        return AETHER_NOT_SUPPORTED;
    uint32_t fields[13];
    for (size_t index = 0; index < 13; ++index) {
        if (hex_field(header + 6 + index * 8, &fields[index]) != AETHER_OK)
            return AETHER_INVALID;
    }
    size_t name_size = fields[11];
    size_t data_size = fields[6];
    size_t name_offset = *cursor + NEWC_HEADER;
    if (name_size == 0 || name_size > archive->size - name_offset)
        return AETHER_INVALID;
    const char *name = (const void *)(archive->data + name_offset);
    for (size_t index = 0; index < name_size; ++index) {
        if ((name[index] == 0) != (index == name_size - 1))
            return AETHER_INVALID;
    }
    size_t data_offset = name_offset + name_size;
    size_t padding = (4 - (data_offset & 3)) & 3;
    if (padding > archive->size - data_offset)
        return AETHER_INVALID;
    data_offset += padding;
    if (data_size > archive->size - data_offset)
        return AETHER_INVALID;
    const uint8_t *data = archive->data + data_offset;
    if (header[5] == '2') {
        uint32_t checksum = 0;
        for (size_t index = 0; index < data_size; ++index)
            checksum += data[index];
        if (checksum != fields[12])
            return AETHER_INVALID;
    } else if (fields[12] != 0) {
        return AETHER_INVALID;
    }
    size_t next = data_offset + data_size;
    padding = (4 - (next & 3)) & 3;
    if (padding > archive->size - next)
        return AETHER_INVALID;
    *cursor = next + padding;
    if (same_name(name, "TRAILER!!!"))
        return data_size == 0 ? AETHER_NOT_FOUND : AETHER_INVALID;
    while (name[0] == '.' && name[1] == '/')
        name += 2;
    *entry = (struct aether_archive_entry){
        .name = name,
        .data = data,
        .size = data_size,
        .mode = fields[1],
        .uid = fields[2],
        .gid = fields[3],
        .links = fields[4],
        .modified = fields[5],
        .identifier = (uint64_t)(header - archive->data) + 2};
    return AETHER_OK;
}

int aether_archive_open(struct aether_archive *archive, const void *data,
                        size_t size) {
    if (data == NULL)
        return AETHER_INVALID;
    struct aether_archive candidate = {data, size};
    struct aether_archive_entry entry;
    size_t cursor = 0;
    int result;
    do {
        result = aether_archive_next(&candidate, &cursor, &entry);
    } while (result == AETHER_OK);
    if (result != AETHER_NOT_FOUND)
        return result;
    for (size_t index = cursor; index < size; ++index) {
        if (candidate.data[index] != 0)
            return AETHER_NOT_SUPPORTED;
    }
    *archive = candidate;
    return AETHER_OK;
}

int aether_archive_find(const struct aether_archive *archive, const char *name,
                        struct aether_archive_entry *entry) {
    while (*name == '/')
        ++name;
    size_t cursor = 0;
    int result;
    while ((result = aether_archive_next(archive, &cursor, entry)) ==
           AETHER_OK) {
        const char *candidate = entry->name;
        while (candidate[0] == '.' && candidate[1] == '/')
            candidate += 2;
        if (same_name(candidate, name))
            return AETHER_OK;
    }
    return result;
}
