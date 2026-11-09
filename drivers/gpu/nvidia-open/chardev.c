#include "server.h"
#include "kms.h"
#include "thread.h"

#include <aether/lock.h>
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/umalloc.h>
#include <nv-chardev-numbers.h>
#include <nv-ioctl.h>
#include <nv-ioctl-numbers.h>
#include <nv_escape.h>
#include <nvkms-ioctl.h>
#include <os-interface.h>

#define IOC_NR(request) ((uint32_t)(request) & 0xffU)
#define IOC_TYPE(request) (((uint32_t)(request) >> 8) & 0xffU)
#define IOC_SIZE(request) (((uint32_t)(request) >> 16) & 0x3fffU)
#define E_PERM 1
#define E_IO 5
#define E_NOMEM 12
#define E_FAULT 14
#define E_BUSY 16
#define E_NODEV 19
#define E_INVAL 22
#define E_NOTTY 25
#define E_RANGE 34
#define E_NXIO 6
#define O_NONBLOCK_FLAG 04000

struct event_node {
    struct event_node *next;
    nv_event_t event;
};

/* One pending mmap, as `nv_add_mapping_context_to_file` leaves it. */
struct mapping_context {
    bool valid;
    void *alloc;
    NvU64 page_index;
    MemoryArea area;
    NvU64 access_start, access_size;
    NvU32 prot, caching;
};

/* What Linux keeps in nv_linux_file_private_t; `nvfp` is RM's view. */
struct nv_file {
    nv_file_private_t nvfp;
    struct cdev_file *cdev;
    struct nvidia_device *device;
    nv_state_t *nv;
    nvidia_stack_t *stack;
    struct ulock lock;
    struct event_node *head, *tail;
    struct mapping_context mapping;
    NvU32 *attached;
    size_t attached_count;
    int open_rc;
    NV_STATUS adapter_status;
    bool adapter_open;
};

struct modeset_file {
    struct nvkms_per_open *open;
};

/* Distinguishes the two kinds of private data a file may carry. */
struct file_private {
    uint32_t minor;
    union {
        struct nv_file *nv;
        struct modeset_file *modeset;
    };
};

static struct ulock control_lock = ULOCK_INITIALIZER;
static size_t control_users;

static struct nv_file *file_of(nv_file_private_t *nvfp) {
    return (struct nv_file *)nvfp;
}

static int device_get(NvU32 gpu_id) {
    struct nvidia_device *device = nvidia_rm_get(gpu_id);
    if (device == NULL)
        return -E_INVAL;
    if (nvidia_adapter_open(device) != NV_OK) {
        nvidia_rm_put(device);
        return -E_INVAL;
    }
    return 0;
}

static void device_put(NvU32 gpu_id) {
    struct nvidia_device *device = nvidia_rm_get(gpu_id);
    if (device == NULL)
        return;
    nvidia_adapter_close(device);
    /* One for this lookup, one for the matching device_get. */
    nvidia_rm_put(device);
    nvidia_rm_put(device);
}

static int nodes(void *context, struct aether_cdev_node **out, size_t *count) {
    (void)context;
    size_t total = nvidia_gpu_count + 2U;
    struct aether_cdev_node *list = ucalloc(total, sizeof(*list));
    if (list == NULL)
        return AETHER_NO_MEMORY;
    for (size_t index = 0; index < nvidia_gpu_count; ++index) {
        struct aether_cdev_node *node = &list[index];
        memcpy(node->name, "nvidia", 6);
        size_t at = 6;
        char digits[10];
        size_t length = 0;
        size_t value = index;
        do {
            digits[length++] = (char)('0' + value % 10U);
            value /= 10U;
        } while (value != 0);
        while (length != 0)
            node->name[at++] = digits[--length];
        node->minor = (uint32_t)index;
    }
    memcpy(list[nvidia_gpu_count].name, "nvidiactl", 9);
    list[nvidia_gpu_count].minor = NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE;
    memcpy(list[nvidia_gpu_count + 1].name, "nvidia-modeset", 14);
    list[nvidia_gpu_count + 1].minor = NV_MINOR_DEVICE_NUMBER_MODESET_DEVICE;
    for (size_t index = 0; index < total; ++index) {
        list[index].major = NV_MAJOR_DEVICE_NUMBER;
        list[index].mode = 0666;
        list[index].kind = AETHER_CDEV_KIND_CHAR;
    }
    *out = list;
    *count = total;
    return AETHER_OK;
}

