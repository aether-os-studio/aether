// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#define LKL_GPU_FILE_IMPLEMENTATION
#include <asm/gpu-file.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <linux/syscalls.h>
#include <linux/vmalloc.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_gem.h>
#include <asm/host_ops.h>

#include "drm_internal.h"

/* Keep the driver's vmap alive while clients hold its backing capability. */
static long pin_object(struct drm_gem_object *obj, struct lkl_gpu_map *map) {
    struct iosys_map *view;
    unsigned long pages = obj->size >> PAGE_SHIFT, i, phys;
    int ret;
    if (!pages || !PAGE_ALIGNED(obj->size))
        return -EINVAL;
    view = kzalloc(sizeof(*view), GFP_KERNEL);
    if (!view)
        return -ENOMEM;
    ret = drm_gem_vmap(obj, view);
    if (ret)
        goto free;
    map->addresses = kvmalloc_array(pages, sizeof(*map->addresses), GFP_KERNEL);
    if (!map->addresses) {
        ret = -ENOMEM;
        goto unmap;
    }
    map->iomem = lkl_ops->iomem_physical &&
                 !lkl_ops->iomem_physical(view->vaddr, obj->size, &phys);
    for (i = 0; i < pages; i++) {
        void *addr = (char *)view->vaddr + (i << PAGE_SHIFT);
        if (map->iomem)
            map->addresses[i] = phys + (i << PAGE_SHIFT);
        else if (virt_addr_valid(addr))
            map->addresses[i] = virt_to_phys(addr);
        else if (is_vmalloc_addr(addr) && vmalloc_to_page(addr))
            map->addresses[i] = page_to_phys(vmalloc_to_page(addr));
        else {
            ret = -EFAULT;
            kvfree(map->addresses);
            goto unmap;
        }
    }
    map->mapping = view;
    map->object = obj;
    map->page_count = pages;
    return 0;
unmap:
    drm_gem_vunmap(obj, view);
free:
    kfree(view);
    return ret;
}

struct event_queue {
    struct list_head link;
    wait_queue_head_t *head;
    wait_queue_entry_t wait;
    struct lkl_gpu_watch *host;
};

struct event_watch {
    poll_table table;
    struct list_head queues;
    struct lkl_gpu_watch *host;
    int error;
};

static int notify_event(wait_queue_entry_t *wait, unsigned int mode, int sync,
                        void *key) {
    struct event_queue *queue = container_of(wait, struct event_queue, wait);
    if (!key || (key_to_poll(key) & (EPOLLIN | EPOLLERR | EPOLLHUP)))
        queue->host->update(queue->host->cookie, 1);
    return 0;
}

static void add_event_queue(struct file *file, wait_queue_head_t *head,
                            poll_table *table) {
    struct event_watch *event = container_of(table, struct event_watch, table);
    struct event_queue *queue = kzalloc(sizeof(*queue), GFP_KERNEL);
    if (!queue) {
        event->error = -ENOMEM;
        return;
    }
    queue->head = head;
    queue->host = event->host;
    init_waitqueue_func_entry(&queue->wait, notify_event);
    list_add(&queue->link, &event->queues);
    add_wait_queue(head, &queue->wait);
}

static int watch_events(unsigned int op, struct file *file,
                        struct lkl_gpu_watch *watch) {
    struct event_watch *event = watch ? watch->registration : NULL;
    struct event_queue *q, *next;
    int ret = 0;
    if (op == LKL_GPU_WATCH) {
        event = kzalloc(sizeof(*event), GFP_KERNEL);
        if (!event)
            return -ENOMEM;
        INIT_LIST_HEAD(&event->queues);
        event->host = watch;
        init_poll_funcptr(&event->table, add_event_queue);
        event->table._key = EPOLLIN | EPOLLHUP | EPOLLERR;
        vfs_poll(file, &event->table);
        ret = event->error;
        if (!ret) {
            watch->registration = event;
            return 0;
        }
    }
    list_for_each_entry_safe(q, next, &event->queues, link) {
        remove_wait_queue(q->head, &q->wait);
        list_del(&q->link);
        kfree(q);
    }
    kfree(event);
    watch->registration = NULL;
    return ret;
}

