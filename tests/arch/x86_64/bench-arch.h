/* What everything above is measured against: a call that does no work and moves
 * no bytes, and a clock read. */
static int bench_high_clock(void) {
    const uint64_t code_address = UINT64_C(0x600000000000);
    const unsigned char code[] = {0xb8,
                                  AETHER_SYS_CLOCK,
                                  (AETHER_NATIVE_SYSCALL_TAG >> 8) & 0xff,
                                  (AETHER_NATIVE_SYSCALL_TAG >> 16) & 0xff,
                                  (AETHER_NATIVE_SYSCALL_TAG >> 24) & 0xff,
                                  0x31,
                                  0xff,
                                  0x0f,
                                  0x05,
                                  0xc3};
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
        aether_map_fixed(0, code_address, (uint64_t)memory, 0, AETHER_PAGE_SIZE,
                         AETHER_PROT_READ | AETHER_PROT_EXECUTE) != AETHER_OK)
        return -1;
    int64_t (*probe)(void) = (void *)(uintptr_t)code_address;
    int64_t first = probe();
    double start = now_seconds();
    int64_t last = first;
    for (unsigned int index = 0; index < BASELINE_LOOPS; ++index)
        last = probe();
    double seconds = now_seconds() - start;
    if (first <= 0 || last < first ||
        aether_unmap(0, code_address, AETHER_PAGE_SIZE) != AETHER_OK ||
        aether_destroy_handle((uint64_t)memory) != AETHER_OK)
        return -1;
    printf(
        "bench: %-12s %10.3f us/call  (%u high-address syscalls in %.3f s)\n",
        "high-clock", seconds * 1000000.0 / (double)BASELINE_LOOPS,
        BASELINE_LOOPS, seconds);
    fflush(stdout);
    return 0;
}