static int open_modeset(struct cdev_file *file, struct file_private *private) {
    const struct NvKmsKapiFunctionsTable *functions;
    if (nvidia_kms_get(&functions) != NV_OK)
        return AETHER_NOT_SUPPORTED;
    struct modeset_file *modeset = ucalloc(1, sizeof(*modeset));
    if (modeset != NULL)
        modeset->open = nvidia_kms_open_user(file);
    if (modeset == NULL || modeset->open == NULL) {
        ufree(modeset);
        nvidia_kms_put();
        return AETHER_DENIED;
    }
  private
    ->modeset = modeset;
    return AETHER_OK;
}

static int open_rm(struct cdev_file *file, uint32_t minor, uint32_t flags,
                   struct file_private *private) {
    struct nv_file *nvfile = ucalloc(1, sizeof(*nvfile));
    if (nvfile == NULL)
        return AETHER_NO_MEMORY;
    ulock_init(&nvfile->lock);
    nvfile->cdev = file;
    if (nvidia_stack_create(&nvfile->stack) != NV_OK) {
        ufree(nvfile);
        return AETHER_NO_MEMORY;
    }
    if (minor == NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE) {
        nvfile->nv = nv_get_ctl_state();
        ulock_lock(&control_lock);
        if (control_users++ == 0)
            nvfile->nv->flags |= NV_FLAG_INITIALIZED | NV_FLAG_CONTROL;
        ulock_unlock(&control_lock);
    } else {
        struct nvidia_device *device = nvidia_gpus[minor];
        nvfile->device = nvidia_rm_get(device->nv.gpu_id);
        if (nvfile->device == NULL) {
            ufree(nvfile->stack);
            ufree(nvfile);
            return AETHER_NOT_FOUND;
        }
        nvfile->nv = &nvfile->device->nv;
        NV_STATUS status = nvidia_adapter_open(nvfile->device);
        if (status != NV_OK)
            (void)nv_printf(NV_DBG_ERRORS,
                            "NVRM: opening GPU %u failed (0x%x)\n", minor,
                            status);
        nvfile->adapter_open = status == NV_OK;
        nvfile->open_rc = nvfile->adapter_open ? 0 : -E_IO;
        nvfile->adapter_status =
            nvfile->adapter_open
                ? NV_OK
                : rm_get_adapter_status_external(nvfile->stack, nvfile->nv);
        /* A non-blocking open reports through WAIT_OPEN_COMPLETE instead. */
        if (!nvfile->adapter_open && (flags & O_NONBLOCK_FLAG) == 0) {
            nvidia_rm_put(nvfile->device);
            ufree(nvfile->stack);
            ufree(nvfile);
            return AETHER_FAULT;
        }
    }
  private
    ->nv = nvfile;
    return AETHER_OK;
}

static int chardev_open(void *context, struct cdev_file *file, uint32_t minor,
                        uint32_t flags, void **out) {
    (void)context;
    bool gpu = minor < nvidia_gpu_count;
    if (!gpu && minor != NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE &&
        minor != NV_MINOR_DEVICE_NUMBER_MODESET_DEVICE)
        return AETHER_NOT_FOUND;
    struct file_private *private = ucalloc(1, sizeof(*private));
    if (private == NULL)
        return AETHER_NO_MEMORY;
  private
    ->minor = minor;
    int result = minor == NV_MINOR_DEVICE_NUMBER_MODESET_DEVICE
                     ? open_modeset(file, private)
                     : open_rm(file, minor, flags, private);
    if (result != AETHER_OK) {
        ufree(private);
        return result;
    }
    *out = private;
    return AETHER_OK;
}

static int card_info(nv_ioctl_card_info_t *info, size_t count) {
    memset(info, 0, count * sizeof(*info));
    if (count < nvidia_gpu_count)
        return -E_INVAL;
    for (size_t index = 0; index < nvidia_gpu_count; ++index) {
        nv_state_t *nv = &nvidia_gpus[index]->nv;
        info[index] = (nv_ioctl_card_info_t){
            .valid = NV_TRUE,
            .pci_info = {.domain = nv->pci_info.domain,
                         .bus = nv->pci_info.bus,
                         .slot = nv->pci_info.slot,
                         .vendor_id = nv->pci_info.vendor_id,
                         .device_id = nv->pci_info.device_id},
            .gpu_id = nv->gpu_id,
            .interrupt_line = (NvU16)nv->interrupt_line,
            .reg_address = nv->regs->cpu_address,
            .reg_size = nv->regs->size,
            .fb_address = nv->fb->cpu_address,
            .fb_size = nv->fb->size,
            .minor_number = (NvU32)index};
    }
    return 0;
}

