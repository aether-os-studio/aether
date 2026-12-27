#include <kernel/boot.h>
#include <kernel/thread.h>
#include <kernel/device.h>
#include <kernel/page.h>
#include <arch/elf.h>
#include <aether/archive.h>
#include <aether/image.h>
#include <aether/boot.h>

#define INITIAL_STACK_PAGES 16

static struct memory *copy_memory(const void *source, size_t size,
                                  size_t prefix, size_t total,
                                  uint32_t protections) {
    struct memory *memory = memory_create(total, protections);
    if (memory == NULL)
        return NULL;
    for (size_t copied = 0; copied < size;) {
        size_t offset = prefix + copied;
        size_t length = MIN(size - copied, PAGE_SIZE - offset % PAGE_SIZE);
        /* The program's bytes are being written in, so each page they land on
         * is made real here: an image is a size and the pages it fills, and the
         * ones past the image -- the tail of a bss -- stay holes. */
        uint8_t *page = memory_page(memory, offset / PAGE_SIZE);
        if (page == NULL) {
            resource_put(&memory->resource);
            return NULL;
        }
        memcpy(page + offset % PAGE_SIZE, (const uint8_t *)source + copied,
               length);
        copied += length;
    }
    return memory;
}

static int load_segments(struct address_space *space,
                         const struct aether_image *image) {
    for (size_t index = 0; index < image->header_count; ++index) {
        struct aether_image_segment segment;
        if (aether_image_segment(image, index, &segment) != AETHER_OK)
            continue;
        size_t prefix = segment.address % PAGE_SIZE;
        size_t length =
            (size_t)ALIGN_UP(prefix + segment.memory_size, PAGE_SIZE);
        struct memory *memory =
            copy_memory(image->data + segment.offset, (size_t)segment.file_size,
                        prefix, length, segment.protections);
        if (memory == NULL)
            return AETHER_NO_MEMORY;
        int result = address_space_map(space, segment.address - prefix, memory,
                                       0, length, segment.protections);
        resource_put(&memory->resource);
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}

static struct memory *initramfs_memory(const struct aether_archive *archive) {
    struct memory *memory = memory_create(archive->size, AETHER_PROT_READ);
    if (memory == NULL)
        return NULL;
    if (!memory_take_initramfs(memory, virt_to_phys(archive->data),
                               archive->size)) {
        resource_put(&memory->resource);
        return copy_memory(archive->data, archive->size, 0, archive->size,
                           AETHER_PROT_READ);
    }
    memset((uint8_t *)archive->data + archive->size, 0,
           memory->size - archive->size);
    return memory;
}

int boot_userspace(const struct boot_info *info) {
    if (info->initramfs.size == 0)
        return AETHER_NOT_FOUND;
    const void *data = phys_to_virt(info->initramfs.base);
    struct aether_archive archive;
    int result =
        aether_archive_open(&archive, data, (size_t)info->initramfs.size);
    if (result != AETHER_OK)
        return result;
    struct aether_archive_entry entry;
    result = aether_archive_find(&archive, "sbin/init.elf", &entry);
    if (result != AETHER_OK)
        return result;
    if ((entry.mode & 0170000U) != 0100000U || (entry.mode & 0111U) == 0)
        return AETHER_DENIED;
    struct aether_image image;
    result = aether_image_open(&image, entry.data, entry.size, ARCH_ELF_MACHINE,
                               ARCH_ELF_CLASS, PAGE_SIZE, USER_LIMIT);
    if (result != AETHER_OK)
        return result;
    struct address_space *space = address_space_create();
    struct handle_space *handles = handle_space_create();
    struct thread *thread = NULL;
    struct memory *memory = NULL;
    if (space == NULL || handles == NULL) {
        result = AETHER_NO_MEMORY;
        goto release;
    }
    result = load_segments(space, &image);
    if (result != AETHER_OK)
        goto release;
    uint64_t stack = USER_LIMIT - 16 * PAGE_SIZE;
    memory = memory_create(INITIAL_STACK_PAGES * PAGE_SIZE,
                           AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory == NULL) {
        result = AETHER_NO_MEMORY;
        goto release;
    }
    result =
        address_space_map(space, stack - memory->size, memory, 0, memory->size,
                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    resource_put(&memory->resource);
    memory = NULL;
    if (result != AETHER_OK)
        goto release;
    struct aether_bootstrap bootstrap = {.version = AETHER_BOOT_VERSION,
                                         .size = sizeof(bootstrap),
                                         .initramfs_size = archive.size};
    memory = initramfs_memory(&archive);
    if (memory == NULL) {
        result = AETHER_NO_MEMORY;
        goto release;
    }
    result = handle_install(handles, &memory->resource,
                            AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
                                AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER,
                            &bootstrap.initramfs);
    resource_put(&memory->resource);
    memory = NULL;
    if (result != AETHER_OK)
        goto release;
    struct aether_thread_options options = {.entry = image.entry,
                                            .stack = stack,
                                            .argument = USER_LIMIT - PAGE_SIZE,
                                            .cpu = AETHER_CPU_ANY};
    memory = device_authority_create();
    if (memory == NULL) {
        result = AETHER_NO_MEMORY;
        goto release;
    }
    result = handle_install(handles, &memory->resource,
                            AETHER_RIGHT_MANAGE | AETHER_RIGHT_DUPLICATE |
                                AETHER_RIGHT_TRANSFER,
                            &bootstrap.devices);
    resource_put(&memory->resource);
    memory = NULL;
    if (result != AETHER_OK)
        goto release;
    thread = thread_create(space, handles, &options, &result);
    if (thread == NULL)
        goto release;
    program_mark_bootstrap(thread);
    result = handle_install(handles, &thread->resource, AETHER_RIGHT_ALL,
                            &bootstrap.self);
    if (result != AETHER_OK)
        goto release;
    memory = copy_memory(&bootstrap, sizeof(bootstrap), 0, PAGE_SIZE,
                         AETHER_PROT_READ);
    if (memory == NULL) {
        result = AETHER_NO_MEMORY;
        goto release;
    }
    result = address_space_map(space, options.argument, memory, 0, PAGE_SIZE,
                               AETHER_PROT_READ);
    if (result == AETHER_OK)
        result = thread_unblock(thread);
release:
    if (memory != NULL)
        resource_put(&memory->resource);
    if (thread != NULL) {
        if (result != AETHER_OK)
            thread_stop(thread, AETHER_EXIT_FAULT, result);
        resource_put(&thread->resource);
    }
    if (space != NULL)
        resource_put(address_space_resource(space));
    if (handles != NULL)
        resource_put(handle_space_resource(handles));
    return result;
}
