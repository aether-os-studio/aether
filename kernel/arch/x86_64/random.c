#include <arch/platform.h>
#include <aether/types.h>

static bool rdrand_supported(void) {
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    return (ecx & (1U << 30)) != 0;
}

int arch_random_read(void *buffer, size_t length) {
    if (!rdrand_supported())
        return AETHER_NOT_SUPPORTED;
    uint8_t *bytes = buffer;
    while (length != 0) {
        uint64_t value = 0;
        bool ready = false;
        for (unsigned int retry = 0; retry < 16 && !ready; ++retry) {
            unsigned char success;
            __asm__ volatile("rdrand %0; setc %1"
                             : "=r"(value), "=qm"(success));
            ready = success != 0;
        }
        if (!ready)
            return AETHER_BUSY;
        size_t copied = MIN(length, sizeof(value));
        memcpy(bytes, &value, copied);
        bytes += copied;
        length -= copied;
    }
    return AETHER_OK;
}