static int attach_gpus(struct nv_file *nvfile, const NvU32 *ids, size_t count) {
    if (count == 0 || nvfile->attached_count != 0)
        return -E_INVAL;
    nvfile->attached = umalloc(count * sizeof(*ids));
    if (nvfile->attached == NULL)
        return -E_NOMEM;
    memcpy(nvfile->attached, ids, count * sizeof(*ids));
    nvfile->attached_count = count;
    for (size_t index = 0; index < count; ++index) {
        if (ids[index] == 0 || device_get(ids[index]) == 0)
            continue;
        while (index-- != 0)
            if (ids[index] != 0)
                device_put(ids[index]);
        ufree(nvfile->attached);
        nvfile->attached = NULL;
        nvfile->attached_count = 0;
        return -E_INVAL;
    }
    return 0;
}

/* Userspace's memory block size, set once through the control file. */
static NvU64 numa_memblock_size;

static int rm_command(struct nv_file *nvfile, uint32_t command, void *argument,
                      size_t size) {
    nv_state_t *nv = nvfile->nv;
    bool control = nvfile->device == NULL;
    switch (command) {
    case NV_ESC_WAIT_OPEN_COMPLETE: {
        nv_ioctl_wait_open_complete_t *params = argument;
        if (size < sizeof(*params))
            return -E_INVAL;
        params->rc = nvfile->open_rc;
        params->adapterStatus = nvfile->adapter_status;
        return 0;
    }
    case NV_ESC_QUERY_DEVICE_INTR: {
        nv_ioctl_query_device_intr_t *query = argument;
        if (control || size < sizeof(*query) || nv->regs->map == NULL)
            return -E_INVAL;
        query->intrStatus = nv->regs->map[NV_RM_DEVICE_INTR_ADDRESS >> 2];
        query->status = NV_OK;
        return 0;
    }
    case NV_ESC_CARD_INFO:
        if (!control)
            return -E_INVAL;
        return card_info(argument, size / sizeof(nv_ioctl_card_info_t));
    case NV_ESC_ATTACH_GPUS_TO_FD:
        if (!control)
            return -E_INVAL;
        return attach_gpus(nvfile, argument, size / sizeof(NvU32));
    case NV_ESC_CHECK_VERSION_STR:
        if (!control)
            return -E_INVAL;
        return rm_perform_version_check(nvfile->stack, argument, (NvU32)size) ==
                       NV_OK
                   ? 0
                   : -E_INVAL;
    case NV_ESC_SYS_PARAMS: {
        const nv_ioctl_sys_params_t *params = argument;
        if (!control || size < sizeof(*params))
            return -E_INVAL;
        if (numa_memblock_size == 0)
            numa_memblock_size = params->memblock_size;
        return numa_memblock_size == params->memblock_size ? 0 : -E_BUSY;
    }
    /* Asked of every GPU userspace opens; NUMA is off, as on Linux for any
     * GPU whose memory is not onlined as system memory. */
    case NV_ESC_NUMA_INFO: {
        nv_ioctl_numa_info_t *params = argument;
        if (control || size < sizeof(*params))
            return -E_INVAL;
        if (rm_get_gpu_numa_info(nvfile->stack, nv, params) != NV_OK)
            return -E_BUSY;
        params->status = NV_IOCTL_NUMA_STATUS_DISABLED;
        params->use_auto_online = NV_FALSE;
        params->memblock_size = numa_memblock_size;
        return 0;
    }
    case NV_ESC_SET_NUMA_STATUS:
        return -E_INVAL;
    case NV_ESC_EXPORT_TO_DMABUF_FD: {
        nv_ioctl_export_to_dma_buf_fd_t *params = argument;
        if (control || size < sizeof(*params))
            return -E_INVAL;
        params->status = NV_ERR_NOT_SUPPORTED;
        return 0;
    }
    default:
        return rm_ioctl(nvfile->stack, nv, &nvfile->nvfp, command, argument,
                        (NvU32)size) == NV_OK
                   ? 0
                   : -E_INVAL;
    }
}

