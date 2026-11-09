#include "drm.h"
#include "memory.h"

#include <aether/device.h>
#include <aether/info.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <os-interface.h>

/* The card's core: files, GEM objects, PRIME and nvidia-drm's own requests.
 * Mode setting lives in drm-kms.c. */

#define DRIVER_MAJOR 0
#define DRIVER_MINOR 0
#define DRIVER_PATCHLEVEL 0
#define DRIVER_NAME "nvidia-drm"
#define DRIVER_DATE "20160202"
#define DRIVER_DESC "NVIDIA DRM driver"
/* Events a reader has not taken are dropped past this, as on Linux. */
#define EVENT_SPACE 4096U
/* A GEM mmap offset is its map index shifted by this. */
#define MAP_SHIFT 36U
/* Arguments are copied into at least this much zeroed space, past any struct.
 */
#define ARGUMENT_FLOOR 512U
#define O_CLOEXEC_FLAG 02000000U
#define O_RDWR_FLAG 02U

struct drm_card drm_card;

struct gem_node {
    struct gem_node *next;
    struct drm_gem *gem;
};

/* Every live GEM object, so an import can find the one it names. */
static struct gem_node *gems;
static size_t page_size;

uint32_t drm_allocate_id(void) {
    if (drm_card.next_id == UINT32_MAX)
        return 0;
    return drm_card.next_id++;
}

int drm_copy_out(uint64_t address, const void *source, size_t length) {
    if (length == 0)
        return 0;
    if (address == 0)
        return -E_FAULT;
    return cdev_copy_out(address, source, length) == AETHER_OK ? 0 : -E_FAULT;
}

int drm_copy_in(void *destination, uint64_t address, size_t length) {
    if (length == 0)
        return 0;
    if (address == 0)
        return -E_FAULT;
    return cdev_copy_in(destination, address, length) == AETHER_OK ? 0
                                                                   : -E_FAULT;
}

struct drm_blob *drm_blob_create(struct drm_file *owner, const void *data,
                                 size_t length) {
    if (length > UINT32_MAX ||
        !uhashmap_reserve(&drm_card.blobs, drm_card.blobs.count + 1U))
        return NULL;
    struct drm_blob *blob = umalloc(sizeof(*blob) + length);
    if (blob == NULL)
        return NULL;
    blob->id = drm_allocate_id();
    if (blob->id == 0) {
        ufree(blob);
        return NULL;
    }
    blob->length = (uint32_t)length;
    blob->references = 1;
    blob->owner = owner;
    if (length != 0)
        memcpy(blob->data, data, length);
    (void)uhashmap_put(&drm_card.blobs, blob->id, blob);
    return blob;
}

struct drm_blob *drm_blob_get(struct drm_blob *blob) {
    if (blob != NULL)
        ++blob->references;
    return blob;
}

void drm_blob_put(struct drm_blob *blob) {
    if (blob == NULL || --blob->references != 0)
        return;
    (void)uhashmap_remove(&drm_card.blobs, blob->id);
    ufree(blob);
}

struct drm_fb *drm_fb_get(struct drm_fb *fb) {
    if (fb != NULL)
        ++fb->references;
    return fb;
}

void drm_fb_put(struct drm_fb *fb) {
    if (fb == NULL || --fb->references != 0)
        return;
    if (fb->surface != NULL)
        drm_card.kms->destroySurface(drm_card.device, fb->surface);
    for (size_t plane = 0; plane < 4; ++plane)
        drm_gem_put(fb->gems[plane]);
    ufree(fb);
}

static void gem_forget(struct drm_gem *gem) {
    for (struct gem_node **link = &gems; *link != NULL; link = &(*link)->next) {
        if ((*link)->gem == gem) {
            struct gem_node *node = *link;
            *link = node->next;
            ufree(node);
            return;
        }
    }
}

void drm_gem_put(struct drm_gem *gem) {
    if (gem == NULL || --gem->references != 0)
        return;
    gem_forget(gem);
    if (gem->map_offset != 0)
        (void)uhashmap_remove(&drm_card.maps, gem->map_offset >> MAP_SHIFT);
    if (gem->mapped)
        drm_card.kms->unmapMemory(drm_card.device, gem->memory,
                                  NVKMS_KAPI_MAPPING_TYPE_USER, gem->physical);
    if (gem->pages != NULL)
        drm_card.kms->freeMemoryPages(gem->pages);
    if (gem->token != 0)
        (void)aether_destroy_handle(gem->token);
    drm_card.kms->freeMemory(drm_card.device, gem->memory);
    ufree(gem);
}

