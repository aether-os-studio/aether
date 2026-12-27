#include <lcompat/driver.h>
#include <linux/pci.h>
#include <linux/io.h>
#include <aether/device.h>
#include <aether/info.h>
#include <aether/umalloc.h>

/* Discovery, probe and removal run on the service's bootstrap thread. */
struct bar {
    struct bar *next;
    struct aether_device_info info;
    aether_handle_t handle;
    bool claimed;
    uintptr_t base;
    void *address;
    size_t mapped, references;
};

struct function {
    struct function *next;
    struct pci_dev pci;
    const struct pci_driver *driver;
    struct bar *bars;
    aether_handle_t authority;
    size_t page;
    unsigned int enabled;
};
static struct function *functions;
extern const struct pci_driver *const __start_lcompat_pci_drivers[];
extern const struct pci_driver *const __stop_lcompat_pci_drivers[];

static bool matches(u32 id, u32 value) {
    return id == PCI_ANY_ID || id == value;
}

const struct pci_device_id *pci_match_id(const struct pci_device_id *ids,
                                         const struct pci_dev *dev) {
    for (const struct pci_device_id *id = ids;
         id && (id->vendor || id->subvendor || id->class_mask); ++id)
        if (matches(id->vendor, dev->vendor) &&
            matches(id->device, dev->device) &&
            matches(id->subvendor, dev->subsystem_vendor) &&
            matches(id->subdevice, dev->subsystem_device) &&
            !((id->class ^ dev->class) & id->class_mask))
            return id;
    return NULL;
}

static struct function *function_of(struct pci_dev *dev) {
    return container_of(dev, struct function, pci);
}

static struct bar *find_bar(struct pci_dev *dev, int index) {
    for (struct bar *bar = function_of(dev)->bars; bar; bar = bar->next)
        if (bar->info.pci_bar == index)
            return bar;
    return NULL;
}

static int open_bar(struct function *fn, struct bar *bar) {
    if (bar->handle)
        return 0;
    int64_t handle = aether_device_open(fn->authority, bar->info.index);
    if (handle < 0)
        return handle == AETHER_NO_MEMORY ? -ENOMEM : -ENODEV;
    bar->handle = (aether_handle_t)handle;
    return 0;
}

int pci_enable_device(struct pci_dev *dev) {
    struct function *fn = function_of(dev);
    if (fn->enabled == UINT32_MAX)
        return -EOVERFLOW;
    int result = open_bar(fn, fn->bars);
    if (!result)
        ++fn->enabled;
    return result;
}

void pci_disable_device(struct pci_dev *dev) {
    struct function *fn = function_of(dev);
    if (!fn->enabled || --fn->enabled)
        return;
    for (struct bar *bar = fn->bars; bar; bar = bar->next) {
        if (bar->handle)
            (void)aether_destroy_handle(bar->handle);
        bar->handle = 0;
    }
}

int pci_request_region(struct pci_dev *dev, int index, const char *name) {
    (void)name;
    struct bar *bar = find_bar(dev, index);
    if (!bar || !function_of(dev)->enabled)
        return -ENODEV;
    if (bar->claimed)
        return -EBUSY;
    int result = open_bar(function_of(dev), bar);
    if (!result)
        bar->claimed = true;
    return result;
}

void pci_release_region(struct pci_dev *dev, int index) {
    struct bar *bar = find_bar(dev, index);
    if (bar)
        bar->claimed = false;
}

