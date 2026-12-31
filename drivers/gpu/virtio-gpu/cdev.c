#include "cdev.h"
#include <aether/ambus.h>
#include <aether/format.h>
#include <aether/drm.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <cdev-server.h>
#include <drmdrv.h>
#include "drm.h"
#include <asm-generic/errno.h>
#include <asm-generic/fcntl.h>

struct card {
    aether_handle_t display;
    uint32_t number;
};

struct open_file {
    struct drmdrv drm;
    bool readable;
};

static int ioctl_errno(int status) {
    switch (status) {
    case AETHER_OK:
        return 0;
    case AETHER_INVALID:
    case AETHER_WRONG_TYPE:
        return -EINVAL;
    case AETHER_BAD_HANDLE:
    case AETHER_CLOSED:
        return -EBADF;
    case AETHER_DENIED:
        return -EACCES;
    case AETHER_NOT_FOUND:
        return -ENOENT;
    case AETHER_BUSY:
        return -EBUSY;
    case AETHER_LIMIT:
        return -EMFILE;
    case AETHER_NOT_SUPPORTED:
        return -ENOTTY;
    case AETHER_FAULT:
        return -EFAULT;
    case AETHER_NO_MEMORY:
        return -ENOMEM;
    case AETHER_TIMED_OUT:
        return -ETIMEDOUT;
    default:
        return -EIO;
    }
}

static int open_file(void *context, struct cdev_file *client, uint32_t minor,
                     uint32_t flags, void **out) {
    (void)flags;
    struct card *card = context;
    if (minor != card->number && minor != card->number + AETHER_DRM_RENDER_BASE)
        return AETHER_NOT_FOUND;
    struct open_file *file = ucalloc(1, sizeof(*file));
    if (!file)
        return AETHER_NO_MEMORY;
    uint32_t role =
        minor == card->number ? AETHER_DISPLAY_MASTER : AETHER_DISPLAY_RENDER;
    int result = drmdrv_open_for(&file->drm, card->display, 1,
                                 cdev_file_program(client), role);
    if (result != AETHER_OK) {
        ufree(file);
        return result;
    }
    file->drm.driver_ioctl = virtgpu_drm_ioctl;
    file->drm.copy_in = cdev_copy_in;
    file->drm.copy_out = cdev_copy_out;
    *out = file;
    return AETHER_OK;
}

static void close_file(void *private, struct cdev_file *client) {
    (void)client;
    struct open_file *file = private;
    drmdrv_close(&file->drm);
    ufree(file);
}

static int64_t ioctl_file(void *private, struct cdev_file *client,
                          uint64_t request, void *arg, size_t size) {
    struct open_file *file = private;
    if (request > UINT32_MAX || ((request >> 8) & 0xff) != DRM_IOCTL_TYPE)
        return -ENOTTY;
    if (((request >> DRM_IOCTL_SIZE_SHIFT) & DRM_IOCTL_SIZE_MASK) != size)
        return -EINVAL;
    if (request == DRM_IOCTL_PRIME_HANDLE_TO_FD ||
        request == DRM_IOCTL_PRIME_FD_TO_HANDLE) {
        struct drm_prime_handle *p = arg;
        aether_handle_t memory = 0;
        uint64_t length;
        if (request == DRM_IOCTL_PRIME_HANDLE_TO_FD) {
            if (p->flags & ~(uint32_t)(O_RDWR | O_CLOEXEC))
                return -EINVAL;
            int result =
                drmdrv_buffer_memory(&file->drm, p->handle, &memory, &length);
            if (result == AETHER_OK)
                result = cdev_fd_export(memory, length, p->flags, &p->fd);
            return ioctl_errno(result);
        }
        int result = cdev_fd_memory(p->fd, &memory, &length);
        if (result == AETHER_OK) {
            struct drmdrv_buffer buffer;
            result = drmdrv_buffer_import(&file->drm, memory, length, &buffer);
            if (result == AETHER_OK)
                p->handle = buffer.handle;
            else
                (void)aether_destroy_handle(memory);
        }
        return ioctl_errno(result);
    }
    if (cdev_file_minor(client) >= AETHER_DRM_RENDER_BASE &&
        request != DRM_IOCTL_VERSION && request != DRM_IOCTL_GET_CAP &&
        request != DRM_IOCTL_GEM_CLOSE &&
        (DRM_IOCTL_NUMBER(request) < 0x40 || DRM_IOCTL_NUMBER(request) >= 0xa0))
        return -EACCES;
    int result = drmdrv_ioctl(&file->drm, request, arg);
    if (request == DRM_IOCTL_MODE_CREATE_LEASE &&
        result == AETHER_NOT_SUPPORTED)
        return -EOPNOTSUPP;
    return ioctl_errno(result);
}