/* Wrap KAPI memory; on failure the memory is freed. */
static struct drm_gem *gem_create(struct NvKmsKapiMemory *memory,
                                  uint64_t size) {
    const struct NvKmsKapiFunctionsTable *kms = drm_card.kms;
    struct drm_gem *gem = NULL;
    struct gem_node *node = NULL;
    if (size == 0 || size % page_size != 0)
        goto fail;
    gem = ucalloc(1, sizeof(*gem));
    node = umalloc(sizeof(*node));
    if (gem == NULL || node == NULL)
        goto fail;
    gem->memory = memory;
    gem->size = size;
    gem->references = 1;
    gem->type = NV_GEM_OBJECT_NVKMS;
    gem->vidmem = kms->isVidmem(memory);
    if (!gem->vidmem && !kms->getMemoryPages(drm_card.device, memory,
                                             &gem->pages, &gem->page_count))
        goto fail;
    node->gem = gem;
    node->next = gems;
    gems = node;
    return gem;
fail:
    ufree(node);
    ufree(gem);
    kms->freeMemory(drm_card.device, memory);
    return NULL;
}

/* The vidmem BAR address, as nvidia-drm's __nv_drm_gem_nvkms_map takes. */
static int gem_map(struct drm_gem *gem) {
    if (!gem->vidmem || gem->mapped)
        return 0;
    if (!drm_card.info.caps.contiguousPhysicalMappings &&
        !drm_card.kms->isContiguous(gem->memory))
        return -E_NOMEM;
    if (!drm_card.kms->mapMemory(drm_card.device, gem->memory,
                                 NVKMS_KAPI_MAPPING_TYPE_USER, &gem->physical))
        return -E_NOMEM;
    gem->mapped = true;
    return 0;
}

struct drm_gem *drm_gem_lookup(struct drm_file *file, uint32_t handle) {
    return handle != 0 ? uhashmap_get(&file->handles, handle) : NULL;
}

static uint32_t handle_of(struct drm_file *file, struct drm_gem *gem) {
    for (size_t at = 0; at < file->handles.capacity; ++at)
        if (file->handles.entries[at].value == gem)
            return (uint32_t)file->handles.entries[at].key;
    return 0;
}

/* A new handle to `gem` holding its own reference. */
static int handle_create(struct drm_file *file, struct drm_gem *gem,
                         uint32_t *out) {
    uint32_t existing = handle_of(file, gem);
    if (existing != 0) {
        *out = existing;
        return 0;
    }
    if (!uhashmap_reserve(&file->handles, file->handles.count + 1U))
        return -E_NOMEM;
    for (uint32_t tries = 0; tries < UINT32_MAX; ++tries) {
        uint32_t handle = file->next_handle++;
        if (handle == 0 || uhashmap_get(&file->handles, handle) != NULL)
            continue;
        (void)uhashmap_put(&file->handles, handle, gem);
        ++gem->references;
        *out = handle;
        return 0;
    }
    return -E_NOSPC;
}

int drm_handle_create(struct drm_file *file, struct drm_gem *gem,
                      uint32_t *out) {
    return handle_create(file, gem, out);
}

/* Hand a fresh object to the file; the creation reference is dropped. */
static int handle_adopt(struct drm_file *file, struct drm_gem *gem,
                        uint32_t *out) {
    int result = handle_create(file, gem, out);
    drm_gem_put(gem);
    return result;
}

static int handle_close(struct drm_file *file, uint32_t handle) {
    struct drm_gem *gem =
        handle != 0 ? uhashmap_remove(&file->handles, handle) : NULL;
    if (gem == NULL)
        return -E_INVAL;
    drm_gem_put(gem);
    return 0;
}

/* One memory object for the whole buffer, as a dma-buf needs. */
static int gem_memory(struct drm_gem *gem, aether_handle_t *out) {
    if (gem->vidmem) {
        int result = gem_map(gem);
        if (result != 0)
            return result;
        return nvidia_bus_slice((uint64_t)(uintptr_t)gem->physical, gem->size,
                                AETHER_SLICE_WRITE_COMBINE, out) == AETHER_OK
                   ? 0
                   : -E_INVAL;
    }
    size_t taken = 0;
    if (nvidia_memory_slice_pages(gem->pages, gem->page_count, &taken, out) !=
        AETHER_OK)
        return -E_INVAL;
    if (taken != gem->page_count) {
        (void)aether_destroy_handle(*out);
        return -E_INVAL;
    }
    return 0;
}

/* What a holder of the exported memory sees through aether_dma_info. */
static uint64_t gem_identity(const struct drm_gem *gem) {
    if (gem->vidmem)
        return gem->mapped ? (uint64_t)(uintptr_t)gem->physical : 0;
    return gem->page_count != 0 ? gem->pages[0] : 0;
}

/* The token page, made on the first export that needs it. */
static int gem_token(struct drm_gem *gem) {
    if (gem->token != 0)
        return 0;
    struct aether_device_info pci;
    int64_t created = nvidia_bus_dma_create(NULL, page_size, true, &pci);
    if (created < 0)
        return -E_NOMEM;
    struct aether_dma_info info;
    if (aether_dma_info((aether_handle_t)created, &info) != AETHER_OK ||
        info.address == 0) {
        (void)aether_destroy_handle((aether_handle_t)created);
        return -E_NOMEM;
    }
    gem->token = (aether_handle_t)created;
    gem->token_address = info.address;
    return 0;
}

