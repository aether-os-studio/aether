#include <aether/image.h>
#include <aether/exec.h>

static uint16_t read16(const uint8_t *data) {
    return (uint16_t)((uint16_t)data[0] | (uint16_t)data[1] << 8);
}

static uint32_t read32(const uint8_t *data) {
    return (uint32_t)data[0] | (uint32_t)data[1] << 8 |
           (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

static uint64_t read64(const uint8_t *data) {
    return read32(data) | (uint64_t)read32(data + 4) << 32;
}

static int range_fits(uint64_t offset, uint64_t length, uint64_t limit) {
    return offset <= limit && length <= limit - offset;
}

int aether_image_segment(const struct aether_image *image, size_t index,
                         struct aether_image_segment *segment) {
    if (image == NULL || segment == NULL)
        return AETHER_INVALID;
    if (index >= image->header_count)
        return AETHER_NOT_FOUND;
    const uint8_t *header = image->data + image->headers + index * 56;
    if (read32(header) != 1 || read64(header + 40) == 0)
        return AETHER_NOT_FOUND;
    uint32_t flags = read32(header + 4);
    *segment = (struct aether_image_segment){
        .address = read64(header + 16) + image->load_bias,
        .offset = read64(header + 8),
        .file_size = read64(header + 32),
        .memory_size = read64(header + 40),
        .protections = ((flags & 4) != 0 ? AETHER_PROT_READ : 0) |
                       ((flags & 2) != 0 ? AETHER_PROT_WRITE : 0) |
                       ((flags & 1) != 0 ? AETHER_PROT_EXECUTE : 0)};
    return AETHER_OK;
}

int aether_image_open(struct aether_image *image, const void *data, size_t size,
                      uint16_t machine, uint64_t page_size,
                      uint64_t user_limit) {
    return aether_image_open_abi(image, data, size, machine, page_size,
                                 user_limit, AETHER_EXEC_NATIVE);
}

int aether_image_open_abi(struct aether_image *image, const void *data,
                          size_t size, uint16_t machine, uint64_t page_size,
                          uint64_t user_limit, uint32_t abi) {
    const uint8_t *bytes = data;
    if (image == NULL || bytes == NULL || size < 64 || page_size == 0 ||
        abi > AETHER_EXEC_SYSV || (page_size & (page_size - 1)) != 0)
        return AETHER_INVALID;
    if (bytes[0] != 0x7f || bytes[1] != 'E' || bytes[2] != 'L' ||
        bytes[3] != 'F' || bytes[4] != 2 || bytes[5] != 1 || bytes[6] != 1 ||
        (read16(bytes + 16) != 2 &&
         (abi != AETHER_EXEC_SYSV || read16(bytes + 16) != 3)) ||
        read16(bytes + 18) != machine || read32(bytes + 20) != 1)
        return AETHER_NOT_SUPPORTED;
    struct aether_image candidate = {.data = bytes,
                                     .size = size,
                                     .entry = read64(bytes + 24),
                                     .headers = read64(bytes + 32),
                                     .header_count = read16(bytes + 56),
                                     .type = read16(bytes + 16),
                                     .start = UINT64_MAX,
                                     .alignment = page_size};
    if (read16(bytes + 52) != 64 || read16(bytes + 54) != 56 ||
        candidate.header_count == 0 || candidate.header_count > 128 ||
        !range_fits(candidate.headers, (uint64_t)candidate.header_count * 56,
                    size))
        return AETHER_INVALID;
    int executable_entry = 0;
    const uint8_t *tls = NULL;
    const uint8_t *phdr = NULL;
    const uint8_t *dynamic = NULL;
    for (size_t index = 0; index < candidate.header_count; ++index) {
        const uint8_t *header = bytes + candidate.headers + index * 56;
        uint32_t type = read32(header);
        uint32_t flags = read32(header + 4);
        if ((type == 2 || type == 3 || type == 7) && abi == AETHER_EXEC_NATIVE)
            return AETHER_NOT_SUPPORTED;
        if (type == 3) {
            uint64_t offset = read64(header + 8);
            uint64_t length = read64(header + 32);
            if (candidate.interpreter != NULL || length < 2 ||
                length > AETHER_EXEC_MAX_BYTES ||
                !range_fits(offset, length, size) || bytes[offset] != '/' ||
                bytes[offset + length - 1] != 0)
                return AETHER_INVALID;
            for (uint64_t character = 0; character + 1 < length; ++character) {
                if (bytes[offset + character] == 0)
                    return AETHER_INVALID;
            }
            candidate.interpreter = (const char *)bytes + offset;
        }
        if (type == 2) {
            if (dynamic != NULL || read64(header + 32) == 0 ||
                read64(header + 32) % 16 != 0 ||
                read64(header + 32) > read64(header + 40))
                return AETHER_INVALID;
            dynamic = header;
        }
        if (type == 6) {
            if (phdr != NULL)
                return AETHER_INVALID;
            phdr = header;
        }
        if (type == 7) {
            uint64_t alignment = read64(header + 48);
            if (tls != NULL || read64(header + 32) > read64(header + 40) ||
                read64(header + 40) > user_limit ||
                !range_fits(read64(header + 8), read64(header + 32), size) ||
                (alignment > 1 && ((alignment & (alignment - 1)) != 0 ||
                                   alignment > user_limit)) ||
                (flags & ~6U) != 0 || (flags & 4) == 0)
                return AETHER_INVALID;
            tls = header;
            candidate.tls_offset = read64(header + 8);
            candidate.tls_address = read64(header + 16);
            candidate.tls_file_size = read64(header + 32);
            candidate.tls_memory_size = read64(header + 40);
            candidate.tls_alignment = read64(header + 48);
        }
        if (type == 0x6474e551 && (flags & 1) != 0)
            return AETHER_DENIED;
        if (type != 1)
            continue;
        uint64_t alignment = read64(header + 48);
        uint64_t address = read64(header + 16);
        uint64_t offset = read64(header + 8);
        uint64_t memory_size = read64(header + 40);
        uint64_t file_size = read64(header + 32);
        if (file_size > memory_size || !range_fits(offset, file_size, size))
            return AETHER_INVALID;
        if (memory_size == 0)
            continue;
        if (!range_fits(address, memory_size, user_limit) ||
            (candidate.type == 2 && address < page_size) ||
            (alignment > 1 &&
             (alignment > user_limit || (alignment & (alignment - 1)) != 0 ||
              ((address - offset) & (alignment - 1)) != 0)))
            return AETHER_INVALID;
        if ((flags & ~7U) != 0 || (flags & 4) == 0 || (flags & 3) == 3)
            return AETHER_DENIED;
        uint64_t start = address & ~(page_size - 1);
        uint64_t end =
            (address + memory_size + page_size - 1) & ~(page_size - 1);
        if (end > user_limit || end < address)
            return AETHER_INVALID;
        if (start < candidate.start)
            candidate.start = start;
        if (end > candidate.end)
            candidate.end = end;
        if (alignment > candidate.alignment)
            candidate.alignment = alignment;
        for (size_t previous = 0; previous < index; ++previous) {
            struct aether_image_segment other;
            if (aether_image_segment(&candidate, previous, &other) != AETHER_OK)
                continue;
            uint64_t other_start = other.address & ~(page_size - 1);
            uint64_t other_end =
                (other.address + other.memory_size + page_size - 1) &
                ~(page_size - 1);
            if (start < other_end && other_start < end)
                return AETHER_EXISTS;
        }
        if ((flags & 1) != 0 && candidate.entry >= address &&
            candidate.entry - address < memory_size)
            executable_entry = 1;
        if (candidate.headers >= offset &&
            range_fits(candidate.headers - offset,
                       (uint64_t)candidate.header_count * 56, file_size))
            candidate.program_headers = address + candidate.headers - offset;
    }
    if (!executable_entry)
        return AETHER_INVALID;
    if (abi == AETHER_EXEC_SYSV && candidate.program_headers == 0)
        return AETHER_NOT_SUPPORTED;
    if (phdr != NULL &&
        (read64(phdr + 16) != candidate.program_headers ||
         read64(phdr + 8) != candidate.headers ||
         read64(phdr + 32) != (uint64_t)candidate.header_count * 56 ||
         read64(phdr + 40) < read64(phdr + 32)))
        return AETHER_INVALID;
    const uint8_t *templates[] = {tls, dynamic};
    for (size_t template_index = 0; template_index < 2; ++template_index) {
        const uint8_t *header = templates[template_index];
        if (header == NULL || read64(header + 32) == 0)
            continue;
        int contained = 0;
        for (size_t index = 0; index < candidate.header_count; ++index) {
            struct aether_image_segment segment;
            if (aether_image_segment(&candidate, index, &segment) !=
                    AETHER_OK ||
                read64(header + 8) < segment.offset ||
                read64(header + 16) < segment.address)
                continue;
            uint64_t offset = read64(header + 8) - segment.offset;
            if (offset == read64(header + 16) - segment.address &&
                range_fits(offset, read64(header + 32), segment.file_size) &&
                (header != dynamic ||
                 range_fits(offset, read64(header + 40), segment.memory_size)))
                contained = 1;
        }
        if (!contained)
            return AETHER_INVALID;
    }
    *image = candidate;
    return AETHER_OK;
}

int aether_image_place(struct aether_image *image, uint64_t minimum,
                       uint64_t limit) {
    if (image == NULL || image->start >= image->end || image->alignment == 0 ||
        (image->alignment & (image->alignment - 1)) != 0 ||
        image->load_bias != 0)
        return AETHER_INVALID;
    if (image->type == 2)
        return image->start >= minimum && image->end <= limit ? AETHER_OK
                                                              : AETHER_LIMIT;
    if (image->type != 3 || minimum == 0 || minimum > limit)
        return AETHER_INVALID;
    uint64_t bias = minimum > image->start ? minimum - image->start : 0;
    if (bias > UINT64_MAX - (image->alignment - 1))
        return AETHER_LIMIT;
    bias = (bias + image->alignment - 1) & ~(image->alignment - 1);
    if (!range_fits(bias, image->end, limit))
        return AETHER_LIMIT;
    image->load_bias = bias;
    image->entry += bias;
    image->program_headers += bias;
    image->start += bias;
    image->end += bias;
    image->tls_address += bias;
    return AETHER_OK;
}
