#include <aether/process.h>
#include "link.h"
#include <aether/image.h>
#include <aether/boot.h>
#include <aether/syscall.h>
#include <aether/string.h>
#include <aether/exec.h>

extern uint16_t aether_native_machine(void);
extern uint8_t aether_native_class(void);

int image_map_segment(aether_handle_t space, uint64_t address,
                      aether_handle_t memory, size_t length,
                      uint32_t protections, bool replace) {
    if (!replace)
        return aether_map_fixed(space, address, memory, 0, length, protections);
    const struct aether_map_options options = {
        .version = AETHER_MAP_OPTIONS_VERSION,
        .flags = AETHER_MAP_FIXED | AETHER_MAP_REPLACE,
        .address_space = space,
        .memory = memory,
        .hint = address,
        .length = length,
        .protections = protections};
    int64_t result = aether_map(&options);
    return result < 0 ? (int)result : AETHER_OK;
}

/* The segment bytes are staged through a window in the calling program's own
 * address space, which is unmapped again before this returns. */
static int install_segment(aether_handle_t space, uint64_t address,
                           size_t length, uint32_t protections,
                           const void *data, size_t data_size, size_t prefix,
                           const struct aether_image_source *source,
                           bool replace) {
    if (source != NULL && source->view != NULL && data_size != 0) {
        int64_t view = source->view(source->context, data, data_size, length,
                                    prefix, protections);
        if (view >= 0) {
            int result = image_map_segment(space, address, (uint64_t)view,
                                           length, protections, replace);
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
        result = image_map_segment(space, address, (uint64_t)memory, length,
                                   protections, replace);
    (void)aether_destroy_handle((uint64_t)memory);
    return result;
}

int image_install_memory(aether_handle_t space, uint64_t address, size_t length,
                         uint32_t protections, const void *data,
                         size_t data_size, size_t prefix,
                         const struct aether_image_source *source) {
    return install_segment(space, address, length, protections, data, data_size,
                           prefix, source, false);
}

int image_install_reserved(uint64_t address, size_t length,
                           uint32_t protections, const void *data,
                           size_t data_size, size_t prefix,
                           const struct aether_image_source *source) {
    return install_segment(0, address, length, protections, data, data_size,
                           prefix, source, true);
}

/* An archive as a source: its entries are already in memory, so opening one is
 * finding it and handing back where it lies. */
struct archive_source {
    const struct aether_archive *archive;
    aether_handle_t memory;
};

/* Archive symlinks contain bytes without a trailing NUL. Resolve executable
 * aliases inside the same immutable archive, including relative targets. */
static int archive_link(const struct aether_archive *archive,
                        struct aether_archive_entry *entry) {
    const char *parent = entry->name;
    const uint8_t *target = entry->data;
    size_t length = entry->size;
    if (!length)
        return AETHER_INVALID;
    size_t prefix = target[0] == '/' ? 0 : strlen(parent);
    while (prefix && parent[prefix - 1] != '/')
        --prefix;
    while (length) {
        if (target[0] == '/') {
            ++target;
            --length;
        } else if (length >= 2 && !memcmp(target, "./", 2)) {
            target += 2;
            length -= 2;
        } else if (length >= 3 && !memcmp(target, "../", 3)) {
            if (!prefix)
                return AETHER_DENIED;
            --prefix;
            while (prefix && parent[prefix - 1] != '/')
                --prefix;
            target += 3;
            length -= 3;
        } else {
            break;
        }
    }
    if (!length)
        return AETHER_INVALID;
    size_t cursor = 0;
    int result;
    while ((result = aether_archive_next(archive, &cursor, entry)) ==
           AETHER_OK) {
        size_t size = strlen(entry->name);
        if (size >= prefix && size - prefix == length &&
            !memcmp(entry->name, parent, prefix) &&
            !memcmp(entry->name + prefix, target, length))
            return AETHER_OK;
    }
    return result;
}

static int archive_open(void *context, const char *path, const void **data,
                        size_t *size) {
    const struct aether_archive *archive =
        ((struct archive_source *)context)->archive;
    struct aether_archive_entry entry;
    int result = aether_archive_find(archive, path, &entry);
    if (result != AETHER_OK)
        return result;
    /* Brent's cycle detector requires no heap or fixed link-depth limit. */
    uint64_t checkpoint = entry.identifier;
    size_t period = 1, steps = 0;
    while ((entry.mode & 0170000U) == 0120000U) {
        result = archive_link(archive, &entry);
        if (result != AETHER_OK)
            return result;
        if (entry.identifier == checkpoint)
            return AETHER_INVALID;
        if (++steps == period) {
            checkpoint = entry.identifier;
            steps = 0;
            period *= 2;
        }
    }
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
                      struct aether_image *image) {
    const void *data;
    size_t size;
    int result = source->open(source->context, path, &data, &size);
    if (result != AETHER_OK)
        return result;
    result = aether_image_open(image, data, size, aether_native_machine(),
                               aether_native_class(), info->page_size,
                               info->user_address_limit);
    if (result == AETHER_NOT_SUPPORTED)
        result = aether_image_dynamic(
            image, data, size, aether_native_machine(), aether_native_class(),
            info->page_size, info->user_address_limit, 0);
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
        int result = image_install_memory(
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

static int64_t prepare_image(const struct aether_image_source *source,
                             const char *path,
                             const struct aether_spawn_options *settings,
                             aether_handle_t self) {
    if (source == NULL || source->open == NULL || source->close == NULL ||
        path == NULL || settings == NULL ||
        (settings->reserved & ~AETHER_SPAWN_SERVICE) != 0 ||
        (settings->endpoint == 0 && settings->endpoint_rights != 0) ||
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
    result = open_image(source, path, &info, &image);
    if (result != AETHER_OK)
        return result;
    struct aether_spawn_options stack_options = *settings;
    if (!stack_options.stack_size)
        stack_options.stack_size = 16 * page;
    size_t initial_size = 0;
    result = aether_stack_required(path, &stack_options, &initial_size);
    if (result || initial_size > SIZE_MAX - page) {
        source->close(source->context, image.data);
        return result ? result : AETHER_LIMIT;
    }
    initial_size = (initial_size + page - 1) & ~(page - 1);
    if (!settings->stack_size)
        stack_options.stack_size += initial_size;
    uint64_t stack_size = stack_options.stack_size;
    if (stack_size < initial_size + page || stack_size % page != 0 ||
        info.user_address_limit <= 17 * page ||
        stack_size >= info.user_address_limit - 17 * page) {
        source->close(source->context, image.data);
        return AETHER_LIMIT;
    }
    uint64_t stack_top = info.user_address_limit - 16 * page;
    uint64_t image_limit = stack_top - stack_size - page;
    if (image.end > image_limit) {
        source->close(source->context, image.data);
        return AETHER_LIMIT;
    }
    int64_t space = aether_address_space_create();
    if (space < 0) {
        source->close(source->context, image.data);
        return space;
    }
    int64_t handles = aether_handle_space_create();
    int64_t thread = AETHER_INVALID;
    if (handles < 0) {
        result = handles;
        goto release;
    }
    uintptr_t modules = 0, link_map = 0;
    if (image.dynamic_size)
        result = image_link((uint64_t)space, &image, image_limit, source,
                            &modules, &link_map);
    else
        result = install_image((uint64_t)space, &image, page, source);
    if (result != AETHER_OK)
        goto release;

    struct aether_bootstrap bootstrap = {.version = AETHER_BOOT_VERSION,
                                         .size = sizeof(bootstrap),
                                         .initramfs_size =
                                             settings->initramfs_size};
    if (settings->inherit) {
        result = settings->inherit((aether_handle_t)handles, settings->context);
        if (result < 0)
            goto release;
        bootstrap.startup = (aether_handle_t)result;
    }
    if (settings->archive != 0) {
        result = aether_duplicate_handle(settings->archive, (uint64_t)handles,
                                         AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
                                             AETHER_RIGHT_DUPLICATE |
                                             AETHER_RIGHT_TRANSFER);
        if (result < 0)
            goto release;
        bootstrap.initramfs = (uint64_t)result;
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
    if (settings->ddi) {
        result = aether_duplicate_handle(settings->ddi, (uint64_t)handles,
                                         AETHER_RIGHT_WRITE);
        if (result < 0)
            goto release;
        bootstrap.ddi = (uint64_t)result;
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
    int64_t window =
        aether_map_any(0, (uint64_t)stack_memory, stack_size - initial_size,
                       initial_size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    result = window < 0 ? (int)window : AETHER_OK;
    struct aether_stack_layout layout = {0};
    if (result == AETHER_OK) {
        result = initial_stack_with_link_map(
            (void *)(uintptr_t)window, initial_size, stack_top, path,
            &stack_options, argument, modules, link_map, &layout);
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
    struct aether_thread_options options = {.address_space = (uint64_t)space,
                                            .handle_space = (uint64_t)handles,
                                            .entry = image.entry,
                                            .stack = layout.pointer,
                                            .argument = argument,
                                            .cpu = AETHER_CPU_ANY,
                                            .reserved = settings->reserved &
                                                        AETHER_SPAWN_SERVICE};
    if (!self)
        thread = aether_thread_create(&options);
    if (!self && thread < 0) {
        result = thread;
        goto release;
    }
    result = aether_duplicate_handle(
        self ? self : (uint64_t)thread, (uint64_t)handles,
        AETHER_RIGHT_MANAGE | AETHER_RIGHT_INSPECT | AETHER_RIGHT_DUPLICATE |
            AETHER_RIGHT_TRANSFER | AETHER_RIGHT_GROUP);
    if (result < 0)
        goto release;
    bootstrap.self = (uint64_t)result;
    result =
        image_install_memory((uint64_t)space, argument, page, AETHER_PROT_READ,
                             &bootstrap, sizeof(bootstrap), 0, NULL);
release:
    source->close(source->context, image.data);
    if (!result && self)
        result = aether_program_replace(&options);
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

int64_t
aether_process_prepare_source(const struct aether_image_source *source,
                              const char *path,
                              const struct aether_spawn_options *settings) {
    return prepare_image(source, path, settings, 0);
}

int aether_process_replace_source(const struct aether_image_source *source,
                                  const char *path,
                                  const struct aether_spawn_options *settings) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot || !boot->self || !settings || settings->reserved)
        return AETHER_INVALID;
    return (int)prepare_image(source, path, settings, boot->self);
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