static void export_failed(const char *step, int result) {
    static bool reported;
    if (reported)
        return;
    reported = true;
    (void)nv_printf(NV_DBG_ERRORS,
                    "nvidia-drm: PRIME export failed at %s (%d)\n", step,
                    result);
}

static int prime_export(struct drm_file *file, struct drm_prime_handle *prime) {
    if ((prime->flags & ~(O_CLOEXEC_FLAG | O_RDWR_FLAG)) != 0)
        return -E_INVAL;
    struct drm_gem *gem = drm_gem_lookup(file, prime->handle);
    if (gem == NULL)
        return -E_NOENT;
    aether_handle_t memory = 0;
    int fd = -1;
    int result = gem_memory(gem, &memory);
    int status = AETHER_INVALID;
    if (result == 0) {
        status = cdev_fd_export(memory, gem->size, prime->flags, &fd);
        (void)aether_destroy_handle(memory);
    }
    /* Vidmem the BAR, or posix, would not take still exports as a token. */
    if (status != AETHER_OK && gem->vidmem) {
        result = gem_token(gem);
        if (result == 0)
            status = cdev_fd_export(gem->token, page_size, prime->flags, &fd);
    }
    if (result != 0) {
        export_failed("the buffer's memory", result);
        return result;
    }
    if (status != AETHER_OK) {
        export_failed("the descriptor", status);
        return -E_NOMEM;
    }
    prime->fd = fd;
    return 0;
}

/* The buffer whose exported memory the device knows by `address`. */
static struct drm_gem *gem_at(uint64_t address, uint64_t size) {
    for (struct gem_node *node = gems; node != NULL; node = node->next)
        if ((gem_identity(node->gem) == address && node->gem->size == size) ||
            (node->gem->token != 0 && node->gem->token_address == address))
            return node->gem;
    return NULL;
}

/* A dma-buf outlives the handles it came from, so posix leases each one. The
 * first lease comes while the export holds the card lock, so leases wait in
 * a queue for whoever holds it next. */
struct lease {
    struct lease *next;
    uint32_t id;
    bool held, released;
    uint64_t address, size;
    struct drm_gem *gem;
};

static struct ulock leases_lock = ULOCK_INITIALIZER;
static struct lease *leases;
static uint32_t next_lease;

/* Take and drop the GEM references queued leases ask for; the card lock is
 * held. */
static void leases_settle(void) {
    ulock_lock(&leases_lock);
    for (struct lease **link = &leases; *link != NULL;) {
        struct lease *lease = *link;
        if (!lease->held) {
            lease->held = true;
            lease->gem = gem_at(lease->address, lease->size);
            if (lease->gem != NULL)
                ++lease->gem->references;
            else
                (void)nv_printf(NV_DBG_ERRORS,
                                "nvidia-drm: lease of 0x%llx names no buffer\n",
                                (unsigned long long)lease->address);
        }
        if (!lease->released) {
            link = &lease->next;
            continue;
        }
        drm_gem_put(lease->gem);
        *link = lease->next;
        ufree(lease);
    }
    ulock_unlock(&leases_lock);
}

static void card_unlock(void) {
    leases_settle();
    ulock_unlock(&drm_card.lock);
}

/* Settle now unless someone holds the card, who then settles on unlock. */
static void leases_kick(void) {
    if (ulock_try(&drm_card.lock))
        card_unlock();
}

uint32_t drm_lease_hold(uint64_t address, uint64_t size) {
    struct lease *lease = ucalloc(1, sizeof(*lease));
    if (lease == NULL)
        return 0;
    lease->address = address;
    lease->size = size;
    ulock_lock(&leases_lock);
    if (++next_lease == 0)
        ++next_lease;
    lease->id = next_lease;
    lease->next = leases;
    leases = lease;
    ulock_unlock(&leases_lock);
    leases_kick();
    return lease->id;
}

void drm_lease_release(uint32_t id) {
    ulock_lock(&leases_lock);
    for (struct lease *lease = leases; lease != NULL; lease = lease->next)
        if (lease->id == id)
            lease->released = true;
    ulock_unlock(&leases_lock);
    leases_kick();
}

/* Only buffers this card exported come back; nothing else is importable. */
static int prime_import(struct drm_file *file, struct drm_prime_handle *prime) {
    aether_handle_t memory = 0;
    uint64_t size = 0;
    if (cdev_fd_memory(prime->fd, &memory, &size) != AETHER_OK)
        return -E_BADF;
    struct aether_dma_info info;
    int status = aether_dma_info(memory, &info);
    (void)aether_destroy_handle(memory);
    if (status != AETHER_OK || info.address == 0)
        return -E_INVAL;
    struct drm_gem *gem = gem_at(info.address, info.size);
    return gem != NULL ? handle_create(file, gem, &prime->handle) : -E_INVAL;
}