void *pci_ioremap_bar(struct pci_dev *dev, int index) {
    struct function *fn = function_of(dev);
    struct bar *bar = find_bar(dev, index);
    if (!bar || !fn->enabled || open_bar(fn, bar) ||
        bar->references == SIZE_MAX)
        return NULL;
    if (!bar->references) {
        size_t mask = fn->page - 1U;
        size_t offset = (size_t)(bar->info.address & mask);
        if (bar->info.size > SIZE_MAX - offset - mask)
            return NULL;
        bar->mapped = ((size_t)bar->info.size + offset + mask) & ~mask;
        int64_t base = aether_map_any(0, bar->handle, 0, bar->mapped,
                                      AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (base < 0)
            return NULL;
        bar->base = (uintptr_t)base;
        bar->address = (void *)(bar->base + offset);
    }
    ++bar->references;
    return bar->address;
}

static void unmap_bar(struct bar *bar) {
    (void)aether_unmap(0, bar->base, bar->mapped);
    bar->address = NULL;
    bar->references = 0;
}

void iounmap(volatile void *address) {
    for (struct function *fn = functions; fn; fn = fn->next)
        for (struct bar *bar = fn->bars; bar; bar = bar->next)
            if (bar->references && bar->address == address) {
                if (!--bar->references)
                    unmap_bar(bar);
                return;
            }
}

/* Linux config accessors return a PCIBIOS status, including all-ones data
 * on a failed read. The kernel validates offsets and access widths. */
#define PCIBIOS_DEVICE_NOT_FOUND 0x86
int pci_read_config_byte(struct pci_dev *dev, int offset, u8 *value) {
    struct function *fn = function_of(dev);
    int64_t result = aether_device_config(fn->authority, fn->bars->info.index,
                                          (u32)offset, 1);
    *value = result < 0 ? UINT8_MAX : (u8)result;
    return result < 0 ? PCIBIOS_DEVICE_NOT_FOUND : 0;
}

static int write_config(struct pci_dev *dev, int offset, u32 width, u32 value) {
    aether_handle_t handle = function_of(dev)->bars->handle;
    return aether_pci_write(handle, (u32)offset, width, value) == AETHER_OK
               ? 0
               : PCIBIOS_DEVICE_NOT_FOUND;
}
int pci_write_config_byte(struct pci_dev *dev, int offset, u8 value) {
    return write_config(dev, offset, 1, value);
}
int pci_write_config_word(struct pci_dev *dev, int offset, u16 value) {
    return write_config(dev, offset, 2, value);
}

static bool same_function(const struct aether_device_info *a,
                          const struct aether_device_info *b) {
    return a->pci_segment == b->pci_segment && a->pci_bus == b->pci_bus &&
           a->pci_slot == b->pci_slot && a->pci_function == b->pci_function;
}

static int discover(aether_handle_t authority, size_t page,
                    const struct aether_device_info *info) {
    struct function *fn = functions;
    while (fn && !same_function(&fn->bars->info, info))
        fn = fn->next;
    if (!fn) {
        int64_t revision = aether_device_config(authority, info->index, 8, 4);
        if (revision < 0)
            return AETHER_OK;
        struct pci_dev pci = {.vendor = info->pci_vendor,
                              .device = info->pci_device,
                              .subsystem_vendor = info->pci_subsystem_vendor,
                              .subsystem_device = info->pci_subsystem_device,
                              .class = (u32)revision >> 8};
        const struct pci_driver *const *driver = __start_lcompat_pci_drivers;
        while (driver != __stop_lcompat_pci_drivers &&
               !pci_match_id((*driver)->id_table, &pci))
            ++driver;
        if (driver == __stop_lcompat_pci_drivers)
            return AETHER_OK;
        fn = ucalloc(1, sizeof(*fn));
        if (!fn)
            return AETHER_NO_MEMORY;
        fn->pci = pci;
        fn->authority = authority;
        fn->page = page;
        fn->next = functions;
        functions = fn;
    }
    struct bar *bar = ucalloc(1, sizeof(*bar));
    if (!bar)
        return AETHER_NO_MEMORY;
    bar->info = *info;
    bar->next = fn->bars;
    fn->bars = bar;
    return AETHER_OK;
}

static void release_probe(struct function *fn) {
    lcompat_device_release(&fn->pci.dev);
    for (struct bar *bar = fn->bars; bar; bar = bar->next) {
        if (bar->references)
            unmap_bar(bar);
        if (bar->handle)
            (void)aether_destroy_handle(bar->handle);
        bar->handle = 0;
        bar->claimed = false;
    }
    fn->enabled = 0;
}

void lcompat_pci_remove(void) {
    while (functions) {
        struct function *fn = functions;
        if (fn->driver && fn->driver->remove)
            fn->driver->remove(&fn->pci);
        release_probe(fn);
        functions = fn->next;
        while (fn->bars) {
            struct bar *bar = fn->bars;
            fn->bars = bar->next;
            ufree(bar);
        }
        ufree(fn);
    }
}

int lcompat_pci_probe(aether_handle_t authority) {
    if (functions)
        return AETHER_BUSY;
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
            sizeof(kernel) ||
        !kernel.page_size)
        return AETHER_FAULT;
    /* Each BAR is a separate catalog record, in no prescribed order. Gather
     * the complete function before handing any of it to a Linux probe. */
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info info;
        int64_t n = aether_get_kernel_info(AETHER_INFO_DEVICES, offset, &info,
                                           sizeof(info));
        if (!n)
            break;
        if (n != sizeof(info))
            return n < 0 ? (int)n : AETHER_INVALID;
        if (info.kind == AETHER_DEVICE_PCI_BAR &&
            info.resource == AETHER_DEVICE_RESOURCE_MMIO) {
            int result = discover(authority, kernel.page_size, &info);
            if (result != AETHER_OK)
                return result;
        }
    }
    for (struct function *fn = functions; fn; fn = fn->next) {
        for (const struct pci_driver *const *p = __start_lcompat_pci_drivers;
             p != __stop_lcompat_pci_drivers; ++p) {
            const struct pci_device_id *id =
                pci_match_id((*p)->id_table, &fn->pci);
            if (!id)
                continue;
            fn->pci.dev.name = (*p)->name;
            int result = (*p)->probe(&fn->pci, id);
            if (!result) {
                fn->driver = *p;
                break;
            }
            dev_warn(&fn->pci.dev, "probe failed (%d)\n", result);
            release_probe(fn);
            if (result == -ENOMEM)
                return AETHER_NO_MEMORY;
        }
    }
    return AETHER_OK;
}
