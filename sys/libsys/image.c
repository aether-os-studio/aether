#include <aether/image.h>

/* A 32-bit object holds the same fields as a 64-bit one at other offsets, so
 * every field is read through the layout of the object's own class. */
struct object_layout {
    uint8_t address;
    uint8_t entry, phoff;
    uint8_t ehsize, phentsize, phnum;
    uint8_t flags, offset, vaddr, file_size, memory_size, alignment;
    uint16_t header_size, program_size;
};

static const struct object_layout object_layouts[2] = {
    {.address = 4,
     .entry = 24,
     .phoff = 28,
     .ehsize = 40,
     .phentsize = 42,
     .phnum = 44,
     .flags = 24,
     .offset = 4,
     .vaddr = 8,
     .file_size = 16,
     .memory_size = 20,
     .alignment = 28,
     .header_size = 52,
     .program_size = 32},
    {.address = 8,
     .entry = 24,
     .phoff = 32,
     .ehsize = 52,
     .phentsize = 54,
     .phnum = 56,
     .flags = 4,
     .offset = 8,
     .vaddr = 16,
     .file_size = 32,
     .memory_size = 40,
     .alignment = 48,
     .header_size = 64,
     .program_size = 56},
};

static const struct object_layout *layout_of(uint8_t object_class) {
    if (object_class != 1 && object_class != 2)
        return NULL;
    return &object_layouts[object_class - 1];
}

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

/* A field of the header, or of one of its program headers, is as wide as the
 * object's own addresses are. */
static uint64_t object_field(const uint8_t *header,
                             const struct object_layout *layout,
                             uint8_t offset) {
    return layout->address == 8 ? read64(header + offset)
                                : read32(header + offset);
}

static int range_fits(uint64_t offset, uint64_t length, uint64_t limit) {
    return offset <= limit && length <= limit - offset;
}

int aether_image_segment(const struct aether_image *image, size_t index,
                         struct aether_image_segment *segment) {
    if (image == NULL || segment == NULL)
        return AETHER_INVALID;
    const struct object_layout *layout = layout_of(image->object_class);
    if (layout == NULL || index >= image->header_count)
        return AETHER_NOT_FOUND;
    const uint8_t *header =
        image->data + image->headers + index * layout->program_size;
    if (read32(header) != 1 ||
        object_field(header, layout, layout->memory_size) == 0)
        return AETHER_NOT_FOUND;
    uint32_t flags = read32(header + layout->flags);
    *segment = (struct aether_image_segment){
        .address = object_field(header, layout, layout->vaddr),
        .offset = object_field(header, layout, layout->offset),
        .file_size = object_field(header, layout, layout->file_size),
        .memory_size = object_field(header, layout, layout->memory_size),
        .protections = ((flags & 4) != 0 ? AETHER_PROT_READ : 0) |
                       ((flags & 2) != 0 ? AETHER_PROT_WRITE : 0) |
                       ((flags & 1) != 0 ? AETHER_PROT_EXECUTE : 0)};
    return AETHER_OK;
}