static int map_offset(struct drm_file *file, uint32_t handle,
                      uint64_t *offset) {
    struct drm_gem *gem = drm_gem_lookup(file, handle);
    if (gem == NULL)
        return -E_NOENT;
    if (gem->map_offset != 0) {
        *offset = gem->map_offset;
        return 0;
    }
    int result = gem_map(gem);
    if (result != 0)
        return result;
    if (drm_card.next_map >= (UINT64_C(1) << (63U - MAP_SHIFT)) ||
        !uhashmap_reserve(&drm_card.maps, drm_card.maps.count + 1U))
        return -E_NOMEM;
    uint64_t index = drm_card.next_map++;
    (void)uhashmap_put(&drm_card.maps, index, gem);
    gem->map_offset = index << MAP_SHIFT;
    *offset = gem->map_offset;
    return 0;
}

static int dumb_create(struct drm_file *file,
                       struct drm_mode_create_dumb *dumb) {
    if (dumb->width == 0 || dumb->height == 0 || dumb->bpp == 0 ||
        dumb->bpp > 64U || dumb->width > UINT32_MAX / 8U)
        return -E_INVAL;
    uint64_t alignment = drm_card.info.caps.pitchAlignment;
    if (alignment == 0)
        alignment = 1;
    uint64_t pitch = (uint64_t)dumb->width * ((dumb->bpp + 7U) / 8U);
    pitch = (pitch + alignment - 1U) / alignment * alignment;
    uint64_t size = pitch * dumb->height;
    size = (size + page_size - 1U) / page_size * page_size;
    if (pitch > UINT32_MAX)
        return -E_INVAL;
    NvU8 compressible = 0;
    struct NvKmsKapiAllocateMemoryParams params = {
        .layout = NvKmsSurfaceMemoryLayoutPitch,
        .type = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT,
        .size = size,
        .useVideoMemory = drm_card.info.caps.hasVideoMemory != 0,
        .compressible = &compressible};
    struct NvKmsKapiMemory *memory =
        drm_card.kms->allocateMemory(drm_card.device, &params);
    if (memory == NULL)
        return -E_NOMEM;
    struct drm_gem *gem = gem_create(memory, size);
    if (gem == NULL)
        return -E_NOMEM;
    dumb->pitch = (uint32_t)pitch;
    dumb->size = size;
    return handle_adopt(file, gem, &dumb->handle);
}

static int alloc_nvkms(struct drm_file *file,
                       struct drm_nvidia_gem_alloc_nvkms_memory_params *p) {
    if (p->memory_size == 0 || p->memory_size % page_size != 0)
        return -E_INVAL;
    NvU8 compressible = p->compressible;
    struct NvKmsKapiAllocateMemoryParams params = {
        .layout = p->block_linear ? NvKmsSurfaceMemoryLayoutBlockLinear
                                  : NvKmsSurfaceMemoryLayoutPitch,
        .type = (p->flags & NV_GEM_ALLOC_NO_SCANOUT) != 0
                    ? NVKMS_KAPI_ALLOCATION_TYPE_OFFSCREEN
                    : NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT,
        .size = p->memory_size,
        .useVideoMemory = drm_card.info.caps.hasVideoMemory != 0,
        .compressible = &compressible};
    struct NvKmsKapiMemory *memory =
        drm_card.kms->allocateMemory(drm_card.device, &params);
    if (memory == NULL)
        return -E_INVAL;
    p->compressible = compressible;
    struct drm_gem *gem = gem_create(memory, p->memory_size);
    if (gem == NULL)
        return -E_NOMEM;
    return handle_adopt(file, gem, &p->handle);
}

static int import_nvkms(struct drm_file *file,
                        struct drm_nvidia_gem_import_nvkms_memory_params *p) {
    if (p->mem_size == 0 || p->mem_size % page_size != 0)
        return -E_INVAL;
    struct NvKmsKapiMemory *memory =
        drm_card.kms->importMemory(drm_card.device, p->mem_size,
                                   p->nvkms_params_ptr, p->nvkms_params_size);
    if (memory == NULL)
        return -E_INVAL;
    struct drm_gem *gem = gem_create(memory, p->mem_size);
    if (gem == NULL)
        return -E_NOMEM;
    return handle_adopt(file, gem, &p->handle);
}

static size_t string_length(const char *text) {
    size_t length = 0;
    while (text[length] != '\0')
        ++length;
    return length;
}

/* Copy out as much as fits and report the full length, as drm_version does. */
static int copy_string(uint64_t *length, uint64_t address, const char *text) {
    size_t full = string_length(text);
    size_t take = *length < full ? (size_t)*length : full;
    *length = full;
    return take != 0 ? drm_copy_out(address, text, take) : 0;
}

