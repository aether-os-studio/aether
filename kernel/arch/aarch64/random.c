#include <arch/aarch64.h>
#include <aether/types.h>

/* FEAT_RNG: ID_AA64ISAR0_EL1.RNDR, bits 63:60. */
static bool rndr_supported(void) {
    return (read_sysreg(id_aa64isar0_el1) >> 60) != 0;
}

int arch_random_read(void *buffer, size_t length) {
    if (!rndr_supported())
        return arch_timing_random_read(buffer, length);
    uint8_t *bytes = buffer;
    while (length != 0) {
        uint64_t value = 0;
        bool ready = false;
        /* RNDR clears NZCV on success and sets Z when it has nothing. */
        for (unsigned int retry = 0; retry < 16 && !ready; ++retry) {
            uint64_t failed;
            __asm__ volatile("mrs %0, s3_3_c2_c4_0\ncset %1, eq"
                             : "=r"(value), "=r"(failed)::"cc");
            ready = failed == 0;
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
