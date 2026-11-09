#include <aether/archive.h>
#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <nv.h>
#include <nvidia-open/version.h>
#include <os-interface.h>
#include <stdbool.h>

struct firmware {
    uintptr_t mapping;
    size_t mapping_size;
    const NvU8 *data;
    NvU64 size;
    aether_handle_t memory;
};

#define FIRMWARE(name)                                                         \
    "lib/firmware/nvidia/" AETHER_NVIDIA_VERSION "/" name ".bin"

static const char *firmware_path(nv_firmware_type_t type,
                                 nv_firmware_chip_family_t family) {
    bool turing;
    switch (family) {
    case NV_FIRMWARE_CHIP_FAMILY_TU10X:
    case NV_FIRMWARE_CHIP_FAMILY_TU11X:
    case NV_FIRMWARE_CHIP_FAMILY_GA100:
        turing = true;
        break;
    case NV_FIRMWARE_CHIP_FAMILY_GA10X:
    case NV_FIRMWARE_CHIP_FAMILY_AD10X:
    case NV_FIRMWARE_CHIP_FAMILY_GH100:
    case NV_FIRMWARE_CHIP_FAMILY_GB10X:
    case NV_FIRMWARE_CHIP_FAMILY_GB20X:
    case NV_FIRMWARE_CHIP_FAMILY_GR10X:
    case NV_FIRMWARE_CHIP_FAMILY_GB10Y:
    case NV_FIRMWARE_CHIP_FAMILY_GB20Y:
        turing = false;
        break;
    default:
        return NULL;
    }
    switch (type) {
    case NV_FIRMWARE_TYPE_GSP:
        return turing ? FIRMWARE("gsp_tu10x") : FIRMWARE("gsp_ga10x");
    case NV_FIRMWARE_TYPE_GSP_LOG:
        return turing ? FIRMWARE("gsp_log_tu10x") : FIRMWARE("gsp_log_ga10x");
    case NV_FIRMWARE_TYPE_UCODES:
        return turing ? FIRMWARE("ucodes_tu10x") : FIRMWARE("ucodes_ga10x");
    default:
        return NULL;
    }
}

void NV_API_CALL nv_put_firmware(const void *opaque) {
    os_close_file((void *)opaque);
}

void NV_API_CALL os_close_file(void *opaque) {
    struct firmware *firmware = (struct firmware *)opaque;
    if (firmware == NULL)
        return;
    if (firmware->mapping != 0)
        (void)aether_unmap(0, firmware->mapping, firmware->mapping_size);
    if (firmware->memory != 0)
        (void)aether_destroy_handle(firmware->memory);
    ufree(firmware);
}

NV_STATUS NV_API_CALL os_open_readonly_file(const char *path, void **out) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *out = NULL;
    if (path == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    while (*path == '/')
        ++path;
    if (*path == '\0')
        return NV_ERR_INVALID_ARGUMENT;
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (boot == NULL || boot->initramfs == 0 || boot->initramfs_size == 0 ||
        boot->initramfs_size > SIZE_MAX - (AETHER_PAGE_SIZE - 1U))
        return NV_ERR_OPERATING_SYSTEM;
    struct firmware *firmware = ucalloc(1, sizeof(*firmware));
    if (firmware == NULL)
        return NV_ERR_NO_MEMORY;
    firmware->mapping_size =
        ((size_t)boot->initramfs_size + AETHER_PAGE_SIZE - 1U) &
        ~(AETHER_PAGE_SIZE - 1U);
    int64_t mapping = aether_map_any(0, boot->initramfs, 0,
                                     firmware->mapping_size, AETHER_PROT_READ);
    if (mapping < 0) {
        ufree(firmware);
        return mapping == AETHER_NO_MEMORY ? NV_ERR_NO_MEMORY
                                           : NV_ERR_OPERATING_SYSTEM;
    }
    firmware->mapping = (uintptr_t)mapping;
    struct aether_archive archive;
    struct aether_archive_entry entry;
    int result = aether_archive_open(&archive, (void *)firmware->mapping,
                                     (size_t)boot->initramfs_size);
    if (result == AETHER_OK)
        result = aether_archive_find(&archive, path, &entry);
    if (result != AETHER_OK || (entry.mode & 0170000U) != 0100000U) {
        os_close_file(firmware);
        return result == AETHER_NOT_FOUND ? NV_ERR_OBJECT_NOT_FOUND
                                          : NV_ERR_OPERATING_SYSTEM;
    }
    firmware->data = entry.data;
    firmware->size = entry.size;
    *out = firmware;
    return NV_OK;
}