/* The first failure of each escape, so a client that gives up says why. */
static int report_escape(const struct nv_file *nvfile, uint32_t command,
                         int result) {
    static uint64_t reported[4];
    if (result == 0 || command >= 256U ||
        (reported[command / 64U] & (UINT64_C(1) << (command % 64U))) != 0)
        return result;
    reported[command / 64U] |= UINT64_C(1) << (command % 64U);
    (void)nv_printf(NV_DBG_ERRORS, "NVRM: escape 0x%x on %s failed (%d)\n",
                    command, nvfile->device == NULL ? "nvidiactl" : "nvidia",
                    result);
    return result;
}

static int64_t rm_file_ioctl(struct nv_file *nvfile, uint64_t request,
                             void *argument, size_t size) {
    if (IOC_TYPE(request) != NV_IOCTL_MAGIC)
        return -E_NOTTY;
    if (nvfile->device != NULL && !nvfile->adapter_open &&
        IOC_NR(request) != NV_ESC_WAIT_OPEN_COMPLETE)
        return -E_IO;
    uint32_t command = IOC_NR(request);
    if (command != NV_ESC_IOCTL_XFER_CMD)
        return report_escape(nvfile, command,
                             rm_command(nvfile, command, argument, size));
    nv_ioctl_xfer_t xfer;
    if (size < sizeof(xfer))
        return -E_INVAL;
    memcpy(&xfer, argument, sizeof(xfer));
    if (xfer.size == 0 || xfer.size > NV_ABSOLUTE_MAX_IOCTL_SIZE)
        return -E_INVAL;
    void *copy = umalloc(xfer.size);
    if (copy == NULL)
        return -E_NOMEM;
    uint64_t pointer = (uint64_t)(uintptr_t)NvP64_VALUE(xfer.ptr);
    int result =
        cdev_copy_in(copy, pointer, xfer.size) == AETHER_OK ? 0 : -E_FAULT;
    if (result == 0)
        result = report_escape(nvfile, xfer.cmd,
                               rm_command(nvfile, xfer.cmd, copy, xfer.size));
    if (result != -E_FAULT &&
        cdev_copy_out(pointer, copy, xfer.size) != AETHER_OK)
        result = -E_FAULT;
    ufree(copy);
    return result;
}

static int64_t modeset_ioctl(struct modeset_file *modeset, uint64_t request,
                             void *argument, size_t size) {
    if (IOC_NR(request) != NVKMS_IOCTL_CMD ||
        IOC_TYPE(request) != NVKMS_IOCTL_MAGIC ||
        size != sizeof(struct NvKmsIoctlParams))
        return -E_NOTTY;
    struct NvKmsIoctlParams params;
    memcpy(&params, argument, sizeof(params));
    return nvidia_kms_ioctl_user(modeset->open, params.cmd, params.address,
                                 params.size)
               ? 0
               : -E_PERM;
}

static int64_t chardev_ioctl(void *opaque, struct cdev_file *file,
                             uint64_t request, void *argument, size_t size) {
    (void)file;
    struct file_private *private = opaque;
    if (private->minor == NV_MINOR_DEVICE_NUMBER_MODESET_DEVICE)
        return modeset_ioctl(private->modeset, request, argument, size);
    return rm_file_ioctl(private->nv, request, argument, size);
}

static uint32_t slice_cache(NvU32 caching) {
    switch (caching) {
    case NV_MEMORY_WRITECOMBINED:
        return AETHER_SLICE_WRITE_COMBINE;
    case NV_MEMORY_CACHED:
    case NV_MEMORY_WRITEBACK:
        return AETHER_SLICE_DEFAULT;
    default:
        return AETHER_SLICE_UNCACHED;
    }
}

