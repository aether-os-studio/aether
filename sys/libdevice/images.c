#include <aether/tree.h>
#include <aether/library.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct executable {
    struct executable *next;
    aether_handle_t memory;
    uint64_t address;
    size_t length;
};

static int image_open(void *opaque, const char *path, const void **data,
                      size_t *size) {
    struct tree_images *images = opaque;
    struct executable **list = &images->head;
    struct tree_info info;
    int result = tree_lookup(images->tree, path, true, &info);
    if (result)
        return result;
    /* Parse and relocate only immutable mappings. A writable file can
     * otherwise change its ranges or symbol strings after validation. */
    int64_t handle = tree_executable(images->tree, info.id, &info);
    if (handle < 0)
        return (int)handle;
    if ((info.mode & TREE_KIND) != TREE_REGULAR || !(info.mode & 0111)) {
        (void)aether_destroy_handle((aether_handle_t)handle);
        return AETHER_DENIED;
    }
    if (images->trusted && (info.owner.uid || (info.mode & 0022U))) {
        (void)aether_destroy_handle((aether_handle_t)handle);
        return AETHER_DENIED;
    }
    if (!info.size || info.size > SIZE_MAX - AETHER_PAGE_SIZE) {
        (void)aether_destroy_handle((aether_handle_t)handle);
        return AETHER_NOT_SUPPORTED;
    }
    struct executable *image = umalloc(sizeof(*image));
    if (!image) {
        (void)aether_destroy_handle((aether_handle_t)handle);
        return AETHER_NO_MEMORY;
    }
    image->memory = (aether_handle_t)handle;
    image->length = ((size_t)info.size + AETHER_PAGE_SIZE - 1) &
                    ~(size_t)(AETHER_PAGE_SIZE - 1);
    int64_t address =
        aether_map_any(0, image->memory, 0, image->length, AETHER_PROT_READ);
    if (address < 0) {
        (void)aether_destroy_handle(image->memory);
        ufree(image);
        return (int)address;
    }
    image->next = *list;
    *list = image;
    image->address = (uint64_t)address;
    *data = (void *)(uintptr_t)address;
    *size = (size_t)info.size;
    return AETHER_OK;
}

static void image_close(void *opaque, const void *data) {
    struct executable **at = &((struct tree_images *)opaque)->head;
    while (*at && (*at)->address != (uintptr_t)data)
        at = &(*at)->next;
    struct executable *image = *at;
    if (!image)
        return;
    *at = image->next;
    (void)aether_unmap(0, (uintptr_t)data, image->length);
    (void)aether_destroy_handle(image->memory);
    ufree(image);
}

static int64_t image_view(void *opaque, const void *data, size_t bytes,
                          size_t length, size_t prefix, uint32_t protections) {
    struct executable *image = ((struct tree_images *)opaque)->head;
    while (image && ((uintptr_t)data < image->address ||
                     (uintptr_t)data - image->address >= image->length))
        image = image->next;
    if (!image)
        return AETHER_INVALID;
    int64_t result =
        aether_memory_view(image->memory, (uintptr_t)data - image->address,
                           bytes, length, prefix, protections);
    return result == AETHER_INVALID ? AETHER_NOT_SUPPORTED : result;
}

struct aether_image_source tree_images_open(struct tree_images *images,
                                            struct device_session *tree) {
    *images = (struct tree_images){.tree = tree};
    return (struct aether_image_source){.context = images,
                                        .open = image_open,
                                        .close = image_close,
                                        .view = image_view};
}

int aether_tree_library_open(aether_handle_t bus, const char *name,
                             const char *path,
                             struct aether_library **library) {
    return aether_tree_library_open_scoped(bus, name, path, NULL, 0, library);
}

int aether_tree_library_open_scoped(aether_handle_t bus, const char *name,
                                    const char *path,
                                    struct aether_library *const *scope,
                                    size_t count,
                                    struct aether_library **library) {
    struct device_session tree;
    int status = tree_connect(&tree, bus, name, 0);
    if (status)
        return status;
    struct tree_images images;
    struct aether_image_source source = tree_images_open(&images, &tree);
    status = aether_library_open_scoped(&source, path, scope, count, library);
    device_disconnect(&tree);
    return status;
}
