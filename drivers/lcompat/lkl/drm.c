#include "drm.h"
#include "fbdev.h"
#include "host-thread.h"
#include "native.h"
#include "pci-host.h"
#include <aether/ambus.h>
#include <aether/display.h>
#include <aether/lock.h>
#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <cdev-server.h>
#include <drm-display.h>
#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/close_range.h>
#include <linux/sync_file.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>

struct card {
    struct card *next;
    const struct aether_cdev_node *nodes;
    size_t node_count;
    bool stable_mappings;
    uint32_t major;
    struct lcompat_pci *pci;
    uint32_t number;
    size_t page;
    char *primary, *render;
    const struct lcompat_drm_sync_ioctl *sync_ioctls;
    size_t sync_ioctl_count;
};

struct open_file {
    struct card *card;
    int fd;
    struct lkl_gpu_file reference;
    struct lkl_gpu_watch watch;
};

struct lease {
    struct lease *next;
    struct lkl_gpu_map map;
    aether_handle_t view;
    uint64_t bytes;
    uint32_t identifier;
    size_t holds;
};

static struct ulock lease_lock = ULOCK_INITIALIZER;
static struct lease *leases;
static uint32_t next_identifier;

struct output_fence {
    struct output_fence *next;
    uintptr_t address;
    int fd;
};

struct transfer {
    uintptr_t pointer;
    size_t size;
    void *buffer;
    struct output_fence *outputs;
};
static struct card *providers;
static struct ulock providers_lock = ULOCK_INITIALIZER;

static int client_file(int fd, struct lkl_gpu_file **reference, void **guard) {
    if (!aether_lkl_thread_context())
        return 0;
    *reference = NULL;
    ulock_lock(&providers_lock);
    struct card *card = providers;
    ulock_unlock(&providers_lock);
    for (; card; card = card->next) {
        struct cdev_file *client = cdev_file_from_fd_of(fd, card->major);
        if (!client)
            continue;
        struct open_file *file = cdev_file_private(client);
        *guard = client;
        *reference = &file->reference;
        break;
    }
    return 1;
}

static void put_client(void *guard) { cdev_file_put(guard); }

static int next_client_fd(unsigned int first) {
    return aether_lkl_thread_context() ? cdev_next_fd(first) : -LKL_ENOSYS;
}

static void add_provider(struct card *card) {
    ulock_lock(&providers_lock);
    card->next = providers;
    providers = card;
    ulock_unlock(&providers_lock);
}

static unsigned long user_copy(void *to, const void *from, unsigned long length,
                               int write) {
    struct transfer *remote = aether_lkl_thread_context();
    if (!remote) {
        memcpy(to, from, length);
        return 0;
    }
    uintptr_t address = (uintptr_t)(write ? to : from);
    uintptr_t offset = address - remote->pointer;
    if (address >= remote->pointer && offset <= remote->size &&
        length <= remote->size - offset) {
        char *local = (char *)remote->buffer + offset;
        if (write)
            memcpy(local, from, length);
        else
            memcpy(to, local, length);
        return 0;
    }
    int status = write ? cdev_copy_out(address, from, length)
                       : cdev_copy_in(to, address, length);
    return status == AETHER_OK ? 0 : length;
}

static long gpu(unsigned op, int fd, unsigned long id, size_t size, void *map) {
    long args[6] = {(long)op, fd, (long)id, (long)size, (long)map, 0};
    return lkl_syscall(__lkl__NR_lkl_gpu, args);
}

struct shared_file {
    struct shared_file *next;
    struct lkl_gpu_file file;
    aether_handle_t state;
    size_t page;
    bool publishing;
};
static struct ulock shared_lock = ULOCK_INITIALIZER;
static struct shared_file *shared_files;

static void signal_file(void *cookie, int error) {
    struct shared_file *entry = cookie;
    int64_t address = aether_map_any(0, entry->state, 0, entry->page,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0)
        return;
    struct aether_posix_poll_state *state = (void *)(uintptr_t)address;
    __atomic_store_n(&state->events,
                     AETHER_POSIX_POLL_READABLE |
                         (error < 0 ? AETHER_POSIX_POLL_ERROR : 0),
                     __ATOMIC_RELEASE);
    __atomic_add_fetch(&state->read_sequence, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&state->sequence, 1, __ATOMIC_RELEASE);
    (void)aether_futex_wake(&state->sequence, UINT32_MAX);
    (void)aether_unmap(0, (uintptr_t)state, entry->page);
}