static int version(struct drm_version *version) {
    version->version_major = DRIVER_MAJOR;
    version->version_minor = DRIVER_MINOR;
    version->version_patchlevel = DRIVER_PATCHLEVEL;
    int result = copy_string(&version->name_len, version->name, DRIVER_NAME);
    if (result == 0)
        result = copy_string(&version->date_len, version->date, DRIVER_DATE);
    if (result == 0)
        result = copy_string(&version->desc_len, version->desc, DRIVER_DESC);
    return result;
}

static int unique(struct drm_unique *unique) {
    const nv_state_t *nv = &drm_card.gpu->nv;
    char text[] = "pci:0000:00:00.0";
    static const char digits[] = "0123456789abcdef";
    uint32_t fields[] = {nv->pci_info.domain, nv->pci_info.bus,
                         nv->pci_info.slot, nv->pci_info.function};
    size_t places[] = {4, 9, 12, 15}, widths[] = {4, 2, 2, 1};
    for (size_t field = 0; field < 4; ++field)
        for (size_t digit = 0; digit < widths[field]; ++digit)
            text[places[field] + widths[field] - 1U - digit] =
                digits[(fields[field] >> (4U * digit)) & 0xfU];
    return copy_string(&unique->unique_len, unique->unique, text);
}

static int get_cap(struct drm_get_cap *cap) {
    switch (cap->capability) {
    case DRM_CAP_DUMB_BUFFER:
    case DRM_CAP_VBLANK_HIGH_CRTC:
    case DRM_CAP_TIMESTAMP_MONOTONIC:
    case DRM_CAP_ADDFB2_MODIFIERS:
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        cap->value = 1;
        return 0;
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        cap->value = 24;
        return 0;
    case DRM_CAP_DUMB_PREFER_SHADOW:
    case DRM_CAP_ASYNC_PAGE_FLIP:
    case DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP:
    case DRM_CAP_PAGE_FLIP_TARGET:
    case DRM_CAP_SYNCOBJ:
    case DRM_CAP_SYNCOBJ_TIMELINE:
        cap->value = 0;
        return 0;
    case DRM_CAP_PRIME:
        cap->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
        return 0;
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:
        cap->value = drm_card.info.caps.maxCursorSizeInPixels;
        return 0;
    default:
        return -E_INVAL;
    }
}

static int set_client_cap(struct drm_file *file,
                          struct drm_set_client_cap *cap) {
    switch (cap->capability) {
    case DRM_CLIENT_CAP_STEREO_3D:
        return cap->value <= 1 ? 0 : -E_INVAL;
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
        if (cap->value > 1)
            return -E_INVAL;
        file->universal = cap->value != 0;
        return 0;
    case DRM_CLIENT_CAP_ATOMIC:
        if (cap->value > 1)
            return -E_INVAL;
        file->atomic = cap->value != 0;
        if (file->atomic)
            file->universal = true;
        return 0;
    case DRM_CLIENT_CAP_ASPECT_RATIO:
        return cap->value <= 1 ? 0 : -E_INVAL;
    default:
        return -E_INVAL;
    }
}

static int
get_client_capability(struct drm_file *file,
                      struct drm_nvidia_get_client_capability_params *p) {
    switch (p->capability) {
    case DRM_CLIENT_CAP_STEREO_3D:
        p->value = 0;
        return 0;
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
        p->value = file->universal;
        return 0;
    case DRM_CLIENT_CAP_ATOMIC:
        p->value = file->atomic;
        return 0;
    default:
        return -E_INVAL;
    }
}

static int dev_info(struct drm_nvidia_get_dev_info_params *p) {
    memset(p, 0, sizeof(*p));
    p->gpu_id = drm_card.gpu->nv.gpu_id;
    p->mig_device = NO_MIG_DEVICE;
    p->primary_index = nvidia_display_number;
    p->supports_alloc = 1;
    p->generic_page_kind = drm_card.info.caps.genericPageKind;
    p->page_kind_generation =
        drm_card.info.caps.genericPageKind == 0x06 ? 2 : 0;
    p->sector_layout = 1;
    return 0;
}

static int crtc_crc32(uint32_t crtc_id, struct NvKmsKapiCrcs *crcs) {
    for (size_t index = 0; index < drm_card.crtc_count; ++index)
        if (drm_card.crtcs[index].id == crtc_id)
            return drm_card.kms->getCRC32(drm_card.device,
                                          drm_card.crtcs[index].head, crcs)
                       ? 0
                       : -E_IO;
    return -E_NOENT;
}

static void crc_out(struct drm_nvidia_crtc_crc32 *out,
                    const struct NvKmsKapiDpyCRC32 *in) {
    out->value = in->value;
    out->supported = in->supported;
}