struct exported_file {
    struct file *file;
    struct dma_fence *fence;
    struct dma_fence_cb callback;
    struct lkl_gpu_file *host;
};

struct file *lkl_gpu_client_fget(unsigned int fd) {
    struct lkl_gpu_file *host = NULL;
    void *guard = NULL;
    struct lkl_gpu_fd_ops *ops = lkl_ops->gpu_fds;
    if (!ops || !ops->client_file || !ops->client_file(fd, &host, &guard))
        return fget(fd);
    if (!host)
        return NULL;
    struct exported_file *entry = host->registration;
    struct file *file = get_file(entry->file);
    ops->put_client(guard);
    return file;
}

int lkl_gpu_client_iterate_fd(struct files_struct *files, unsigned int first,
                              int (*visit)(const void *, struct file *,
                                           unsigned int),
                              const void *data) {
    struct lkl_gpu_fd_ops *ops = lkl_ops->gpu_fds;
    int fd = ops && ops->next_client_fd ? ops->next_client_fd(first) : -ENOSYS;
    if (fd == -ENOSYS)
        return iterate_fd(files, first, visit, data);
    while (fd >= 0) {
        struct file *file = lkl_gpu_client_fget(fd);
        if (file) {
            int ret = visit(data, file, fd);
            fput(file);
            if (ret)
                return ret;
        }
        fd = ops->next_client_fd((unsigned int)fd + 1);
    }
    return 0;
}

static void fence_signaled(struct dma_fence *fence, struct dma_fence_cb *cb) {
    struct exported_file *entry =
        container_of(cb, struct exported_file, callback);
    entry->host->signal(entry->host->cookie, fence->error);
}

struct dma_fence *lkl_gpu_input_fence(int fd) {
    unsigned long guard;
    struct lkl_gpu_file *host = lkl_ops->gpu_fds->acquire(fd, &guard);
    if (!host)
        return NULL;
    struct exported_file *entry = host->registration;
    struct dma_fence *fence = dma_fence_get(entry->fence);
    lkl_ops->gpu_fds->release(guard);
    return fence;
}

static int share_file(unsigned int op, unsigned int fd,
                      struct lkl_gpu_file *host) {
    struct exported_file *entry = host->registration;
    int ret;

    if (op == LKL_GPU_FILE_INSTALL)
        return receive_fd(entry->file, NULL, O_CLOEXEC);
    if (op == LKL_GPU_FILE_RELEASE) {
        if (entry->fence) {
            dma_fence_remove_callback(entry->fence, &entry->callback);
            dma_fence_put(entry->fence);
        }
        fput(entry->file);
        kfree(entry);
        host->registration = NULL;
        return 0;
    }
    entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry)
        return -ENOMEM;
    entry->file = fget(fd);
    if (!entry->file) {
        kfree(entry);
        return -EBADF;
    }
    entry->host = host;
    host->registration = entry;
    entry->fence = host->signal ? sync_file_get_fence(fd) : NULL;
    if (entry->fence) {
        ret = dma_fence_add_callback(entry->fence, &entry->callback,
                                     fence_signaled);
        if (ret == -ENOENT)
            host->signal(host->cookie, entry->fence->error);
        else if (ret) {
            dma_fence_put(entry->fence);
            fput(entry->file);
            kfree(entry);
            host->registration = NULL;
            return ret;
        }
    }
    return 0;
}

/* RM maps stable BAR or system pages for the life of this VMA. */
struct device_vma {
    struct mm_struct *mm;
    unsigned long start, length;
};