/* Device files map BAR ranges, the control file maps sysmem pages. */
static int chardev_mmap(void *opaque, struct cdev_file *file, uint64_t offset,
                        uint64_t length, uint32_t protections,
                        struct cdev_mapping *mapping) {
    (void)file;
    (void)protections;
    struct file_private *private = opaque;
    if (private->minor == NV_MINOR_DEVICE_NUMBER_MODESET_DEVICE)
        return AETHER_NOT_SUPPORTED;
    struct nv_file *nvfile = private->nv;
    ulock_lock(&nvfile->lock);
    struct mapping_context context = nvfile->mapping;
    ulock_unlock(&nvfile->lock);
    if (!context.valid || offset != 0)
        return AETHER_INVALID;
    nv_state_t *nv = nvfile->nv;
    if (nvfile->device == NULL) {
        mapping->ranges = ucalloc(1, sizeof(*mapping->ranges));
        if (mapping->ranges == NULL)
            return AETHER_NO_MEMORY;
        int result = nvidia_memory_slice(context.alloc, context.page_index,
                                         length, &mapping->ranges[0].memory);
        if (result != AETHER_OK)
            return result;
        mapping->ranges[0].length = length;
        mapping->count = 1;
        return AETHER_OK;
    }
    if (length != memareaSize(context.area) || context.area.numRanges == 0)
        return AETHER_INVALID;
    uint32_t cache = AETHER_SLICE_UNCACHED;
    if (IS_FB_OFFSET(nv, context.access_start, context.access_size) &&
        !IS_UD_OFFSET(nv, context.access_start, context.access_size))
        cache = slice_cache(context.caching);
    mapping->ranges = ucalloc(context.area.numRanges, sizeof(*mapping->ranges));
    if (mapping->ranges == NULL)
        return AETHER_NO_MEMORY;
    for (NvU64 index = 0; index < context.area.numRanges; ++index) {
        const MemoryRange *range = &context.area.pRanges[index];
        int result = nvidia_bus_slice(range->start, range->size, cache,
                                      &mapping->ranges[index].memory);
        if (result != AETHER_OK)
            return result;
        mapping->ranges[index].length = range->size;
        mapping->count = (size_t)index + 1U;
    }
    return AETHER_OK;
}

static void rm_close(struct nv_file *nvfile) {
    rm_cleanup_file_private(nvfile->stack, nvfile->nv, &nvfile->nvfp);
    ufree(nvfile->mapping.area.pRanges);
    while (nvfile->head != NULL) {
        struct event_node *node = nvfile->head;
        nvfile->head = node->next;
        ufree(node);
    }
    for (size_t index = 0; index < nvfile->attached_count; ++index)
        if (nvfile->attached[index] != 0)
            device_put(nvfile->attached[index]);
    ufree(nvfile->attached);
    if (nvfile->device != NULL) {
        if (nvfile->adapter_open)
            nvidia_adapter_close(nvfile->device);
        nvidia_rm_put(nvfile->device);
    } else {
        ulock_lock(&control_lock);
        if (--control_users == 0)
            nvfile->nv->flags &= ~NV_FLAG_INITIALIZED;
        ulock_unlock(&control_lock);
    }
    ufree(nvfile->stack);
    ufree(nvfile);
}

static void chardev_close(void *opaque, struct cdev_file *file) {
    (void)file;
    struct file_private *private = opaque;
    if (private->minor == NV_MINOR_DEVICE_NUMBER_MODESET_DEVICE) {
        nvidia_kms_close_user(private->modeset->open);
        ufree(private->modeset);
        nvidia_kms_put();
    } else {
        rm_close(private->nv);
    }
    ufree(private);
}

const struct cdev_ops nvidia_chardev_ops = {.nodes = nodes,
                                            .open = chardev_open,
                                            .ioctl = chardev_ioctl,
                                            .mmap = chardev_mmap,
                                            .close = chardev_close};

void nvidia_modeset_ready(struct cdev_file *file, bool available) {
    cdev_file_ready(file, available ? AETHER_CDEV_READABLE : 0,
                    available ? 0 : AETHER_CDEV_READABLE);
}

/* The RM file interface of nv.h, over the files above. */

nv_file_private_t *NV_API_CALL nv_get_file_private(NvS32 fd, NvBool ctl,
                                                   void **os_private) {
    /* DRM requests name RM files too, so look on major 195 explicitly. */
    struct cdev_file *file = cdev_file_from_fd_of(fd, NV_MAJOR_DEVICE_NUMBER);
    if (file == NULL)
        return NULL;
    struct file_private *private = cdev_file_private(file);
    uint32_t minor = cdev_file_minor(file);
    bool matches = ctl ? minor == NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE
                       : minor < nvidia_gpu_count;
    if (!matches || private == NULL) {
        cdev_file_put(file);
        return NULL;
    }
    *os_private = file;
    return &private->nv->nvfp;
}