static int64_t nvidia_ioctl(struct drm_file *file, uint32_t number, size_t size,
                            void *argument) {
    switch (number) {
    case DRM_NVIDIA_GET_DEV_INFO:
        return dev_info(argument);
    case DRM_NVIDIA_FENCE_SUPPORTED:
    case DRM_NVIDIA_DMABUF_SUPPORTED:
        /* No fence contexts and no dma-buf import into RM here. */
        return -E_INVAL;
    case DRM_NVIDIA_GET_CLIENT_CAPABILITY:
        return get_client_capability(file, argument);
    case DRM_NVIDIA_GEM_IMPORT_NVKMS_MEMORY:
        return import_nvkms(file, argument);
    case DRM_NVIDIA_GEM_EXPORT_NVKMS_MEMORY: {
        struct drm_nvidia_gem_export_nvkms_memory_params *p = argument;
        struct drm_gem *gem = drm_gem_lookup(file, p->handle);
        if (gem == NULL)
            return -E_NOENT;
        return drm_card.kms->exportMemory(drm_card.device, gem->memory,
                                          p->nvkms_params_ptr,
                                          p->nvkms_params_size)
                   ? 0
                   : -E_INVAL;
    }
    case DRM_NVIDIA_GEM_MAP_OFFSET: {
        struct drm_nvidia_gem_map_offset_params *p = argument;
        return map_offset(file, p->handle, &p->offset);
    }
    case DRM_NVIDIA_GEM_ALLOC_NVKMS_MEMORY:
        return alloc_nvkms(file, argument);
    case DRM_NVIDIA_GEM_IDENTIFY_OBJECT: {
        struct drm_nvidia_gem_identify_object_params *p = argument;
        struct drm_gem *gem = drm_gem_lookup(file, p->handle);
        if (gem == NULL)
            return -E_NOENT;
        p->object_type = gem->type;
        return 0;
    }
    case DRM_NVIDIA_GET_DRM_FILE_UNIQUE_ID: {
        struct drm_nvidia_get_drm_file_unique_id_params *p = argument;
        p->id = file->unique_id;
        return 0;
    }
    case DRM_NVIDIA_GET_CRTC_CRC32: {
        struct drm_nvidia_get_crtc_crc32_params *p = argument;
        struct NvKmsKapiCrcs crcs = {0};
        int result = crtc_crc32(p->crtc_id, &crcs);
        p->crc32 = crcs.outputCrc32.value;
        return result;
    }
    case DRM_NVIDIA_GET_CRTC_CRC32_V2: {
        struct drm_nvidia_get_crtc_crc32_v2_params *p = argument;
        struct NvKmsKapiCrcs crcs = {0};
        int result = crtc_crc32(p->crtc_id, &crcs);
        crc_out(&p->crc32[0], &crcs.compositorCrc32);
        crc_out(&p->crc32[1], &crcs.rasterGeneratorCrc32);
        crc_out(&p->crc32[2], &crcs.outputCrc32);
        return result;
    }
    case DRM_NVIDIA_GET_DPY_ID_FOR_CONNECTOR_ID:
    case DRM_NVIDIA_GET_CONNECTOR_ID_FOR_DPY_ID:
        return drm_kms_ioctl(file, DRM_COMMAND_BASE + number, argument, size);
    default:
        return -E_INVAL;
    }
}

static int64_t core_ioctl(struct drm_file *file, uint32_t number, size_t size,
                          void *argument) {
    switch (number) {
    case DRM_NR_VERSION:
        return version(argument);
    case DRM_NR_GET_UNIQUE:
        return unique(argument);
    case DRM_NR_GET_MAGIC: {
        struct drm_auth *auth = argument;
        auth->magic = (uint32_t)file->unique_id;
        return 0;
    }
    case DRM_NR_AUTH_MAGIC:
        /* Every opener may already use buffers, so authentication is moot. */
        return 0;
    case DRM_NR_SET_VERSION: {
        struct drm_set_version *set = argument;
        if (set->drm_dd_major != -1 && set->drm_dd_major != DRIVER_MAJOR)
            return -E_INVAL;
        set->drm_di_major = 1;
        set->drm_di_minor = 4;
        set->drm_dd_major = DRIVER_MAJOR;
        set->drm_dd_minor = DRIVER_MINOR;
        return 0;
    }
    case DRM_NR_GEM_CLOSE:
        return handle_close(file, ((struct drm_gem_close *)argument)->handle);
    case DRM_NR_GEM_FLINK:
    case DRM_NR_GEM_OPEN:
        return -E_OPNOTSUPP;
    case DRM_NR_GET_CAP:
        return get_cap(argument);
    case DRM_NR_SET_CLIENT_CAP:
        return set_client_cap(file, argument);
    case DRM_NR_PRIME_HANDLE_TO_FD:
        return prime_export(file, argument);
    case DRM_NR_PRIME_FD_TO_HANDLE:
        return prime_import(file, argument);
    case DRM_NR_MODE_CREATE_DUMB:
        return file->render ? -E_ACCES : dumb_create(file, argument);
    case DRM_NR_MODE_MAP_DUMB: {
        struct drm_mode_map_dumb *map = argument;
        return file->render ? -E_ACCES
                            : map_offset(file, map->handle, &map->offset);
    }
    case DRM_NR_MODE_DESTROY_DUMB:
        return file->render
                   ? -E_ACCES
                   : handle_close(
                         file,
                         ((struct drm_mode_destroy_dumb *)argument)->handle);
    default:
        if (number >= DRM_COMMAND_BASE && number < 0xa0U)
            return nvidia_ioctl(file, number - DRM_COMMAND_BASE, size,
                                argument);
        if (file->render)
            return -E_ACCES;
        return drm_kms_ioctl(file, number, argument, size);
    }
}