static void drop_file(struct shared_file *entry) {
    if (entry->file.registration)
        (void)gpu(LKL_GPU_FILE_RELEASE, 0, 0, 0, &entry->file);
    if (entry->state)
        (void)aether_destroy_handle(entry->state);
    ufree(entry);
}

static void reap_files(void) {
    struct shared_file *retired = NULL;
    ulock_lock(&shared_lock);
    struct shared_file **link = &shared_files;
    while (*link) {
        struct shared_file *entry = *link;
        if (!entry->publishing && aether_memory_busy(entry->state) == 0) {
            *link = entry->next;
            entry->next = retired;
            retired = entry;
        } else {
            link = &entry->next;
        }
    }
    ulock_unlock(&shared_lock);
    while (retired) {
        struct shared_file *next = retired->next;
        drop_file(retired);
        retired = next;
    }
}

/* Consume a descriptor from this worker's LKL file table. The status memory
 * follows dup, fork and SCM_RIGHTS through the POSIX open file description. */
static int export_sync_fd(int linux_fd, size_t page, int *fd) {
    struct shared_file *entry = ucalloc(1, sizeof(*entry));
    int result = -ENOMEM;
    if (entry) {
        int64_t state =
            aether_memory_create(page, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (state >= 0) {
            entry->state = (aether_handle_t)state;
            entry->page = page;
            entry->file.cookie = entry;
            entry->file.signal = signal_file;
            result =
                (int)gpu(LKL_GPU_FILE_RETAIN, linux_fd, 0, 0, &entry->file);
        }
    }
    (void)lkl_sys_close(linux_fd);
    if (!entry)
        return result;
    if (result) {
        drop_file(entry);
        return result;
    }
    ulock_lock(&shared_lock);
    entry->publishing = true;
    entry->next = shared_files;
    shared_files = entry;
    ulock_unlock(&shared_lock);
    result = cdev_fd_export_sync(entry->state, page, fd);
    ulock_lock(&shared_lock);
    entry->publishing = false;
    ulock_unlock(&shared_lock);
    return result == AETHER_OK ? 0 : -EIO;
}

static struct lkl_gpu_file *acquire_file(int fd, unsigned long *guard) {
    aether_handle_t state = 0;
    int status = cdev_fd_sync_memory(fd, &state);
    if (status != AETHER_OK) {
        if (fd >= 0)
            lcompat_log("lcompat DRM: sync_file fd=%d lookup failed (%d)\n", fd,
                        status);
        return NULL;
    }
    ulock_lock(&shared_lock);
    struct lkl_gpu_file *file = NULL;
    for (struct shared_file *entry = shared_files; entry; entry = entry->next) {
        if (aether_memory_same(state, entry->state) == 1) {
            file = &entry->file;
            break;
        }
    }
    ulock_unlock(&shared_lock);
    if (file)
        *guard = state;
    else {
        lcompat_log("lcompat DRM: sync_file fd=%d has no retained LKL file\n",
                    fd);
        (void)aether_destroy_handle(state);
    }
    return file;
}

static void release_file(unsigned long guard) {
    (void)aether_destroy_handle(guard);
}

struct eventfd_registration {
    struct lkl_gpu_eventfd notifier;
    struct eventfd_registration *next;
    struct aether_cdev_eventfd *state;
};

static _Atomic(struct eventfd_registration *) retired_eventfds;

static void signal_eventfd(struct lkl_gpu_eventfd *notifier) {
    struct eventfd_registration *entry =
        (struct eventfd_registration *)notifier;
    struct aether_cdev_eventfd *state = entry->state;
    uint64_t count = atomic_load_explicit(&state->count, memory_order_relaxed);
    do {
        if (count == UINT64_MAX - 1)
            return;
    } while (!atomic_compare_exchange_weak_explicit(
        &state->count, &count, count + 1, memory_order_release,
        memory_order_relaxed));
    atomic_fetch_add_explicit(&state->sequence, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)&state->sequence, UINT32_MAX);
}

/* DRM may release the registration under a fence or syncobj spinlock. */
static void release_eventfd(struct lkl_gpu_eventfd *notifier) {
    struct eventfd_registration *entry =
        (struct eventfd_registration *)notifier;
    entry->next = atomic_load_explicit(&retired_eventfds, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(
        &retired_eventfds, &entry->next, entry, memory_order_release,
        memory_order_relaxed))
        ;
}

