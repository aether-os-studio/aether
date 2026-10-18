#include <aether/process.h>
#include <aether/image.h>
#include <aether/boot.h>
#include <aether/syscall.h>
#include <aether/exec.h>

extern uint16_t aether_native_machine(void);
extern uint8_t aether_native_class(void);
extern void *memcpy(void *destination, const void *source, size_t size);

/* The block a program's first thread is given, and the thread pointer that
 * addresses it. */
#define AETHER_THREAD_CONTROL_SIZE 4096U
#define AETHER_THREAD_SELF_OFFSET 0x10U
#define AETHER_THREAD_TCB_OFFSET 0x00U

static int establish_thread_block(aether_handle_t space,
                                  const struct aether_image *image,
                                  uint64_t address, uint64_t limit,
                                  uint64_t page, uint64_t *pointer) {
    uint64_t alignment = image != NULL ? image->tls_alignment : 0;
    if (alignment < 16)
        alignment = 16;
    uint64_t storage = 0;
    if (image != NULL && image->tls_memory_size != 0)
        storage = (image->tls_memory_size + alignment - 1) & ~(alignment - 1);
    uint64_t total =
        (storage + AETHER_THREAD_CONTROL_SIZE + page - 1) & ~(page - 1);
    if (address >= limit || total > limit - address)
        return AETHER_LIMIT;
    uint64_t thread_pointer = address + storage;
    int64_t memory =
        aether_memory_create(total, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int result;
    int64_t window = aether_map_any(0, (uint64_t)memory, 0, total,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    result = window < 0 ? (int)window : AETHER_OK;
    if (result == AETHER_OK) {
        uint8_t *block = (uint8_t *)(uintptr_t)window;
        if (storage != 0 && image->tls_file_size != 0)
            memcpy(block, image->data + image->tls_offset,
                   (size_t)image->tls_file_size);
        memcpy(block + storage + AETHER_THREAD_TCB_OFFSET, &thread_pointer,
               sizeof(thread_pointer));
        memcpy(block + storage + AETHER_THREAD_SELF_OFFSET, &thread_pointer,
               sizeof(thread_pointer));
        result = aether_unmap(0, (uint64_t)window, total);
    }
    if (result == AETHER_OK)
        result = aether_map_fixed(space, address, (uint64_t)memory, 0, total,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    (void)aether_destroy_handle((uint64_t)memory);
    if (result == AETHER_OK)
        *pointer = thread_pointer;
    return result;
}

/* The segment bytes are staged through a window in the calling program's own
 * address space, which is unmapped again before this returns. */
static int install_memory(aether_handle_t space, uint64_t address,
                          size_t length, uint32_t protections, const void *data,
                          size_t data_size, size_t prefix,
                          const struct aether_image_source *source) {
    if (source != NULL && source->view != NULL && data_size != 0) {
        int64_t view = source->view(source->context, data, data_size, length,
                                    prefix, protections);
        if (view >= 0) {
            int result = aether_map_fixed(space, address, (uint64_t)view, 0,
                                          length, protections);
            (void)aether_destroy_handle((uint64_t)view);
            return result;
        }
        if (view != AETHER_NOT_SUPPORTED)
            return (int)view;
    }
    int64_t memory =
        aether_memory_create(length, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int result = AETHER_OK;
    if (data_size != 0) {
        int64_t window = aether_map_any(0, (uint64_t)memory, 0, length,
                                        AETHER_PROT_READ | AETHER_PROT_WRITE);
        result = window < 0 ? (int)window : AETHER_OK;
        if (result == AETHER_OK) {
            memcpy((void *)(uintptr_t)((uint64_t)window + prefix), data,
                   data_size);
            result = aether_unmap(0, (uint64_t)window, length);
        }
    }
    if (result == AETHER_OK && (protections & AETHER_PROT_EXECUTE) != 0)
        result = aether_memory_seal((uint64_t)memory);
    if (result == AETHER_OK)
        result = aether_map_fixed(space, address, (uint64_t)memory, 0, length,
                                  protections);
    (void)aether_destroy_handle((uint64_t)memory);
    return result;
}

/* An archive as a source: its entries are already in memory, so opening one is
 * finding it and handing back where it lies. */
struct archive_source {
    const struct aether_archive *archive;
    aether_handle_t memory;
};

static int archive_open(void *context, const char *path, const void **data,
                        size_t *size) {
    const struct aether_archive *archive =
        ((struct archive_source *)context)->archive;
    struct aether_archive_entry entry;
    int result = aether_archive_find(archive, path, &entry);
    if (result != AETHER_OK)
        return result;
    if ((entry.mode & 0170000U) != 0100000U || (entry.mode & 0111U) == 0)
        return AETHER_DENIED;
    *data = entry.data;
    *size = entry.size;
    return AETHER_OK;
}

static void archive_close(void *context, const void *data) {
    (void)context;
    (void)data;
}

static int64_t archive_view(void *context, const void *data, size_t file_size,
                            size_t total, size_t prefix, uint32_t protections) {
    const struct archive_source *source = context;
    if (source->memory == 0)
        return AETHER_NOT_SUPPORTED;
    uintptr_t start = (uintptr_t)source->archive->data;
    uintptr_t address = (uintptr_t)data;
    if (address < start || address - start > source->archive->size ||
        file_size > source->archive->size - (address - start))
        return AETHER_INVALID;
    return aether_memory_view(source->memory, address - start, file_size, total,
                              prefix, protections);
}

static int open_image(const struct aether_image_source *source,
                      const char *path, const struct aether_kernel_info *info,
                      uint32_t abi, struct aether_image *image) {
    const void *data;
    size_t size;
    int result = source->open(source->context, path, &data, &size);
    if (result != AETHER_OK)
        return result;
    result = aether_image_open_abi(image, data, size, aether_native_machine(),
                                   aether_native_class(), info->page_size,
                                   info->user_address_limit, abi);
    if (result != AETHER_OK)
        source->close(source->context, data);
    return result;
}

static int install_image(aether_handle_t space,
                         const struct aether_image *image, uint64_t page,
                         const struct aether_image_source *source) {
    for (size_t index = 0; index < image->header_count; ++index) {
        struct aether_image_segment segment;
        if (aether_image_segment(image, index, &segment) != AETHER_OK)
            continue;
        size_t prefix = segment.address & (page - 1);
        size_t length = (prefix + segment.memory_size + page - 1) & ~(page - 1);
        int result = install_memory(
            space, segment.address - prefix, length, segment.protections,
            image->data + segment.offset, segment.file_size, prefix, source);
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}

int64_t aether_process_prepare(const struct aether_archive *archive,
                               const char *path,
                               const struct aether_spawn_options *settings) {
    if (archive == NULL || settings == NULL)
        return AETHER_INVALID;
    struct archive_source context = {archive, settings->image_memory != 0
                                                  ? settings->image_memory
                                                  : settings->archive};
    const struct aether_image_source source = {.open = archive_open,
                                               .close = archive_close,
                                               .context = &context,
                                               .view = archive_view};
    /* The archive a program is loaded from is the one it is handed as well, so
     * the size it is told comes from the archive itself rather than from the
     * caller. */
    struct aether_spawn_options options = *settings;
    options.initramfs_size = archive->size;
    return aether_process_prepare_source(&source, path, &options);
}

int64_t
aether_process_prepare_source(const struct aether_image_source *source,
                              const char *path,
                              const struct aether_spawn_options *settings) {
    if (source == NULL || source->open == NULL || path == NULL ||
        settings == NULL || (settings->reserved & ~AETHER_SPAWN_SERVICE) != 0 ||
        settings->abi > AETHER_EXEC_SYSV ||
        (settings->endpoint == 0 && settings->endpoint_rights != 0) ||
        settings->argument_count > AETHER_EXEC_MAX_VECTORS ||
        settings->environment_count >
            AETHER_EXEC_MAX_VECTORS - settings->argument_count ||
        (settings->argument_count != 0 && settings->argv == NULL) ||
        (settings->environment_count != 0 && settings->envp == NULL))
        return AETHER_INVALID;
    struct aether_kernel_info info;
    int64_t result =
        aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info));
    if (result < 0)
        return result;
    if (result != sizeof(info) || info.abi_version != AETHER_INFO_ABI_VERSION)
        return AETHER_NOT_SUPPORTED;
    uint64_t page = info.page_size;
    struct aether_image image;
    result = open_image(source, path, &info, settings->abi, &image);
    if (result != AETHER_OK)
        return result;
    uint64_t stack_size = settings->stack_size;
    if (stack_size == 0)
        stack_size = settings->abi == AETHER_EXEC_SYSV
                         ? UINT64_C(8) * 1024 * 1024
                         : 16 * page;
    if (stack_size < AETHER_EXEC_INITIAL_SIZE + page ||
        stack_size > AETHER_EXEC_MAX_STACK || stack_size % page != 0 ||
        stack_size + 17 * page >= info.user_address_limit)
        return AETHER_INVALID;
    uint64_t stack_top = info.user_address_limit - 16 * page;
    uint64_t image_limit = stack_top - stack_size - page;
    result = aether_image_place(&image, page, image_limit);
    if (result != AETHER_OK)
        return result;
    struct aether_image interpreter = {0};
    if (image.interpreter != NULL) {
        result = open_image(source, image.interpreter, &info, AETHER_EXEC_SYSV,
                            &interpreter);
        if (result != AETHER_OK)
            return result;
        if (interpreter.interpreter != NULL || interpreter.type != 3)
            return AETHER_NOT_SUPPORTED;
        result =
            aether_image_place(&interpreter, image.end + page, image_limit);
        if (result != AETHER_OK)
            return result;
    }
    int64_t space = aether_address_space_create();
    if (space < 0)
        return space;
    int64_t handles = aether_handle_space_create();
    int64_t thread = AETHER_INVALID;
    if (handles < 0) {
        result = handles;
        goto release;
    }
    result = install_image((uint64_t)space, &image, page, source);
    if (result == AETHER_OK && image.interpreter != NULL)
        result = install_image((uint64_t)space, &interpreter, page, source);
    if (result != AETHER_OK)
        goto release;
    /* The interpreter's thread-local storage is the one that matters: it is
     * what runs first and it reaches for its own before it has built any. */
    const struct aether_image *tls = interpreter.tls_memory_size != 0
                                         ? &interpreter
                                     : image.tls_memory_size != 0 ? &image
                                                                  : NULL;
    uint64_t last = image.end;
    if (interpreter.end > last)
        last = interpreter.end;
    uint64_t pointer = 0;
    if (result == AETHER_OK)
        result = establish_thread_block((uint64_t)space, tls,
                                        (last + page - 1) & ~(page - 1),
                                        image_limit, page, &pointer);
    if (result != AETHER_OK)
        goto release;

    struct aether_bootstrap bootstrap = {.version = AETHER_BOOT_VERSION,
                                         .size = sizeof(bootstrap),
                                         .initramfs_size =
                                             settings->initramfs_size};
    if (settings->archive != 0) {
        result = aether_duplicate_handle(settings->archive, (uint64_t)handles,
                                         AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
                                             AETHER_RIGHT_DUPLICATE |
                                             AETHER_RIGHT_TRANSFER);
        if (result < 0)
            goto release;
        bootstrap.initramfs = (uint64_t)result;
    }
    if (settings->posix != 0) {
        result = aether_duplicate_handle(settings->posix, (uint64_t)handles,
                                         AETHER_RIGHT_WRITE |
                                             AETHER_RIGHT_DUPLICATE |
                                             AETHER_RIGHT_TRANSFER);
        if (result < 0)
            goto release;
        bootstrap.posix = (uint64_t)result;
    }
    if (settings->management != 0) {
        result = aether_duplicate_handle(
            settings->management, (uint64_t)handles,
            AETHER_RIGHT_WRITE | AETHER_RIGHT_DUPLICATE |
                AETHER_RIGHT_TRANSFER);
        if (result < 0)
            goto release;
        bootstrap.management = (uint64_t)result;
    }
    if (settings->devices != 0) {
        result = aether_duplicate_handle(settings->devices, (uint64_t)handles,
                                         AETHER_RIGHT_MANAGE |
                                             AETHER_RIGHT_DUPLICATE |
                                             AETHER_RIGHT_TRANSFER);
        if (result < 0)
            goto release;
        bootstrap.devices = (uint64_t)result;
    }
    if (settings->endpoint != 0) {
        result = aether_duplicate_handle(settings->endpoint, (uint64_t)handles,
                                         settings->endpoint_rights);
        if (result < 0)
            goto release;
        bootstrap.endpoint = (uint64_t)result;
    }
    uint64_t argument = info.user_address_limit - page;
    int64_t stack_memory =
        aether_memory_create(stack_size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (stack_memory < 0) {
        result = stack_memory;
        goto release;
    }
    size_t initial_size = (AETHER_EXEC_INITIAL_SIZE + page - 1) & ~(page - 1);
    int64_t window =
        aether_map_any(0, (uint64_t)stack_memory, stack_size - initial_size,
                       initial_size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    result = window < 0 ? (int)window : AETHER_OK;
    struct aether_stack_layout layout = {0};
    if (result == AETHER_OK) {
        struct aether_spawn_options stack_options = *settings;
        stack_options.stack_size = stack_size;
        result =
            aether_initial_stack((void *)(uintptr_t)window, initial_size,
                                 stack_top, path, &stack_options, &image, &info,
                                 argument, interpreter.load_bias, &layout);
        int unmapped = aether_unmap(0, (uint64_t)window, initial_size);
        if (result == AETHER_OK)
            result = unmapped;
    }
    if (result == AETHER_OK)
        result = aether_map_fixed((uint64_t)space, stack_top - stack_size,
                                  (uint64_t)stack_memory, 0, stack_size,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    (void)aether_destroy_handle((uint64_t)stack_memory);
    if (result != AETHER_OK)
        goto release;
    bootstrap.argument_count = layout.argument_count;
    bootstrap.environment_count = layout.environment_count;
    bootstrap.argv = layout.argv;
    bootstrap.envp = layout.envp;
    bootstrap.auxv = layout.auxv;
    struct aether_thread_options options = {
        .address_space = (uint64_t)space,
        .handle_space = (uint64_t)handles,
        .entry = image.interpreter != NULL ? interpreter.entry : image.entry,
        .stack = layout.pointer,
        .argument = settings->abi == AETHER_EXEC_NATIVE ? argument : 0,
        .cpu = AETHER_CPU_ANY,
        .reserved = settings->reserved & AETHER_SPAWN_SERVICE,
        .tls = pointer};
    thread = aether_thread_create(&options);
    if (thread < 0) {
        result = thread;
        goto release;
    }
    result = aether_duplicate_handle(
        (uint64_t)thread, (uint64_t)handles,
        AETHER_RIGHT_MANAGE | AETHER_RIGHT_INSPECT | AETHER_RIGHT_DUPLICATE |
            AETHER_RIGHT_TRANSFER | AETHER_RIGHT_GROUP);
    if (result < 0)
        goto release;
    bootstrap.self = (uint64_t)result;
    result = install_memory((uint64_t)space, argument, page, AETHER_PROT_READ,
                            &bootstrap, sizeof(bootstrap), 0, NULL);
release:
    if (result != AETHER_OK && thread > 0)
        (void)aether_stop_thread((uint64_t)thread, 0);
    if (handles > 0)
        (void)aether_destroy_handle((uint64_t)handles);
    (void)aether_destroy_handle((uint64_t)space);
    if (result != AETHER_OK) {
        if (thread > 0)
            (void)aether_destroy_handle((uint64_t)thread);
        return result;
    }
    return thread;
}

int64_t aether_process_spawn(const struct aether_archive *archive,
                             const char *path,
                             const struct aether_spawn_options *settings) {
    int64_t thread = aether_process_prepare(archive, path, settings);
    if (thread < 0)
        return thread;
    int result = aether_unblock_thread((uint64_t)thread);
    if (result != AETHER_OK) {
        (void)aether_stop_thread((uint64_t)thread, 0);
        (void)aether_destroy_handle((uint64_t)thread);
        return result;
    }
    return thread;
}
