/* What everything above is measured against: a call that does no work and moves
 * no bytes, made from a high address like the rest of the benchmark. */
static int bench_high_clock(void) {
    const uint32_t address = UINT32_C(0x30000000);
    const uint32_t code[] = {
        (AETHER_NATIVE_SYSCALL_TAG & 0xfffff000U) | 0x8b7U, /* lui a7, tag */
        (AETHER_SYS_CLOCK << 20) | 0x88893U,                /* addi a7, clock */
        0x513U,                                             /* li a0, 0 */
        0x593U,                                             /* li a1, 0 */
        0x73U,                                              /* ecall */
        0x8067U,                                            /* ret */
    };

    int64_t memory = aether_memory_create(AETHER_PAGE_SIZE,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return -1;
    int64_t staging = aether_map_any(0, (uint64_t)memory, 0, AETHER_PAGE_SIZE,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (staging < 0)
        return -1;

    memcpy((void *)(uintptr_t)staging, code, sizeof(code));
    if (aether_unmap(0, (uint64_t)staging, AETHER_PAGE_SIZE) != AETHER_OK ||
        aether_memory_seal((uint64_t)memory) != AETHER_OK ||
        aether_map_fixed(0, address, (uint64_t)memory, 0, AETHER_PAGE_SIZE,
                         AETHER_PROT_READ | AETHER_PROT_EXECUTE) != AETHER_OK)
        return -1;

    int64_t (*probe)(void) = (void *)(uintptr_t)address;
    int64_t first = probe(), last = first;
    double start = now_seconds();
    for (unsigned int i = 0; i < BASELINE_LOOPS; ++i)
        last = probe();
    double elapsed = now_seconds() - start;

    if (first <= 0 || last < first ||
        aether_unmap(0, address, AETHER_PAGE_SIZE) != AETHER_OK ||
        aether_destroy_handle((uint64_t)memory) != AETHER_OK)
        return -1;

    printf(
        "bench: %-12s %10.3f us/call  (%u high-address syscalls in %.3f s)\n",
        "high-clock", elapsed * 1000000.0 / BASELINE_LOOPS, BASELINE_LOOPS,
        elapsed);
    fflush(stdout);
    return 0;
}