bool nvidia_fd_is_chardev(int fd) {
    struct cdev_file *file = cdev_file_from_fd_of(fd, NV_MAJOR_DEVICE_NUMBER);
    if (file == NULL)
        return false;
    cdev_file_put(file);
    return true;
}

void NV_API_CALL nv_put_file_private(void *os_private) {
    cdev_file_put(os_private);
}

NV_STATUS NV_API_CALL nv_add_mapping_context_to_file(
    nv_state_t *nv, nv_usermap_access_params_t *nvuap, NvU32 prot, void *alloc,
    NvU64 page_index, NvU32 fd) {
    void *os_private = NULL;
    nv_file_private_t *nvfp =
        nv_get_file_private((NvS32)fd, NV_IS_CTL_DEVICE(nv), &os_private);
    if (nvfp == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    struct nv_file *nvfile = file_of(nvfp);
    struct mapping_context context = {
        .valid = true, .prot = prot, .caching = nvuap->caching};
    NV_STATUS status = NV_OK;
    if (NV_IS_CTL_DEVICE(nv)) {
        context.alloc = alloc;
        context.page_index = page_index;
    } else if (nvfile->nv != nv) {
        status = NV_ERR_INVALID_ARGUMENT;
    } else {
        size_t bytes = sizeof(MemoryRange) * nvuap->memArea.numRanges;
        context.area.pRanges = bytes != 0 ? umalloc(bytes) : NULL;
        if (context.area.pRanges == NULL) {
            status = NV_ERR_NO_MEMORY;
        } else {
            memcpy(context.area.pRanges, nvuap->memArea.pRanges, bytes);
            context.area.numRanges = nvuap->memArea.numRanges;
            context.access_start = nvuap->access_start;
            context.access_size = nvuap->access_size;
        }
    }
    if (status == NV_OK) {
        ulock_lock(&nvfile->lock);
        if (nvfile->mapping.valid)
            status = NV_ERR_STATE_IN_USE;
        else
            nvfile->mapping = context;
        ulock_unlock(&nvfile->lock);
        if (status != NV_OK)
            ufree(context.area.pRanges);
    }
    nv_put_file_private(os_private);
    return status;
}

void NV_API_CALL nv_post_event(nv_event_t *event, NvHandle handle, NvU32 index,
                               NvU32 info32, NvU16 info16, NvBool data_valid) {
    struct nv_file *nvfile = file_of(event->nvfp);
    struct event_node *node = NULL;
    if (data_valid) {
        node = ucalloc(1, sizeof(*node));
        if (node == NULL)
            return;
        node->event = *event;
        node->event.hObject = handle;
        node->event.index = index;
        node->event.info32 = info32;
        node->event.info16 = info16;
    }
    ulock_lock(&nvfile->lock);
    if (node != NULL) {
        if (nvfile->tail != NULL)
            nvfile->tail->next = node;
        else
            nvfile->head = node;
        nvfile->tail = node;
    }
    ulock_unlock(&nvfile->lock);
    cdev_file_ready(nvfile->cdev,
                    node != NULL ? AETHER_CDEV_READABLE : AETHER_CDEV_PULSE, 0);
}

int NV_API_CALL nv_get_event(nv_file_private_t *nvfp, nv_event_t *event,
                             NvU32 *pending) {
    struct nv_file *nvfile = file_of(nvfp);
    ulock_lock(&nvfile->lock);
    struct event_node *node = nvfile->head;
    if (node != NULL) {
        nvfile->head = node->next;
        if (nvfile->head == NULL)
            nvfile->tail = NULL;
        *event = node->event;
        *pending = nvfile->head != NULL;
    }
    bool empty = nvfile->head == NULL;
    ulock_unlock(&nvfile->lock);
    if (empty)
        cdev_file_ready(nvfile->cdev, 0, AETHER_CDEV_READABLE);
    ufree(node);
    return node != NULL ? NV_OK : NV_ERR_GENERIC;
}

NvU32 NV_API_CALL nv_get_dev_minor(nv_state_t *nv) {
    for (size_t index = 0; index < nvidia_gpu_count; ++index)
        if (&nvidia_gpus[index]->nv == nv)
            return (NvU32)index;
    return NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE;
}
