#include <aether/bpf.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static bool read_bytes(const void *context, size_t offset, void *output,
                       size_t size) {
    memcpy(output, (const unsigned char *)context + offset, size);
    return true;
}

int main(void) {
    /* udev's first check: the libudev magic is a network-order word at 8. */
    const struct ubpf_instruction udev[] = {
        {0x20, 0, 0, 8},  {0x15, 1, 0, 0xfeedcafe}, {0x06, 0, 0, UINT32_MAX},
        {0x20, 0, 0, 24}, {0x15, 0, 1, 0x12345678}, {0x06, 0, 0, UINT32_MAX},
        {0x06, 0, 0, 0},
    };
    unsigned char record[32] = {0};
    assert(ubpf_validate(udev, sizeof(udev)));
    assert(ubpf_run(udev, 7, sizeof(record), record, read_bytes) == UINT32_MAX);
    const unsigned char magic[] = {0xfe, 0xed, 0xca, 0xfe};
    memcpy(record + 8, magic, 4);
    assert(ubpf_run(udev, 7, sizeof(record), record, read_bytes) == 0);
    const unsigned char subsystem[] = {0x12, 0x34, 0x56, 0x78};
    memcpy(record + 24, subsystem, 4);
    assert(ubpf_run(udev, 7, sizeof(record), record, read_bytes) == UINT32_MAX);
    assert(ubpf_run(udev, 7, 27, record, read_bytes) == 0);

    struct ubpf_instruction malformed[] = {{0x05, 0, 0, 1}, {0x06, 0, 0, 1}};
    assert(!ubpf_validate(malformed, sizeof(malformed)));
    malformed[0] = (struct ubpf_instruction){0x15, 1, 0, 0};
    assert(!ubpf_validate(malformed, sizeof(malformed)));
    malformed[0] = (struct ubpf_instruction){0x60, 0, 0, 16};
    assert(!ubpf_validate(malformed, sizeof(malformed)));
    malformed[0] = (struct ubpf_instruction){0x34, 0, 0, 0};
    assert(!ubpf_validate(malformed, sizeof(malformed)));
    malformed[0] = (struct ubpf_instruction){0x20, 0, 0, 0xfffff000};
    assert(!ubpf_validate(malformed, sizeof(malformed)));
    assert(!ubpf_validate(udev, sizeof(udev) - 1));
    assert(!ubpf_validate(NULL, 0));

    const struct ubpf_instruction overflow[] = {
        {0x01, 0, 0, UINT32_MAX}, {0x40, 0, 0, 2}, {0x16, 0, 0, 0}};
    assert(ubpf_validate(overflow, sizeof(overflow)));
    assert(ubpf_run(overflow, 3, sizeof(record), record, read_bytes) == 0);
    puts("bpf: udev filtering, truncation and malformed programs passed");
    return 0;
}
