#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/gpu/nvidia-open/firmware.c"

static const struct aether_bootstrap boot = {.initramfs = 7,
                                             .initramfs_size = 5001};
static char image[8192], bytes[8];
static unsigned int allocations, mappings;
static bool no_boot, no_memory, no_mapping, bad_archive, missing;
static size_t file_size = sizeof(bytes);
static uint32_t file_mode = 0100644;
static const char *expected_path;
static int memory_error;
static bool transfer_error;
static unsigned int memory_objects;

struct test_memory {
    uint8_t *bytes;
    size_t size;
};

int64_t aether_memory_create(size_t size, uint32_t protections) {
    assert(size != 0 && protections == (AETHER_PROT_READ | AETHER_PROT_WRITE));
    if (memory_error != 0)
        return memory_error;
    struct test_memory *memory = malloc(sizeof(*memory));
    assert(memory != NULL);
    memory->bytes = calloc(1, size);
    assert(memory->bytes != NULL);
    memory->size = size;
    ++memory_objects;
    return (int64_t)(uintptr_t)memory;
}

int aether_destroy_handle(aether_handle_t handle) {
    struct test_memory *memory = (void *)(uintptr_t)handle;
    assert(memory_objects != 0 && memory != NULL);
    --memory_objects;
    free(memory->bytes);
    free(memory);
    return AETHER_OK;
}

int aether_memory_read(aether_handle_t handle, uint64_t offset, void *buffer,
                       size_t size) {
    struct test_memory *memory = (void *)(uintptr_t)handle;
    assert(offset <= memory->size && size <= memory->size - offset);
    if (transfer_error)
        return AETHER_FAULT;
    memcpy(buffer, memory->bytes + offset, size);
    return AETHER_OK;
}

int aether_memory_write(aether_handle_t handle, uint64_t offset,
                        const void *buffer, size_t size) {
    struct test_memory *memory = (void *)(uintptr_t)handle;
    assert(offset <= memory->size && size <= memory->size - offset);
    if (transfer_error)
        return AETHER_FAULT;
    memcpy(memory->bytes + offset, buffer, size);
    return AETHER_OK;
}

const struct aether_bootstrap *aether_entry_bootstrap(void) {
    return no_boot ? NULL : &boot;
}

void *ucalloc(size_t count, size_t size) {
    if (no_memory)
        return NULL;
    void *pointer = calloc(count, size);
    assert(pointer != NULL);
    ++allocations;
    return pointer;
}

void ufree(void *pointer) {
    assert(pointer != NULL && allocations != 0);
    --allocations;
    free(pointer);
}

int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       size_t offset, size_t size, uint32_t protections) {
    assert(space == 0 && memory == 7 && offset == 0 && size == sizeof(image));
    assert(protections == AETHER_PROT_READ);
    if (no_mapping)
        return AETHER_NO_MEMORY;
    ++mappings;
    return (int64_t)(uintptr_t)image;
}

int aether_unmap(aether_handle_t space, uint64_t address, size_t size) {
    assert(space == 0 && address == (uintptr_t)image && size == sizeof(image));
    assert(mappings != 0);
    --mappings;
    return AETHER_OK;
}

int aether_archive_open(struct aether_archive *archive, const void *data,
                        size_t size) {
    assert(data == image && size == boot.initramfs_size);
    *archive = (struct aether_archive){.data = data, .size = size};
    return bad_archive ? AETHER_INVALID : AETHER_OK;
}

int aether_archive_find(const struct aether_archive *archive, const char *path,
                        struct aether_archive_entry *entry) {
    assert(archive->data == (const uint8_t *)image);
    assert(strcmp(path, expected_path) == 0);
    *entry = (struct aether_archive_entry){
        .data = (const uint8_t *)bytes, .size = file_size, .mode = file_mode};
    return missing ? AETHER_NOT_FOUND : AETHER_OK;
}