static long map_file(struct file *file, unsigned long offset,
                     unsigned long length, struct lkl_gpu_map *map) {
    unsigned long start, i, count = length >> PAGE_SHIFT;
    bool write = map->protections & PROT_WRITE;
    struct device_vma *hold;
    long ret = -ENOMEM;
    if (!count || !PAGE_ALIGNED(offset | length) || !current->mm)
        return -EINVAL;
    hold = kmalloc(sizeof(*hold), GFP_KERNEL);
    if (!hold)
        return -ENOMEM;
    map->addresses = kvmalloc_array(count, sizeof(*map->addresses), GFP_KERNEL);
    if (!map->addresses)
        goto free;
    start = vm_mmap(file, 0, length, map->protections,
                    MAP_SHARED | LKL_MAP_CLIENT, offset);
    if (IS_ERR_VALUE(start)) {
        ret = (long)start;
        goto free;
    }
    mmap_read_lock(current->mm);
    for (i = 0; i < count; i++) {
        unsigned long addr = start + (i << PAGE_SHIFT);
        struct follow_pfnmap_args args = {.vma = vma_lookup(current->mm, addr),
                                          .address = addr};
        bool unlocked = false;
        if (!args.vma) {
            ret = -EFAULT;
            break;
        }
        unsigned long pfn;
        pgprot_t pgprot;
        if ((args.vma->vm_flags & (VM_IO | VM_PFNMAP)) != 0) {
            ret = follow_pfnmap_start(&args);
            if (ret) {
                ret = fixup_user_fault(current->mm, addr,
                                       write ? FAULT_FLAG_WRITE : 0, &unlocked);
                if (ret)
                    break;
                args.vma = vma_lookup(current->mm, addr);
                if (!args.vma || (ret = follow_pfnmap_start(&args)) != 0) {
                    ret = -EFAULT;
                    break;
                }
            }
            pfn = args.pfn;
            pgprot = args.pgprot;
            if (write && !args.writable)
                ret = -EACCES;
            follow_pfnmap_end(&args);
            if (ret)
                break;
        } else if ((args.vma->vm_flags & (VM_SHARED | VM_MIXEDMAP)) ==
                   (VM_SHARED | VM_MIXEDMAP)) {
            /* RM inserts its system pages with vm_insert_page(). The
             * retained VMA holds those pages until the host view is gone. */
            struct page *page;
            long pages = get_user_pages(addr, 1, write ? FOLL_WRITE : 0, &page);
            if (pages != 1) {
                ret = pages < 0 ? pages : -EFAULT;
                break;
            }
            pfn = page_to_pfn(page);
            pgprot = args.vma->vm_page_prot;
            put_page(page);
        } else {
            ret = -EOPNOTSUPP;
            break;
        }
        /* RM may narrow the VMA permissions after inserting the PTEs. */
        if ((write && !(args.vma->vm_flags & VM_WRITE)) ||
            ((map->protections & PROT_READ) &&
             !(args.vma->vm_flags & VM_READ))) {
            ret = -EACCES;
            break;
        }
        bool io = !pfn_valid(pfn);
        unsigned long flags = pgprot_val(pgprot);
        unsigned int cache = flags & _PAGE_CACHE_UC   ? LKL_PROT_UNCACHED
                             : flags & _PAGE_CACHE_WC ? LKL_PROT_WRITE_COMBINE
                                                      : 0;
        if (i && (map->iomem != io || map->cache != cache)) {
            ret = -EOPNOTSUPP;
            break;
        }
        map->iomem = io;
        map->cache = cache;
        map->addresses[i] = pfn << PAGE_SHIFT;
        ret = 0;
    }
    mmap_read_unlock(current->mm);
    if (ret) {
        vm_munmap(start, length);
        goto free;
    }
    mmget(current->mm);
    *hold = (struct device_vma){current->mm, start, length};
    map->mapping = hold;
    map->page_count = count;
    return 0;
free:
    kvfree(map->addresses);
    kfree(hold);
    return ret;
}

static long fbdev_access(unsigned int minor_id, unsigned int fd,
                         const struct lkl_gpu_fbdev *write) {
    struct drm_minor *minor = drm_minor_acquire(&drm_minors_xa, minor_id);
    if (IS_ERR(minor))
        return PTR_ERR(minor);

    long ret = -EBUSY;
    if (!drm_master_internal_acquire(minor->dev))
        goto put;

    ret = 0;
    if (write) {
        for (unsigned long row = 0; row < write->rows; row++) {
            ssize_t count = ksys_pwrite64(
                fd, write->pixels + row * write->src_pitch, write->bytes,
                write->offset + row * write->dst_pitch);
            if (count != write->bytes) {
                ret = count < 0 ? count : -EIO;
                break;
            }
        }
    }
    drm_master_internal_release(minor->dev);
put:
    drm_minor_release(minor);
    return ret;
}