static void reap_eventfds(void) {
    struct eventfd_registration *entry =
        atomic_exchange_explicit(&retired_eventfds, NULL, memory_order_acquire);
    while (entry) {
        struct eventfd_registration *next = entry->next;
        (void)aether_unmap(0, (uintptr_t)entry->state, AETHER_PAGE_SIZE);
        ufree(entry);
        entry = next;
    }
}

static int get_eventfd(int fd, struct lkl_gpu_eventfd **notifier) {
    if (!aether_lkl_thread_context())
        return 0;
    aether_handle_t memory = 0;
    int status = cdev_fd_eventfd_memory(fd, &memory);
    if (status != AETHER_OK) {
        switch (status) {
        case AETHER_BAD_HANDLE:
            return -LKL_EBADF;
        case AETHER_NO_MEMORY:
            return -LKL_ENOMEM;
        case AETHER_NOT_SUPPORTED:
            return -LKL_EOPNOTSUPP;
        default:
            return -LKL_EINVAL;
        }
    }
    struct eventfd_registration *entry = umalloc(sizeof(*entry));
    if (!entry) {
        (void)aether_destroy_handle(memory);
        return -LKL_ENOMEM;
    }
    int64_t address = aether_map_any(0, memory, 0, AETHER_PAGE_SIZE,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    (void)aether_destroy_handle(memory);
    if (address < 0) {
        ufree(entry);
        return address == AETHER_NO_MEMORY ? -LKL_ENOMEM : -LKL_EINVAL;
    }
    entry->state = (void *)(uintptr_t)address;
    entry->notifier = (struct lkl_gpu_eventfd){
        .signal = signal_eventfd,
        .release = release_eventfd,
    };
    *notifier = &entry->notifier;
    return 0;
}

static int import_sync_fd(int fd) {
    unsigned long guard;
    struct lkl_gpu_file *file = acquire_file(fd, &guard);
    if (!file)
        return -EINVAL;
    long result = gpu(LKL_GPU_FILE_INSTALL, 0, 0, 0, file);
    release_file(guard);
    return (int)result;
}

static const char *sync_driver;
static const struct lcompat_drm_sync_ioctl *driver_sync_ioctls;
static size_t driver_sync_ioctl_count;

void lcompat_drm_set_sync_ioctls(const char *driver,
                                 const struct lcompat_drm_sync_ioctl *ioctls,
                                 size_t count) {
    sync_driver = driver;
    driver_sync_ioctls = ioctls;
    driver_sync_ioctl_count = count;
}

/* These ioctls have one fd in an otherwise flat UAPI structure. */
static int sync_ioctl(struct open_file *file, unsigned long request, void *args,
                      int *fd, bool export_fd) {
    if (export_fd) {
        int ret = (int)lkl_sys_ioctl(file->fd, request, (long)args);
        return ret ? ret : export_sync_fd(*fd, file->card->page, fd);
    }
    int original = *fd;
    int imported = import_sync_fd(original);
    if (imported < 0)
        return imported;
    *fd = imported;
    int ret = (int)lkl_sys_ioctl(file->fd, request, (long)args);
    (void)lkl_sys_close(imported);
    *fd = original;
    if (ret)
        lcompat_log("lcompat DRM: import fd=%d ioctl=%#lx returned %d\n",
                    original, request, ret);
    return ret;
}

static int64_t sync_file_ioctl(void *private, int fd, uint64_t request,
                               void *argument, size_t size) {
    const struct open_file *file = private;
    if (request != SYNC_IOC_MERGE || size != sizeof(struct sync_merge_data))
        return -ENOTTY;
    struct sync_merge_data data;
    memcpy(&data, argument, sizeof(data));
    if (data.flags || data.pad)
        return -EINVAL;

    int first = import_sync_fd(fd);
    if (first < 0)
        return first;
    int original_fd2 = data.fd2;
    int second = import_sync_fd(original_fd2);
    int result = second == -EINVAL ? -ENOENT : second;
    if (second >= 0) {
        data.fd2 = second;
        result = (int)lkl_sys_ioctl(first, request, (long)&data);
        (void)lkl_sys_close(second);
    }
    (void)lkl_sys_close(first);
    if (result)
        return result;
    result = export_sync_fd(data.fence, file->card->page, &data.fence);
    if (!result) {
        data.fd2 = original_fd2;
        memcpy(argument, &data, sizeof(data));
    }
    return result;
}

static void *reserve_output(unsigned long address, int fd) {
    struct transfer *remote = aether_lkl_thread_context();
    if (!remote)
        return NULL;
    struct output_fence *fence = umalloc(sizeof(*fence));
    if (fence) {
        *fence = (struct output_fence){remote->outputs, address, fd};
        remote->outputs = fence;
    }
    return fence;
}

static void cancel_output(void *slot) {
    struct transfer *remote = aether_lkl_thread_context();
    struct output_fence **link = &remote->outputs;
    while (*link && *link != slot)
        link = &(*link)->next;
    if (*link) {
        struct output_fence *fence = *link;
        *link = fence->next;
        ufree(fence);
    }
}

void lcompat_drm_uaccess(struct lkl_host_operations *operations) {
    static struct lkl_gpu_fd_ops fds = {.client_file = client_file,
                                        .next_client_fd = next_client_fd,
                                        .put_client = put_client,
                                        .acquire = acquire_file,
                                        .release = release_file,
                                        .get_eventfd = get_eventfd,
                                        .reserve_output = reserve_output,
                                        .cancel_output = cancel_output};
    operations->user_copy = user_copy;
    operations->gpu_fds = &fds;
}

static struct lease *lookup(aether_handle_t memory) {
    for (struct lease *l = leases; l; l = l->next)
        if (l->map.object && aether_memory_same(memory, l->view) == 1)
            return l;
    return NULL;
}

static uint32_t hold(aether_handle_t memory) {
    ulock_lock(&lease_lock);
    struct lease *l = lookup(memory);
    uint32_t id = 0;
    if (l && l->holds != SIZE_MAX) {
        ++l->holds;
        id = l->identifier;
    }
    ulock_unlock(&lease_lock);
    return id;
}

static void release(uint32_t identifier) {
    ulock_lock(&lease_lock);
    for (struct lease *l = leases; l; l = l->next)
        if (l->identifier == identifier && l->holds) {
            --l->holds;
            break;
        }
    ulock_unlock(&lease_lock);
}

/* The retained memory handle outlives file descriptors. Once only that
 * handle remains, every client mapping, queued transfer and child slice
 * has released the pinned pages. */
static void reap(void) {
    ulock_lock(&lease_lock);
    struct lease **link = &leases;
    while (*link) {
        struct lease *l = *link;
        if (!l->holds && aether_memory_busy(l->view) == 0 &&
            gpu(LKL_GPU_UNPIN, 0, 0, 0, &l->map) == 0) {
            *link = l->next;
            aether_destroy_handle(l->view);
            ufree(l);
        } else {
            link = &l->next;
        }
    }
    ulock_unlock(&lease_lock);
}

static int pin(struct open_file *file, unsigned op, uint64_t id, size_t length,
               uint32_t protections, aether_handle_t *memory, size_t *bytes) {
    struct lease *l = ucalloc(1, sizeof(*l));
    if (!l)
        return -ENOMEM;
    l->map.protections = protections;
    int error = (int)gpu(op, file->fd, id, length, &l->map);
    if (error)
        goto out;
    int64_t view = lcompat_pci_gather(
        file->card->pci, l->map.addresses, l->map.page_count, file->card->page,
        l->map.iomem, protections,
        l->map.cache == LKL_PROT_UNCACHED ? AETHER_SLICE_UNCACHED
        : (l->map.cache == LKL_PROT_WRITE_COMBINE ||
           (l->map.iomem && op != LKL_GPU_MAP_FILE))
            ? AETHER_SLICE_WRITE_COMBINE
            : AETHER_SLICE_DEFAULT);
    if (view < 0) {
        error = (int)view;
        goto unpin;
    }
    l->view = (aether_handle_t)view;
    struct aether_dma_info info;
    if (aether_dma_info(l->view, &info) != AETHER_OK) {
        error = -EIO;
        goto close;
    }
    l->bytes = info.size;
    ulock_lock(&lease_lock);
    struct lease *same = NULL;
    if (l->map.object) {
        for (same = leases; same; same = same->next)
            if (same->map.object == l->map.object &&
                same->map.protections == protections)
                break;
    }
    int64_t copy = aether_duplicate_handle(
        same ? same->view : l->view, 0,
        AETHER_RIGHT_READ |
            ((protections & AETHER_PROT_WRITE) ? AETHER_RIGHT_WRITE : 0) |
            AETHER_RIGHT_MAP | AETHER_RIGHT_INSPECT | AETHER_RIGHT_TRANSFER |
            AETHER_RIGHT_DUPLICATE);
    if (copy >= 0) {
        *bytes = info.size;
        *memory = (aether_handle_t)copy;
        if (!same) {
            do {
                ++next_identifier;
                bool taken = false;
                for (struct lease *p = leases; p; p = p->next)
                    if (p->identifier == next_identifier) {
                        taken = true;
                        break;
                    }
                if (!taken && next_identifier)
                    break;
            } while (true);
            l->identifier = next_identifier;
            l->next = leases;
            leases = l;
        }
    }
    ulock_unlock(&lease_lock);
    if (copy >= 0 && !same)
        return 0;
    error = copy < 0 ? -ENOMEM : 0;
close:
    aether_destroy_handle(l->view);
unpin:
    (void)gpu(LKL_GPU_UNPIN, 0, 0, 0, &l->map);
out:
    ufree(l);
    return error;
}

static int import(struct open_file *f, struct drm_prime_handle *p) {
    aether_handle_t mem = 0;
    uint64_t size;
    if (cdev_fd_memory(p->fd, &mem, &size) != AETHER_OK)
        return -EBADF;
    long result = -EINVAL;
    ulock_lock(&lease_lock);
    struct lease *l = lookup(mem);
    if (l && l->bytes == size)
        result = gpu(LKL_GPU_IMPORT, f->fd, 0, 0, &l->map);
    ulock_unlock(&lease_lock);
    aether_destroy_handle(mem);
    if (result < 0)
        return (int)result;
    p->handle = (uint32_t)result;
    return 0;
}

static int64_t driver_ioctl(void *private, struct cdev_file *client,
                            uint64_t request, void *argument, size_t size) {
    struct open_file *f = private;
    if (f->card->nodes) {
        struct transfer transfer = {.pointer = cdev_ioctl_pointer(client),
                                    .size = size,
                                    .buffer = argument};
        aether_lkl_thread_set_context(&transfer);
        long ret = lkl_sys_ioctl(f->fd, request, transfer.pointer);
        aether_lkl_thread_set_context(NULL);
        return ret;
    }
    if (_IOC_TYPE(request) != DRM_IOCTL_BASE || size != _IOC_SIZE(request) ||
        request > UINT32_MAX)
        return -ENOTTY;
    unsigned nr = _IOC_NR(request);
    if (nr == _IOC_NR(DRM_IOCTL_PRIME_HANDLE_TO_FD) ||
        nr == _IOC_NR(DRM_IOCTL_PRIME_FD_TO_HANDLE)) {
        if (size != sizeof(struct drm_prime_handle) ||
            _IOC_DIR(request) != (_IOC_READ | _IOC_WRITE))
            return -EINVAL;
        struct drm_prime_handle *p = argument;
        if (request == DRM_IOCTL_PRIME_FD_TO_HANDLE)
            return import(f, p);
        if (p->flags & ~(DRM_CLOEXEC | DRM_RDWR))
            return -EINVAL;
        aether_handle_t memory;
        size_t bytes;
        int ret = pin(f, LKL_GPU_PIN_HANDLE, p->handle, 0,
                      AETHER_PROT_READ |
                          ((p->flags & DRM_RDWR) ? AETHER_PROT_WRITE : 0),
                      &memory, &bytes);
        if (ret)
            return ret;
        int status = cdev_fd_export(memory, bytes, p->flags, &p->fd);
        aether_destroy_handle(memory);
        return status == AETHER_OK ? 0 : -EIO;
    }
    if (nr == _IOC_NR(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD) ||
        nr == _IOC_NR(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE)) {
        struct drm_syncobj_handle args = {0};
        if (size <
                offsetof(struct drm_syncobj_handle, pad) + sizeof(args.pad) ||
            _IOC_DIR(request) != (_IOC_READ | _IOC_WRITE))
            return -EINVAL;
        size_t used = size < sizeof(args) ? size : sizeof(args);
        memcpy(&args, argument, used);
        bool output = nr == _IOC_NR(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD);
        int result = sync_ioctl(f,
                                output ? DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD
                                       : DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE,
                                &args, &args.fd, output);
        if (!result)
            memcpy(argument, &args, used);
        return result;
    }
    for (size_t i = 0; i < f->card->sync_ioctl_count; ++i) {
        const struct lcompat_drm_sync_ioctl *cmd = &f->card->sync_ioctls[i];
        if (nr != _IOC_NR(cmd->request))
            continue;
        if (_IOC_DIR(request) != _IOC_DIR(cmd->request) ||
            size < cmd->fd_offset + sizeof(int))
            return -EINVAL;
        /* Keep LKL descriptor numbers private while importing or exporting
         * them. The client can also write the cdev argument window. */
        char *args = umalloc(size);
        if (!args)
            return -ENOMEM;
        memcpy(args, argument, size);
        int ret = sync_ioctl(f, request, args, (int *)(args + cmd->fd_offset),
                             cmd->export_fd);
        if (!ret && (_IOC_DIR(request) & _IOC_READ))
            memcpy(argument, args, size);
        ufree(args);
        return ret;
    }
    if (nr == _IOC_NR(DRM_IOCTL_MODE_CREATE_LEASE))
        return -EOPNOTSUPP;
    struct transfer transfer = {.pointer = cdev_ioctl_pointer(client),
                                .size = size,
                                .buffer = argument};
    aether_lkl_thread_set_context(&transfer);
    long result = lkl_sys_ioctl(f->fd, request, transfer.pointer);
    aether_lkl_thread_set_context(NULL);
    while (transfer.outputs) {
        struct output_fence *fence = transfer.outputs;
        transfer.outputs = fence->next;
        if (result >= 0) {
            int fd;
            result = export_sync_fd(fence->fd, f->card->page, &fd);
            if (!result &&
                cdev_copy_out(fence->address, &fd, sizeof(fd)) != AETHER_OK)
                result = -EFAULT;
        } else {
            (void)lkl_sys_close(fence->fd);
        }
        ufree(fence);
    }
    return result;
}

static int driver_mmap(void *private, struct cdev_file *client, uint64_t offset,
                       uint64_t length, uint32_t protections,
                       struct cdev_mapping *mapping) {
    (void)client;
    if (protections & ~(AETHER_PROT_READ | AETHER_PROT_WRITE))
        return AETHER_DENIED;
    struct open_file *f = private;
    if (f->card->nodes && !f->card->stable_mappings)
        return AETHER_NOT_SUPPORTED;
    struct cdev_range *range = ucalloc(1, sizeof(*range));
    if (!range)
        return AETHER_NO_MEMORY;
    size_t bytes;
    int error = pin(f, f->card->nodes ? LKL_GPU_MAP_FILE : LKL_GPU_PIN_OFFSET,
                    offset, length, protections, &range->memory, &bytes);
    if (error || length > bytes) {
        if (!error)
            aether_destroy_handle(range->memory);
        ufree(range);
        return error == -ENOMEM ? AETHER_NO_MEMORY : AETHER_INVALID;
    }
    range->length = length;
    mapping->ranges = range;
    mapping->count = 1;
    return AETHER_OK;
}

static void update_readable(void *cookie, int readable) {
    cdev_file_ready(cookie, readable ? AETHER_CDEV_READABLE : 0,
                    readable ? 0 : AETHER_CDEV_READABLE);
}

static int64_t driver_read(void *private, struct cdev_file *client, void *data,
                           size_t size) {
    (void)client;
    struct open_file *f = private;
    long n = gpu(LKL_GPU_READ_EVENTS, f->fd, (uintptr_t)data, size, &f->watch);
    return n == -LKL_EAGAIN ? 0 : n;
}

static int driver_open(void *context, struct cdev_file *client, uint32_t minor,
                       uint32_t flags, void **private) {
    struct card *card = context;
    const char *path = minor == card->number ? card->primary
                       : minor == card->number + AETHER_DRM_RENDER_BASE
                           ? card->render
                           : NULL;
    char node[sizeof("/dev/") + AETHER_CDEV_NAME_MAX];
    if (card->nodes) {
        path = NULL;
        for (size_t i = 0; i < card->node_count; i++)
            if (card->nodes[i].minor == minor) {
                usnprintf(node, sizeof(node), "/dev/%s", card->nodes[i].name);
                path = node;
                break;
            }
    }
    if (!path)
        return AETHER_NOT_FOUND;
    struct open_file *f = ucalloc(1, sizeof(*f));
    if (!f)
        return AETHER_NO_MEMORY;
    f->card = card;
    /* Nested descriptors in an ioctl belong to this client and must never
     * resolve to another file server thread's LKL descriptors. */
    long result = lkl_sys_close_range(0, ~0U, CLOSE_RANGE_UNSHARE);
    if (result < 0)
        goto fail;
    result = lkl_sys_open(path, (flags & O_ACCMODE) | LKL_O_NONBLOCK, 0);
    if (result < 0)
        goto fail;
    f->fd = (int)result;
    f->watch =
        (struct lkl_gpu_watch){.update = update_readable, .cookie = client};
    result = lkl_sys_setresuid(65534, 65534, 65534);
    if (!result)
        result = gpu(LKL_GPU_WATCH, f->fd, 0, 0, &f->watch);
    if (result) {
        lkl_sys_close(f->fd);
        goto fail;
    }
    result = gpu(LKL_GPU_FILE_RETAIN, f->fd, 0, 0, &f->reference);
    if (result) {
        (void)gpu(LKL_GPU_UNWATCH, f->fd, 0, 0, &f->watch);
        lkl_sys_close(f->fd);
        goto fail;
    }
    *private = f;
    return AETHER_OK;
fail:
    ufree(f);
    return result == -LKL_ENOMEM ? AETHER_NO_MEMORY : AETHER_NOT_SUPPORTED;
}

static void driver_close(void *private, struct cdev_file *client) {
    (void)client;
    struct open_file *f = private;
    (void)gpu(LKL_GPU_UNWATCH, f->fd, 0, 0, &f->watch);
    (void)gpu(LKL_GPU_FILE_RELEASE, 0, 0, 0, &f->reference);
    (void)lkl_sys_close(f->fd);
    ufree(f);
}

struct worker {
    void (*entry)(void *);
    void *argument;
};

static void launch(void *arg) {
    aether_lkl_thread_detach();
    struct worker w = *(struct worker *)arg;
    ufree(arg);
    w.entry(w.argument);
}

static int start(void (*entry)(void *), void *argument) {
    struct worker *w = umalloc(sizeof(*w));
    if (!w)
        return AETHER_NO_MEMORY;
    *w = (struct worker){entry, argument};
    if (!aether_lkl_thread_create(launch, w)) {
        ufree(w);
        return AETHER_NO_MEMORY;
    }
    return AETHER_OK;
}

static int nodes(void *ctx, struct aether_cdev_node **out, size_t *count) {
    struct card *card = ctx;
    *count = card->node_count;
    *out = NULL;
    if (*count) {
        *out = ucalloc(*count, sizeof(**out));
        if (!*out)
            return AETHER_NO_MEMORY;
        memcpy(*out, card->nodes, *count * sizeof(**out));
    }
    return AETHER_OK;
}

static int discover(struct card *card, unsigned int *primary_minor) {
    int result;
    struct lkl_dir *dir = lkl_opendir("/dev/dri", &result);
    if (!dir)
        return result;
    struct lkl_linux_dirent64 *entry;
    while ((entry = lkl_readdir(dir))) {
        const char *name = entry->d_name;
        size_t prefix;
        char **path;
        if (strlen(name) >= 4 && !memcmp(name, "card", 4)) {
            prefix = 4;
            path = &card->primary;
        } else if (strlen(name) >= 7 && !memcmp(name, "renderD", 7)) {
            prefix = 7;
            path = &card->render;
        } else {
            continue;
        }
        const char *end;
        uint32_t minor;
        if (!lcompat_decimal(name + prefix, &end, &minor) || *end)
            continue;
        if (*path) {
            result = -EEXIST;
            break;
        }
        size_t length = sizeof("/dev/dri/") + strlen(name);
        *path = umalloc(length);
        if (!*path) {
            result = -ENOMEM;
            break;
        }
        usnprintf(*path, length, "/dev/dri/%s", name);
        if (path == &card->primary)
            *primary_minor = minor;
    }
    if (!result)
        result = lkl_errdir(dir);
    lkl_closedir(dir);
    return result ? result : (card->primary && card->render ? 0 : -ENODEV);
}

static const struct cdev_ops ops = {.start_thread = start,
                                    .nodes = nodes,
                                    .open = driver_open,
                                    .ioctl = driver_ioctl,
                                    .fd_ioctl = sync_file_ioctl,
                                    .mmap = driver_mmap,
                                    .read = driver_read,
                                    .close = driver_close};

int lcompat_cdev_publish(aether_handle_t bus, struct lcompat_pci *pci,
                         size_t page_size, struct aether_cdev_node *entries,
                         size_t count, bool stable_mappings) {
    struct card *card = ucalloc(1, sizeof(*card));
    if (!card)
        return -ENOMEM;
    *card = (struct card){.pci = pci,
                          .page = page_size,
                          .major = entries[0].major,
                          .nodes = entries,
                          .stable_mappings = stable_mappings,
                          .node_count = count};
    struct cdev_server *server;
    if (cdev_server_start(&server, bus, card->major, &ops, card) != AETHER_OK) {
        ufree(card);
        return -EIO;
    }
    add_provider(card);
    return 0;
}

int lcompat_drm_serve(aether_handle_t bus, struct lcompat_pci *pci,
                      size_t page_size) {
    static const struct drm_display_ops display = {.start = start,
                                                   .hold = hold,
                                                   .release = release,
                                                   .console =
                                                       lcompat_fbdev_console};
    struct card card = {
        .pci = pci, .page = page_size, .major = AETHER_MAJOR_DRM};
    const char *stage = "discover Linux DRM nodes";
    unsigned int primary_minor = 0;
    int result = discover(&card, &primary_minor);
    if (result)
        goto out;
    const struct aether_device_info *p = lcompat_pci_identity(pci);
    struct aether_display_identity identity = {
        .pci = 1,
        .vendor = p->pci_vendor,
        .device = p->pci_device,
        .bus = p->pci_bus,
        .segment = p->pci_segment,
        .slot = p->pci_slot,
        .function = p->pci_function,
        .subsystem_vendor = p->pci_subsystem_vendor,
        .subsystem_device = p->pci_subsystem_device};
    /* Opening and closing the primary node can acquire and release DRM
     * master. NVIDIA disables the outputs when it drops modeset ownership. */
    stage = "open Linux DRM render node";
    int fd = lkl_sys_open(card.render, LKL_O_RDWR, 0);
    if (fd < 0) {
        result = fd;
        goto out;
    }
    struct drm_version version = {.name = identity.name,
                                  .name_len = sizeof(identity.name) - 1,
                                  .desc = identity.description,
                                  .desc_len = sizeof(identity.description) - 1,
                                  .date = identity.date,
                                  .date_len = sizeof(identity.date) - 1};
    stage = "query DRM version";
    result = lkl_sys_ioctl(fd, DRM_IOCTL_VERSION, (long)&version);
    lkl_sys_close(fd);
    if (result)
        goto out;
    if (sync_driver && strlen(identity.name) == strlen(sync_driver) &&
        !memcmp(identity.name, sync_driver, strlen(sync_driver))) {
        card.sync_ioctls = driver_sync_ioctls;
        card.sync_ioctl_count = driver_sync_ioctl_count;
    }
    stage = "register Aether display";
    lcompat_fbdev_set_drm_minor(primary_minor);
    if (drm_display_publish(bus, &identity, &display, &card.number) !=
        AETHER_OK) {
        result = -EIO;
        goto out;
    }
    char name[AMBUS_NAME_SIZE];
    usnprintf(name, sizeof(name), AETHER_CDEV_PREFIX "%u/%u", AETHER_MAJOR_DRM,
              card.number);
    struct cdev_server *server;
    stage = "register Aether DRM character devices";
    if (cdev_server_start_named(&server, bus, name, AETHER_MAJOR_DRM, &ops,
                                &card) != AETHER_OK) {
        result = -EIO;
        goto out;
    }
    add_provider(&card);
    drm_display_ready();
    lcompat_log("%s: published /dev/dri/card%u and /dev/dri/renderD%u\n",
                identity.name, card.number,
                AETHER_DRM_RENDER_BASE + card.number);
    for (;;) {
        reap();
        reap_files();
        reap_eventfds();
        lcompat_delay(UINT64_C(100000000));
    }
out:
    lcompat_log("lcompat: %s failed (%d)", stage, result);
    ufree(card.primary);
    ufree(card.render);
    return result;
}