static int64_t card_ioctl(void *private, struct cdev_file *cdev,
                          uint64_t request, void *argument, size_t size) {
    (void)cdev;
    struct drm_file *file = private;
    if (DRM_IOC_TYPE(request) != 'd')
        return -E_NOTTY;
    /* Short or old structures read as zero-extended, as drm_ioctl does. */
    size_t length = size > ARGUMENT_FLOOR ? size : ARGUMENT_FLOOR;
    uint8_t *local = ucalloc(1, length);
    if (local == NULL)
        return -E_NOMEM;
    size_t take = argument != NULL ? size : 0;
    if (take != 0)
        memcpy(local, argument, take);
    ulock_lock(&drm_card.lock);
    int64_t result = core_ioctl(file, DRM_IOC_NR(request), length, local);
    card_unlock();
    if (take != 0)
        memcpy(argument, local, take);
    ufree(local);
    return result;
}

void drm_queue_event(struct drm_file *file, const void *event, size_t length) {
    if (file == NULL || file->closing ||
        file->event_bytes + length > EVENT_SPACE)
        return;
    struct drm_event_node *node = umalloc(sizeof(*node) + length);
    if (node == NULL)
        return;
    node->next = NULL;
    node->length = length;
    memcpy(node->data, event, length);
    if (file->tail != NULL)
        file->tail->next = node;
    else
        file->head = node;
    file->tail = node;
    file->event_bytes += length;
    cdev_file_ready(file->cdev, AETHER_CDEV_READABLE, 0);
}

static int64_t card_read(void *private, struct cdev_file *cdev, void *buffer,
                         size_t size) {
    struct drm_file *file = private;
    size_t copied = 0;
    ulock_lock(&drm_card.events);
    while (file->head != NULL && file->head->length <= size - copied) {
        struct drm_event_node *node = file->head;
        memcpy((uint8_t *)buffer + copied, node->data, node->length);
        copied += node->length;
        file->event_bytes -= node->length;
        file->head = node->next;
        if (file->head == NULL)
            file->tail = NULL;
        ufree(node);
    }
    if (file->head == NULL)
        cdev_file_ready(cdev, 0, AETHER_CDEV_READABLE);
    ulock_unlock(&drm_card.events);
    return (int64_t)copied;
}

static bool file_holds(struct drm_file *file, struct drm_gem *gem) {
    return handle_of(file, gem) != 0;
}

static int append_range(struct cdev_mapping *mapping, aether_handle_t memory,
                        uint64_t length) {
    struct cdev_range *grown = urealloc(
        mapping->ranges, (mapping->count + 1U) * sizeof(*mapping->ranges));
    if (grown == NULL) {
        (void)aether_destroy_handle(memory);
        return AETHER_NO_MEMORY;
    }
    mapping->ranges = grown;
    mapping->ranges[mapping->count++] =
        (struct cdev_range){.memory = memory, .length = length};
    return AETHER_OK;
}

static int card_mmap(void *private, struct cdev_file *cdev, uint64_t offset,
                     uint64_t length, uint32_t protections,
                     struct cdev_mapping *mapping) {
    (void)cdev;
    (void)protections;
    struct drm_file *file = private;
    if (length == 0 || length % page_size != 0 || offset % page_size != 0)
        return AETHER_INVALID;
    ulock_lock(&drm_card.lock);
    struct drm_gem *gem = uhashmap_get(&drm_card.maps, offset >> MAP_SHIFT);
    uint64_t within = offset & ((UINT64_C(1) << MAP_SHIFT) - 1U);
    int result = AETHER_INVALID;
    if (gem == NULL || !file_holds(file, gem) || within > gem->size ||
        length > gem->size - within)
        goto done;
    if (gem->vidmem) {
        aether_handle_t memory = 0;
        result = nvidia_bus_slice((uint64_t)(uintptr_t)gem->physical + within,
                                  length, AETHER_SLICE_WRITE_COMBINE, &memory);
        if (result == AETHER_OK)
            result = append_range(mapping, memory, length);
        goto done;
    }
    size_t at = (size_t)(within / page_size);
    size_t left = (size_t)(length / page_size);
    result = AETHER_OK;
    while (left != 0 && result == AETHER_OK) {
        aether_handle_t memory = 0;
        size_t taken = 0;
        result =
            nvidia_memory_slice_pages(&gem->pages[at], left, &taken, &memory);
        if (result == AETHER_OK)
            result = append_range(mapping, memory, taken * page_size);
        at += taken;
        left -= taken;
    }
done:
    card_unlock();
    return result;
}