asmlinkage long sys_lkl_gpu(unsigned int op, unsigned int fd, unsigned long id,
                            unsigned long length, struct lkl_gpu_map *map);
asmlinkage long sys_lkl_gpu(unsigned int op, unsigned int fd, unsigned long id,
                            unsigned long length, struct lkl_gpu_map *map) {
    struct drm_gem_object *obj;
    struct drm_file *priv;
    struct file *file;
    long ret;

    if (op == LKL_GPU_FBDEV)
        return fbdev_access(id, fd, (struct lkl_gpu_fbdev *)map);
    if (op == LKL_GPU_READ_EVENTS) {
        struct lkl_gpu_watch *watch = (struct lkl_gpu_watch *)map;

        ret = ksys_read(fd, (char __user *)id, length);
        watch->update(watch->cookie, 0);
        /* Clear before sampling so a concurrent event cannot be lost. */
        file = fget(fd);
        if (file) {
            if (vfs_poll(file, NULL) & (EPOLLIN | EPOLLHUP | EPOLLERR))
                watch->update(watch->cookie, 1);
            fput(file);
        }
        return ret;
    }
    if (op == LKL_GPU_FILE_RETAIN || op == LKL_GPU_FILE_INSTALL ||
        op == LKL_GPU_FILE_RELEASE)
        return share_file(op, fd, (struct lkl_gpu_file *)map);
    if (op == LKL_GPU_UNPIN) {
        if (!map->object) {
            struct device_vma *hold = map->mapping;
            mmap_write_lock(hold->mm);
            ret = do_munmap(hold->mm, hold->start, hold->length, NULL);
            mmap_write_unlock(hold->mm);
            if (ret)
                return ret;
            mmput(hold->mm);
            kfree(hold);
            kvfree(map->addresses);
            return 0;
        }
        drm_gem_vunmap(map->object, map->mapping);
        kfree(map->mapping);
        drm_gem_object_put(map->object);
        kvfree(map->addresses);
        return 0;
    }
    file = fget(fd);
    if (!file)
        return -EBADF;
    if (op == LKL_GPU_WATCH || op == LKL_GPU_UNWATCH) {
        ret = watch_events(op, file, (struct lkl_gpu_watch *)map);
        goto put;
    }
    if (op == LKL_GPU_MAP_FILE) {
        ret = map_file(file, id, length, map);
        goto put;
    }
    if (!S_ISCHR(file_inode(file)->i_mode) ||
        imajor(file_inode(file)) != DRM_MAJOR) {
        ret = -ENOTTY;
        goto put;
    }
    priv = file->private_data;
    if (op == LKL_GPU_IMPORT) {
        u32 handle;
        obj = map->object;
        ret = obj->dev != priv->minor->dev
                  ? -EXDEV
                  : drm_gem_handle_create(priv, obj, &handle);
        if (!ret)
            ret = handle;
        goto put;
    }
    if (op == LKL_GPU_PIN_HANDLE) {
        obj = drm_gem_object_lookup(priv, id);
        if (!obj) {
            ret = -ENOENT;
            goto put;
        }
    } else if (op == LKL_GPU_PIN_OFFSET) {
        if (!length || !PAGE_ALIGNED(id) || !PAGE_ALIGNED(length)) {
            ret = -EINVAL;
            goto put;
        }
        obj = drm_gem_object_lookup_at_offset(file, id >> PAGE_SHIFT,
                                              length >> PAGE_SHIFT);
        if (IS_ERR(obj)) {
            ret = PTR_ERR(obj);
            goto put;
        }
    } else {
        ret = -EINVAL;
        goto put;
    }
    ret = pin_object(obj, map);
    if (ret)
        drm_gem_object_put(obj);
put:
    fput(file);
    return ret;
}