const void *NV_API_CALL nv_get_firmware(nv_state_t *nv, nv_firmware_type_t type,
                                        nv_firmware_chip_family_t family,
                                        const void **data, NvU32 *size) {
    (void)nv;
    if (data == NULL || size == NULL)
        return NULL;
    *data = NULL;
    *size = 0;
    void *file;
    if (os_open_readonly_file(firmware_path(type, family), &file) != NV_OK)
        return NULL;
    struct firmware *firmware = file;
    if (firmware->size == 0 || firmware->size > UINT32_MAX) {
        os_close_file(firmware);
        return NULL;
    }
    *data = firmware->data;
    *size = (NvU32)firmware->size;
    return firmware;
}

NV_STATUS NV_API_CALL os_allocate_temporary_file(void **out, NvU64 size) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *out = NULL;
    if (size > SIZE_MAX - (AETHER_PAGE_SIZE - 1U))
        return NV_ERR_INVALID_ARGUMENT;
    struct firmware *file = ucalloc(1, sizeof(*file));
    if (file == NULL)
        return NV_ERR_NO_MEMORY;
    if (size != 0) {
        int64_t memory = aether_memory_create(
            (size_t)size, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0) {
            ufree(file);
            return memory == AETHER_NO_MEMORY ? NV_ERR_NO_MEMORY
                                              : NV_ERR_OPERATING_SYSTEM;
        }
        file->memory = (aether_handle_t)memory;
    }
    file->size = size;
    *out = file;
    return NV_OK;
}

static bool file_range(const struct firmware *file, const void *buffer,
                       NvU64 size, NvU64 offset) {
    return file != NULL && offset <= file->size &&
           size <= file->size - offset && size <= SIZE_MAX &&
           (size == 0 || buffer != NULL) &&
           size <= UINTPTR_MAX - (uintptr_t)buffer;
}

NV_STATUS NV_API_CALL os_read_file(void *opaque, NvU8 *buffer, NvU64 size,
                                   NvU64 offset) {
    const struct firmware *file = opaque;
    if (!file_range(file, buffer, size, offset))
        return NV_ERR_INVALID_ARGUMENT;
    if (size == 0)
        return NV_OK;
    if (file->mapping != 0) {
        memcpy(buffer, file->data + (size_t)offset, (size_t)size);
        return NV_OK;
    }
    return aether_memory_read(file->memory, offset, buffer, (size_t)size) ==
                   AETHER_OK
               ? NV_OK
               : NV_ERR_OPERATING_SYSTEM;
}

NV_STATUS NV_API_CALL os_write_file(void *opaque, NvU8 *buffer, NvU64 size,
                                    NvU64 offset) {
    const struct firmware *file = opaque;
    if (!file_range(file, buffer, size, offset))
        return NV_ERR_INVALID_ARGUMENT;
    if (file->mapping != 0)
        return NV_ERR_NOT_SUPPORTED;
    if (size == 0)
        return NV_OK;
    return aether_memory_write(file->memory, offset, buffer, (size_t)size) ==
                   AETHER_OK
               ? NV_OK
               : NV_ERR_OPERATING_SYSTEM;
}

NV_STATUS NV_API_CALL os_open_and_read_file(const char *path, NvU8 *buffer,
                                            NvU64 size) {
    void *file;
    NV_STATUS status = os_open_readonly_file(path, &file);
    if (status == NV_OK) {
        status = os_read_file(file, buffer, size, 0);
        os_close_file(file);
    }
    return status;
}