static int validate(struct aether_image *image, const void *data, size_t size,
                    uint16_t machine, uint8_t object_class, uint64_t page_size,
                    uint64_t user_limit, int dynamic, int library) {
    const uint8_t *bytes = data;
    const struct object_layout *layout = layout_of(object_class);
    if (image == NULL || bytes == NULL || layout == NULL ||
        size < layout->header_size || page_size == 0 ||
        (page_size & (page_size - 1)) != 0)
        return AETHER_INVALID;
    if (bytes[0] != 0x7f || bytes[1] != 'E' || bytes[2] != 'L' ||
        bytes[3] != 'F' || bytes[4] != object_class || bytes[5] != 1 ||
        bytes[6] != 1 || read16(bytes + 16) != (dynamic ? 3 : 2) ||
        read16(bytes + 18) != machine || read32(bytes + 20) != 1)
        return AETHER_NOT_SUPPORTED;
    struct aether_image candidate = {
        .data = bytes,
        .size = size,
        .object_class = object_class,
        .entry = object_field(bytes, layout, layout->entry),
        .headers = object_field(bytes, layout, layout->phoff),
        .header_count = read16(bytes + layout->phnum),
        .start = UINT64_MAX};
    if (read16(bytes + layout->ehsize) != layout->header_size ||
        read16(bytes + layout->phentsize) != layout->program_size ||
        candidate.header_count == 0 ||
        !range_fits(candidate.headers,
                    (uint64_t)candidate.header_count * layout->program_size,
                    size))
        return AETHER_INVALID;
    int executable_entry = 0;
    const uint8_t *phdr = NULL;
    for (size_t index = 0; index < candidate.header_count; ++index) {
        const uint8_t *header =
            bytes + candidate.headers + index * layout->program_size;
        uint32_t type = read32(header);
        uint32_t flags = read32(header + layout->flags);
        if (type == 3 || type == 7 || (type == 2 && !dynamic))
            return AETHER_NOT_SUPPORTED;
        if (type == 2) {
            if (candidate.dynamic_size)
                return AETHER_INVALID;
            candidate.dynamic_offset =
                object_field(header, layout, layout->offset);
            candidate.dynamic_size =
                object_field(header, layout, layout->file_size);
            if (!candidate.dynamic_size ||
                !range_fits(candidate.dynamic_offset, candidate.dynamic_size,
                            size))
                return AETHER_INVALID;
        }
        if (type == 0x6474e552 && dynamic) {
            if (candidate.relro_size)
                return AETHER_INVALID;
            candidate.relro = object_field(header, layout, layout->vaddr);
            candidate.relro_size =
                object_field(header, layout, layout->memory_size);
            if (!range_fits(candidate.relro, candidate.relro_size, user_limit))
                return AETHER_INVALID;
        }
        if (type == 6) {
            if (phdr != NULL)
                return AETHER_INVALID;
            phdr = header;
        }
        if (type == 0x6474e551 && (flags & 1) != 0)
            return AETHER_DENIED;
        if (type != 1)
            continue;
        uint64_t alignment = object_field(header, layout, layout->alignment);
        uint64_t address = object_field(header, layout, layout->vaddr);
        uint64_t offset = object_field(header, layout, layout->offset);
        uint64_t memory_size =
            object_field(header, layout, layout->memory_size);
        uint64_t file_size = object_field(header, layout, layout->file_size);
        if (file_size > memory_size || !range_fits(offset, file_size, size))
            return AETHER_INVALID;
        if (memory_size == 0)
            continue;
        if (!range_fits(address, memory_size, user_limit) ||
            (!dynamic && address < page_size) ||
            (dynamic && alignment > page_size) ||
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
        /* ELF requires PT_LOAD entries in ascending address order. */
        if (start < candidate.end)
            return AETHER_EXISTS;
        if (start < candidate.start)
            candidate.start = start;
        candidate.end = end;
        if ((flags & 1) != 0 && candidate.entry >= address &&
            candidate.entry - address < memory_size)
            executable_entry = 1;
        if (candidate.headers >= offset &&
            range_fits(candidate.headers - offset,
                       (uint64_t)candidate.header_count * layout->program_size,
                       file_size))
            candidate.program_headers = address + candidate.headers - offset;
    }
    if ((!library && !executable_entry) || candidate.start == UINT64_MAX ||
        (dynamic && !candidate.dynamic_size))
        return AETHER_INVALID;
    if (phdr != NULL &&
        (object_field(phdr, layout, layout->vaddr) !=
             candidate.program_headers ||
         object_field(phdr, layout, layout->offset) != candidate.headers ||
         object_field(phdr, layout, layout->file_size) !=
             (uint64_t)candidate.header_count * layout->program_size ||
         object_field(phdr, layout, layout->memory_size) <
             object_field(phdr, layout, layout->file_size)))
        return AETHER_INVALID;
    *image = candidate;
    return AETHER_OK;
}

int aether_image_open(struct aether_image *image, const void *data, size_t size,
                      uint16_t machine, uint8_t object_class,
                      uint64_t page_size, uint64_t user_limit) {
    return validate(image, data, size, machine, object_class, page_size,
                    user_limit, 0, 0);
}

int aether_image_dynamic(struct aether_image *image, const void *data,
                         size_t size, uint16_t machine, uint8_t object_class,
                         uint64_t page_size, uint64_t user_limit,
                         _Bool library) {
    return validate(image, data, size, machine, object_class, page_size,
                    user_limit, 1, library);
}