static int map_file(void *private, struct cdev_file *client, uint64_t offset,
                    uint64_t length, uint32_t protections,
                    struct cdev_mapping *mapping) {
    (void)client;
    struct open_file *file = private;
    if (!length ||
        (protections & ~(uint32_t)(AETHER_PROT_READ | AETHER_PROT_WRITE)))
        return AETHER_INVALID;
    DRMDRV_FOR_EACH_BUFFER(&file->drm, buffer) {
        if (!buffer->mmap_offset || offset < buffer->mmap_offset)
            continue;
        uint64_t within = offset - buffer->mmap_offset;
        if (!buffer->handle_open || within >= buffer->size ||
            length > buffer->size - within)
            continue;
        struct cdev_range *range = umalloc(sizeof(*range));
        if (!range)
            return AETHER_NO_MEMORY;
        *range = (struct cdev_range){.memory = buffer->memory,
                                     .offset = within,
                                     .length = length,
                                     .borrowed = true};
        *mapping = (struct cdev_mapping){.ranges = range, .count = 1};
        return AETHER_OK;
    }
    return AETHER_NOT_FOUND;
}

static void update_ready(struct open_file *file, struct cdev_file *client) {
    bool readable = drmdrv_event_count(&file->drm) != 0;
    if (readable != file->readable) {
        file->readable = readable;
        cdev_file_ready(client, readable ? AETHER_CDEV_READABLE : 0,
                        readable ? 0 : AETHER_CDEV_READABLE);
    }
}

static void observe(void *private, struct cdev_file *client,
                    struct aether_queue_wait *wait) {
    struct open_file *file = private;
    *wait = (struct aether_queue_wait){
        file->drm.queue,
        aether_queue_sequence((const void *)file->drm.mapping)};
    (void)drmdrv_poll(&file->drm);
    update_ready(file, client);
}

static int64_t read_file(void *private, struct cdev_file *client, void *data,
                         size_t size) {
    struct open_file *file = private;
    (void)drmdrv_poll(&file->drm);
    size_t written = drmdrv_pack_events(&file->drm, data, size);
    update_ready(file, client);
    return (int64_t)written;
}

static int nodes(void *context, struct aether_cdev_node **out, size_t *count) {
    (void)context;
    *out = NULL;
    *count = 0;
    return AETHER_OK;
}

int virtio_gpu_cdev_start(aether_handle_t bus, aether_handle_t display,
                          uint32_t number) {
    static const struct cdev_ops ops = {.nodes = nodes,
                                        .open = open_file,
                                        .close = close_file,
                                        .ioctl = ioctl_file,
                                        .mmap = map_file,
                                        .observe = observe,
                                        .read = read_file};
    struct card *card = umalloc(sizeof(*card));
    if (!card)
        return AETHER_NO_MEMORY;
    *card = (struct card){.display = display, .number = number};
    char name[AMBUS_NAME_SIZE];
    usnprintf(name, sizeof(name), AETHER_CDEV_PREFIX "%u/%u", AETHER_MAJOR_DRM,
              number);
    struct cdev_server *server;
    int result = cdev_server_start_named(&server, bus, name, AETHER_MAJOR_DRM,
                                         &ops, card);
    if (result != AETHER_OK)
        ufree(card);
    return result;
}
