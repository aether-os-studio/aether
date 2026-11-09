#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../../drivers/gpu/nvidia-open/copy.c"

/* A fake client: inside a request, user pointers index this buffer. */
static unsigned char client[64];
static bool requesting;
static size_t copies;

bool cdev_in_request(void) { return requesting; }

int cdev_copy_in(void *destination, uint64_t source, size_t length) {
    ++copies;
    if (source > sizeof(client) || length > sizeof(client) - source)
        return AETHER_FAULT;
    memcpy(destination, client + source, length);
    return AETHER_OK;
}

int cdev_copy_out(uint64_t destination, const void *source, size_t length) {
    ++copies;
    if (destination > sizeof(client) || length > sizeof(client) - destination)
        return AETHER_FAULT;
    memcpy(client + destination, source, length);
    return AETHER_OK;
}

int main(void) {
    unsigned char source[37], destination[37];
    memset(source, 0x8a, sizeof(source));
    assert(os_memcpy_from_user(NULL, NULL, 0) == NV_OK);
    assert(os_memcpy_to_user(NULL, source, 1) == NV_ERR_INVALID_ADDRESS);
    assert(os_memcpy_from_user(destination, NULL, 1) == NV_ERR_INVALID_ADDRESS);

    /* RM's own callers pass server pointers and copy directly. */
    memset(destination, 0, sizeof(destination));
    assert(os_memcpy_from_user(destination, source, sizeof(source)) == NV_OK);
    assert(memcmp(source, destination, sizeof(source)) == 0);
    memset(destination, 0, sizeof(destination));
    assert(nvkms_copyout((uintptr_t)destination, source, sizeof(source)) == 0);
    assert(memcmp(source, destination, sizeof(source)) == 0);
    assert(copies == 0);

    /* Inside a request every copy goes through the client's memory. */
    requesting = true;
    assert(os_memcpy_to_user((void *)(uintptr_t)8, source, sizeof(source)) ==
           NV_OK);
    assert(client[8] == 0x8a && client[8 + sizeof(source) - 1] == 0x8a);
    memset(destination, 0, sizeof(destination));
    assert(nvkms_copyin(destination, 8, sizeof(source)) == 0);
    assert(memcmp(source, destination, sizeof(source)) == 0);
    assert(nvkms_copyin(destination, 60, 8) != 0);
    assert(nvkms_copyout(60, source, 8) != 0);
    assert(os_memcpy_from_user(destination, (void *)(uintptr_t)60, 8) ==
           NV_ERR_INVALID_ADDRESS);
    assert(copies == 5);
    puts("NVIDIA user copies reach the requesting client and reject bad "
         "ranges");
    return 0;
}
