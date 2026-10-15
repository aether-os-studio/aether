#include <sys/hwprobe.h>

int __riscv_hwprobe(struct riscv_hwprobe *pairs, size_t count,
                    size_t cpusetsize, __RISCV_HWPROBE_CPUS_TYPE cpus,
                    unsigned int flags) {
    /* Optional extensions and per-CPU probing require kernel discovery. */
    if (flags != 0 || cpusetsize != 0 || cpus.__ul != NULL)
        return ENOSYS;
    if (count != 0 && pairs == NULL)
        return EFAULT;
    for (size_t i = 0; i < count; ++i) {
        switch (pairs[i].key) {
        case RISCV_HWPROBE_KEY_BASE_BEHAVIOR:
            pairs[i].value = RISCV_HWPROBE_BASE_BEHAVIOR_IMA;
            break;
        case RISCV_HWPROBE_KEY_IMA_EXT_0:
            pairs[i].value = RISCV_HWPROBE_IMA_FD | RISCV_HWPROBE_IMA_C;
            break;
        default:
            pairs[i].key = -1;
            pairs[i].value = 0;
            break;
        }
    }
    return 0;
}
libc_hidden_def(__riscv_hwprobe)