static const void *load(nv_firmware_type_t type,
                        nv_firmware_chip_family_t family, bool success) {
    const void *data = (void *)1;
    NvU32 size = 1;
    const void *handle = nv_get_firmware(NULL, type, family, &data, &size);
    if (success)
        assert(handle != NULL && data == bytes && size == sizeof(bytes));
    else
        assert(handle == NULL && data == NULL && size == 0);
    return handle;
}

static void readonly_files(void) {
    void *file = (void *)1;
    NvU8 buffer[sizeof(bytes)];
    expected_path = "lib/test.bin";
    file_mode = 0100644;
    for (size_t i = 0; i < sizeof(bytes); ++i)
        bytes[i] = (char)i;
    assert(os_open_readonly_file("/lib/test.bin", &file) == NV_OK);
    assert(file != NULL && mappings == 1 && allocations == 1);
    assert(os_read_file(file, buffer, sizeof(buffer), 0) == NV_OK);
    assert(!memcmp(buffer, bytes, sizeof(bytes)));
    assert(os_read_file(file, buffer, 3, 2) == NV_OK);
    assert(!memcmp(buffer, bytes + 2, 3));
    assert(os_read_file(file, buffer, 1, sizeof(bytes)) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(os_write_file(file, buffer, 1, 0) == NV_ERR_NOT_SUPPORTED);
    assert(os_read_file(file, NULL, 0, sizeof(bytes)) == NV_OK);
    os_close_file(file);
    os_close_file(NULL);
    assert(os_open_and_read_file("lib/test.bin", buffer, sizeof(buffer)) ==
           NV_OK);
    assert(!memcmp(buffer, bytes, sizeof(bytes)));
    assert(os_open_and_read_file("lib/test.bin", buffer, sizeof(buffer) + 1) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(mappings == 0 && allocations == 0);
    file_size = 0;
    assert(os_open_readonly_file("lib/test.bin", &file) == NV_OK);
    assert(os_read_file(file, NULL, 0, 0) == NV_OK);
    os_close_file(file);
    file_size = sizeof(bytes);
    missing = true;
    file = (void *)1;
    assert(os_open_readonly_file("lib/test.bin", &file) ==
           NV_ERR_OBJECT_NOT_FOUND);
    assert(file == NULL);
    missing = false;
    assert(os_open_readonly_file(NULL, &file) == NV_ERR_INVALID_ARGUMENT);
    assert(file == NULL);
    assert(os_open_readonly_file("/", &file) == NV_ERR_INVALID_ARGUMENT);
    assert(os_open_readonly_file("lib/test.bin", NULL) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(mappings == 0 && allocations == 0);
}

static void temporary_files(void) {
    void *first, *second;
    assert(os_allocate_temporary_file(&first, 9001) == NV_OK);
    assert(os_allocate_temporary_file(&second, 9001) == NV_OK);
    assert(memory_objects == 2 && allocations == 2);
    NvU8 written[517], readback[517];
    for (size_t i = 0; i < sizeof(written); ++i)
        written[i] = (NvU8)i;
    assert(os_write_file(first, written, sizeof(written), 4093) == NV_OK);
    assert(os_read_file(first, readback, sizeof(readback), 4093) == NV_OK);
    assert(!memcmp(written, readback, sizeof(written)));
    memset(readback, 1, sizeof(readback));
    assert(os_read_file(second, readback, sizeof(readback), 4093) == NV_OK);
    for (size_t i = 0; i < sizeof(readback); ++i)
        assert(readback[i] == 0);
    assert(os_write_file(first, written, 1, 9000) == NV_OK);
    assert(os_write_file(first, written, 1, 9001) == NV_ERR_INVALID_ARGUMENT);
    assert(os_read_file(first, readback, UINT64_MAX, 0) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(os_read_file(first, readback, 1, UINT64_MAX) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(os_read_file(first, NULL, 1, 0) == NV_ERR_INVALID_ARGUMENT);
    assert(os_write_file(first, NULL, 1, 0) == NV_ERR_INVALID_ARGUMENT);
    assert(os_read_file(first, (void *)UINTPTR_MAX, 1, 0) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(os_read_file(NULL, readback, 1, 0) == NV_ERR_INVALID_ARGUMENT);
    assert(os_write_file(NULL, written, 1, 0) == NV_ERR_INVALID_ARGUMENT);
    assert(os_read_file(first, NULL, 0, 9001) == NV_OK);
    assert(os_write_file(first, NULL, 0, 9001) == NV_OK);
    transfer_error = true;
    assert(os_read_file(first, readback, 1, 0) == NV_ERR_OPERATING_SYSTEM);
    assert(os_write_file(first, written, 1, 0) == NV_ERR_OPERATING_SYSTEM);
    transfer_error = false;
    os_close_file(first);
    os_close_file(second);
    assert(memory_objects == 0 && allocations == 0);
    assert(os_allocate_temporary_file(&first, 0) == NV_OK);
    assert(os_read_file(first, NULL, 0, 0) == NV_OK);
    assert(os_write_file(first, NULL, 0, 0) == NV_OK);
    assert(memory_objects == 0);
    os_close_file(first);
    assert(os_allocate_temporary_file(&first, UINT64_MAX) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(first == NULL);
    assert(os_allocate_temporary_file(NULL, 1) == NV_ERR_INVALID_ARGUMENT);
    no_memory = true;
    assert(os_allocate_temporary_file(&first, 1) == NV_ERR_NO_MEMORY);
    assert(first == NULL);
    no_memory = false;
    const int errors[] = {AETHER_NO_MEMORY, AETHER_FAULT};
    for (size_t i = 0; i < sizeof(errors) / sizeof(*errors); ++i) {
        memory_error = errors[i];
        assert(os_allocate_temporary_file(&first, 1) ==
               (memory_error == AETHER_NO_MEMORY ? NV_ERR_NO_MEMORY
                                                 : NV_ERR_OPERATING_SYSTEM));
        assert(first == NULL && memory_objects == 0 && allocations == 0);
    }
    memory_error = 0;
}

int main(void) {
    expected_path = "lib/firmware/nvidia/test/gsp_tu10x.bin";
    const void *first =
        load(NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_GA100, true);
    expected_path = "lib/firmware/nvidia/test/ucodes_ga10x.bin";
    const void *second =
        load(NV_FIRMWARE_TYPE_UCODES, NV_FIRMWARE_CHIP_FAMILY_GB20Y, true);
    assert(mappings == 2 && allocations == 2);
    nv_put_firmware(first);
    nv_put_firmware(second);
    nv_put_firmware(NULL);
    assert(mappings == 0 && allocations == 0);

    (void)load(NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_NULL, false);
    (void)load((nv_firmware_type_t)-1, NV_FIRMWARE_CHIP_FAMILY_GA100, false);
    expected_path = "lib/firmware/nvidia/test/gsp_ga10x.bin";
    bool *failures[] = {&no_boot, &no_memory, &no_mapping, &bad_archive,
                        &missing};
    for (size_t index = 0; index < sizeof(failures) / sizeof(failures[0]);
         ++index) {
        *failures[index] = true;
        (void)load(NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_GA10X, false);
        *failures[index] = false;
        assert(mappings == 0 && allocations == 0);
    }
    file_size = 0;
    (void)load(NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_GA10X, false);
    file_size = (size_t)UINT32_MAX + 1U;
    (void)load(NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_GA10X, false);
    file_size = sizeof(bytes);
    file_mode = 0040755;
    (void)load(NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_GA10X, false);
    assert(mappings == 0 && allocations == 0);
    readonly_files();
    temporary_files();
    puts("nvidia: firmware selection, read-only mapping and rollback passed");
    return 0;
}
