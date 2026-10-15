#include <sys/cachectl.h>
#include <sys/hwprobe.h>

static void write_test_code(unsigned char *code, uint32_t value) {
    const uint32_t instructions[] = {
        ((value + 0x800U) & 0xfffff000U) | 0x537U,
        ((value & 0xfffU) << 20) | 0x50513U,
        0x8067U,
    };
    memcpy(code, instructions, sizeof(instructions));
    __builtin___clear_cache((char *)code, (char *)code + sizeof(instructions));
}

static uintptr_t stack_guard(void) {
    extern uintptr_t __stack_chk_guard;
    return __stack_chk_guard;
}

static pid_t test_raw_clone(unsigned long flags, pid_t *parent, pid_t *child) {
    return syscall(SYS_clone, flags, NULL, parent, NULL, child);
}

static void *test_tls_worker(void *argument) {
    uint64_t value = (uintptr_t)argument;
    initialized_tls = value;
    for (int i = 0; i < 256; ++i) {
        sched_yield();
        if (initialized_tls != value ||
            aether_thread_pointer(AETHER_THREAD_READ_TLS, 0) !=
                (int64_t)(uintptr_t)__builtin_thread_pointer())
            return (void *)1;
    }
    return NULL;
}

static int check_segment_bases(void) {
    uint64_t value = initialized_tls;
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i)
        if (pthread_create(&threads[i], NULL, test_tls_worker,
                           (void *)(uintptr_t)(31 + i)) != 0)
            return 1;
    for (int i = 0; i < 4; ++i) {
        void *result;
        if (pthread_join(threads[i], &result) != 0 || result != NULL ||
            initialized_tls != value)
            return 2;
    }
    pid_t child = fork();
    if (child == 0)
        _exit(initialized_tls == value &&
                      aether_thread_pointer(AETHER_THREAD_READ_TLS, 0) ==
                          (int64_t)(uintptr_t)__builtin_thread_pointer()
                  ? 0
                  : 1);
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return 3;
    return 0;
}

extern long test_linux_gate_state(void);
__asm__(".text\n"
        ".balign 4\n"
        ".globl test_linux_gate_state\n"
        "test_linux_gate_state:\n"
        "addi sp, sp, -32\n"
        "sd ra, 0(sp)\n"
        "frcsr t0\n"
        "sd t0, 8(sp)\n"
        "li t0, 33\n"
        "fscsr t0\n"
        "li t0, 123\n"
        "fmv.d.x fa0, t0\n"
        "li t1, 456\n"
        "li t2, 789\n"
        "li a1, 11\n"
        "li a2, 22\n"
        "li a3, 33\n"
        "li a4, 44\n"
        "li a5, 55\n"
        "li a6, 66\n"
        "li a7, 172\n"
        "ecall\n"
        "li t3, 123\n"
        "bne t0, t3, 1f\n"
        "fmv.x.d t0, fa0\n"
        "bne t0, t3, 1f\n"
        "frcsr t0\n"
        "li t3, 33\n"
        "bne t0, t3, 1f\n"
        "li t3, 456\n"
        "bne t1, t3, 1f\n"
        "li t3, 789\n"
        "bne t2, t3, 1f\n"
        "li t3, 11\n"
        "bne a1, t3, 1f\n"
        "li t3, 22\n"
        "bne a2, t3, 1f\n"
        "li t3, 33\n"
        "bne a3, t3, 1f\n"
        "li t3, 44\n"
        "bne a4, t3, 1f\n"
        "li t3, 55\n"
        "bne a5, t3, 1f\n"
        "li t3, 66\n"
        "bne a6, t3, 1f\n"
        "li t3, 172\n"
        "bne a7, t3, 1f\n"
        "j 2f\n"
        "1: li a0, -1\n"
        "2: ld t0, 8(sp)\n"
        "fscsr t0\n"
        "ld ra, 0(sp)\n"
        "addi sp, sp, 32\n"
        "ret\n");

static int check_linux_instructions(void) {
    int descriptor = syscall(SYS_openat, (long)AT_FDCWD, "/dev/null",
                             (long)(O_RDWR | O_CLOEXEC | 0100000), 0L);
    if (descriptor < 0 || close(descriptor) != 0)
        return 1;
    errno = E2BIG;
    long pid = test_linux_gate_state();
    register long number __asm__("a7") = 9999;
    register long result __asm__("a0");
    __asm__ volatile("ecall" : "=r"(result) : "r"(number) : "memory");
    if (pid != getpid() || result != -ENOSYS || errno != E2BIG)
        return 2;
    struct riscv_hwprobe pairs[] = {
        {.key = RISCV_HWPROBE_KEY_BASE_BEHAVIOR},
        {.key = RISCV_HWPROBE_KEY_IMA_EXT_0},
        {.key = 9999},
    };
    if (syscall(SYS_riscv_hwprobe, pairs, 3UL, 0UL, NULL, 0UL) != 0 ||
        pairs[0].value != RISCV_HWPROBE_BASE_BEHAVIOR_IMA ||
        pairs[1].value != (RISCV_HWPROBE_IMA_FD | RISCV_HWPROBE_IMA_C) ||
        pairs[2].key != -1 || pairs[2].value != 0 ||
        syscall(SYS_riscv_hwprobe, NULL, 0UL, 0UL, NULL, 0UL) != 0 ||
        syscall(SYS_riscv_flush_icache, NULL, NULL, 0UL) != 0 ||
        syscall(SYS_riscv_flush_icache, NULL, NULL, 2UL) != -1 ||
        errno != EINVAL)
        return 3;
    uintptr_t pointer = (uintptr_t)__builtin_thread_pointer();
    if (aether_thread_pointer(AETHER_THREAD_WRITE_TLS, pointer) != 0 ||
        (uintptr_t)__builtin_thread_pointer() != pointer)
        return 4;
    return 0;
}