static int card_open(void *context, struct cdev_file *cdev, uint32_t minor,
                     uint32_t flags, void **out) {
    (void)context;
    (void)flags;
    if (drm_card.device == NULL || nvidia_display_number == UINT32_MAX)
        return AETHER_NOT_FOUND;
    bool render = minor == DRM_RENDER_BASE + nvidia_display_number;
    if (!render && minor != nvidia_display_number)
        return AETHER_NOT_FOUND;
    struct drm_file *file = ucalloc(1, sizeof(*file));
    if (file == NULL)
        return AETHER_NO_MEMORY;
    file->cdev = cdev;
    file->render = render;
    file->next_handle = 1;
    ulock_lock(&drm_card.lock);
    file->unique_id = ++drm_card.next_unique;
    file->next = drm_card.files;
    drm_card.files = file;
    /* The first opener of the card node is its master, as on Linux. */
    if (!render && drm_card.master == NULL)
        drm_card.master = file;
    card_unlock();
    *out = file;
    return AETHER_OK;
}

static void card_close(void *private, struct cdev_file *cdev) {
    (void)cdev;
    struct drm_file *file = private;
    ulock_lock(&drm_card.events);
    file->closing = true;
    ulock_unlock(&drm_card.events);
    ulock_lock(&drm_card.lock);
    for (struct drm_file **link = &drm_card.files; *link != NULL;
         link = &(*link)->next) {
        if (*link == file) {
            *link = file->next;
            break;
        }
    }
    drm_kms_file_closed(file);
    if (drm_card.master == file) {
        drm_card.master = NULL;
        drm_kms_master_dropped();
    }
    for (size_t at = 0; at < file->handles.capacity; ++at)
        if (file->handles.entries[at].value != NULL)
            drm_gem_put(file->handles.entries[at].value);
    uhashmap_destroy(&file->handles);
    card_unlock();
    ulock_lock(&drm_card.events);
    while (file->head != NULL) {
        struct drm_event_node *node = file->head;
        file->head = node->next;
        ufree(node);
    }
    ulock_unlock(&drm_card.events);
    ufree(file);
}

static int card_nodes(void *context, struct aether_cdev_node **nodes,
                      size_t *count) {
    /* posix names the card after `display/<n>`; nothing to publish here. */
    (void)context;
    *nodes = NULL;
    *count = 0;
    return AETHER_OK;
}

const struct cdev_ops nvidia_drm_ops = {.nodes = card_nodes,
                                        .open = card_open,
                                        .ioctl = card_ioctl,
                                        .mmap = card_mmap,
                                        .read = card_read,
                                        .close = card_close};

static void event_callback(const struct NvKmsKapiEvent *event) {
    drm_kms_event(event);
}

int nvidia_drm_init(void) {
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        sizeof(kernel))
        return AETHER_FAULT;
    page_size = kernel.page_size;
    if (nvidia_gpu_count == 0)
        return AETHER_NOT_FOUND;
    ulock_init(&drm_card.lock);
    ulock_init(&drm_card.events);
    drm_card.gpu = nvidia_gpus[0];
    drm_card.next_id = PROP_COUNT + 1U;
    drm_card.next_map = 1;
    if (nvidia_kms_get(&drm_card.kms) != NV_OK)
        return AETHER_NOT_SUPPORTED;
    struct NvKmsKapiAllocateDeviceParams params = {
        .gpuId = drm_card.gpu->nv.gpu_id,
        .migDevice = NO_MIG_DEVICE,
        .privateData = &drm_card,
        .eventCallback = event_callback};
    struct NvKmsKapiDevice *device = drm_card.kms->allocateDevice(&params);
    if (device == NULL) {
        (void)nv_printf(NV_DBG_ERRORS,
                        "nvidia-open: allocating the KMS device failed\n");
        goto put;
    }
    if (!drm_card.kms->getDeviceResourcesInfo(device, &drm_card.info))
        goto free;
    drm_card.device = device;
    if (!drm_card.kms->declareEventInterest(
            device, (1U << NVKMS_EVENT_TYPE_DPY_CHANGED) |
                        (1U << NVKMS_EVENT_TYPE_DYNAMIC_DPY_CONNECTED) |
                        (1U << NVKMS_EVENT_TYPE_FLIP_OCCURRED)))
        goto free;
    ulock_lock(&drm_card.lock);
    int result = drm_kms_init();
    card_unlock();
    if (result == AETHER_OK)
        return AETHER_OK;
free:
    (void)nv_printf(NV_DBG_ERRORS,
                    "nvidia-open: initializing the KMS device failed\n");
    drm_card.device = NULL;
    drm_card.kms->freeDevice(device);
put:
    nvidia_kms_put();
    return AETHER_NOT_SUPPORTED;
}
