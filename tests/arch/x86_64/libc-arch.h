extern long test_linux_gate_state(void);
static pid_t test_raw_clone(unsigned long flags, pid_t *parent, pid_t *child) {
    return syscall(SYS_clone, flags, NULL, parent, child, NULL);
}
/* mov eax, immediate; ret -- exercise executable anonymous pages in the
 * guest, including instruction visibility after replacing their backing. */
static void write_test_code(unsigned char *code, uint32_t value) {
    code[0] = 0xb8;
    memcpy(code + 1, &value, sizeof(value));
    code[5] = 0xc3;
    __builtin___clear_cache((char *)code, (char *)code + 6);
}

static uint64_t test_gs_value(void) {
    uint64_t value;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(value) : : "memory");
    return value;
}

static void *test_gs_worker(void *argument) {
    uint64_t value = (uintptr_t)argument, base;
    if (syscall(SYS_arch_prctl, 0x1001L, &value) != 0)
        return (void *)1;
    for (int i = 0; i < 256; ++i) {
        sched_yield();
        if (test_gs_value() != value ||
            syscall(SYS_arch_prctl, 0x1004L, &base) != 0 ||
            base != (uintptr_t)&value)
            return (void *)2;
    }
    return NULL;
}

static volatile sig_atomic_t test_gs_signal_seen;
static void test_gs_signal(int number) {
    if (number == SIGUSR1 && test_gs_value() == 17)
        test_gs_signal_seen = 1;
}

static int check_segment_bases(void) {
    uint64_t original, fs, value = 17, observed;
    if (syscall(SYS_arch_prctl, 0x1004L, &original) != 0 ||
        syscall(SYS_arch_prctl, 0x1003L, &fs) != 0 ||
        fs != (uintptr_t)__builtin_thread_pointer() ||
        syscall(SYS_arch_prctl, 0x1002L, fs) != 0 ||
        syscall(SYS_arch_prctl, 0x1001L, &value) != 0)
        return 1;
    /* Use the Linux instruction gateway as RLBox's runtime does. */
    long number = SYS_arch_prctl;
    __asm__ volatile("syscall"
                     : "+a"(number)
                     : "D"(0x1004L), "S"(&observed)
                     : "rcx", "r11", "memory");
    if (number != 0 || observed != (uintptr_t)&value || test_gs_value() != 17)
        return 2;
    struct sigaction action = {.sa_handler = test_gs_signal}, previous;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, &previous) != 0 || raise(SIGUSR1) != 0 ||
        !test_gs_signal_seen || test_gs_value() != 17 ||
        sigaction(SIGUSR1, &previous, NULL) != 0)
        return 3;
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i)
        if (pthread_create(&threads[i], NULL, test_gs_worker,
                           (void *)(uintptr_t)(31 + i)) != 0)
            return 4;
    for (int i = 0; i < 4; ++i) {
        void *result;
        if (pthread_join(threads[i], &result) != 0 || result != NULL ||
            test_gs_value() != 17)
            return 5;
    }
    pid_t child = fork();
    if (child == 0) {
        if (test_gs_value() != 17)
            _exit(1);
        value = 53;
        sched_yield();
        _exit(test_gs_value() == 53 ? 0 : 2);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0 || test_gs_value() != 17)
        return 6;
    if (syscall(SYS_arch_prctl, 0x1001L, UINT64_MAX) != -1 ||
        test_gs_value() != 17 ||
        syscall(SYS_arch_prctl, 0x1001L, original) != 0)
        return 7;
    return 0;
}

/* A raw syscall may occur in a leaf function's red zone and must preserve
 * argument registers, vector registers and condition flags. */
__asm__(".text\n"
        ".globl test_linux_gate_state\n"
        "test_linux_gate_state:\n"
        "pushq %rbx\n"
        "movabsq $0x123456789abcdef0, %rbx\n"
        "movq %rbx, -8(%rsp)\n"
        "movq %rbx, %xmm0\n"
        "movq $11, %rdi\n"
        "movq $22, %rsi\n"
        "movq $33, %rdx\n"
        "movq $44, %r10\n"
        "movq $55, %r8\n"
        "movq $66, %r9\n"
        "movq $39, %rax\n"
        "stc\n"
        "syscall\n"
        "jnc 1f\n"
        "cmpq $11, %rdi\n"
        "jne 1f\n"
        "cmpq $22, %rsi\n"
        "jne 1f\n"
        "cmpq $33, %rdx\n"
        "jne 1f\n"
        "cmpq $44, %r10\n"
        "jne 1f\n"
        "cmpq $55, %r8\n"
        "jne 1f\n"
        "cmpq $66, %r9\n"
        "jne 1f\n"
        "cmpq %rbx, -8(%rsp)\n"
        "jne 1f\n"
        "movq %xmm0, %rdi\n"
        "cmpq %rbx, %rdi\n"
        "jne 1f\n"
        "popq %rbx\n"
        "ret\n"
        "1: movq $-1, %rax\n"
        "popq %rbx\n"
        "ret\n");

/* The stack guard, read where the compiler reads it: on x86_64 it is the
 * `stack_guard` word of the thread control block, at `%fs:0x28`, and there is
 * no symbol for it. */
static uintptr_t stack_guard(void) {
    uintptr_t guard;
    __asm__ volatile("movq %%fs:0x28, %0" : "=r"(guard));
    return guard;
}

static int check_linux_instructions(void) {
    int raw_file = syscall(SYS_open, "/dev/null",
                           (long)(O_RDWR | O_CLOEXEC | 0100000), 0L);
    if (raw_file < 0 || close(raw_file) != 0)
        return 1;
    long raw_pid = SYS_getpid, raw_tid = SYS_gettid, raw_unknown = 9999;
    uint64_t vector = UINT64_C(0xabcdef0123456789), observed;
    errno = E2BIG;
    __asm__ volatile("movq %2, %%xmm7\n\tsyscall\n\tmovq %%xmm7, %1"
                     : "+a"(raw_pid), "=m"(observed)
                     : "m"(vector)
                     : "rcx", "r11", "xmm7", "memory");
    __asm__ volatile("syscall" : "+a"(raw_tid) : : "rcx", "r11", "memory");
    __asm__ volatile("syscall" : "+a"(raw_unknown) : : "rcx", "r11", "memory");
    if (raw_pid != getpid() || raw_tid != getpid() || observed != vector ||
        test_linux_gate_state() != getpid() || raw_unknown != -ENOSYS ||
        errno != E2BIG)
        return 1;
    return 0;
}
