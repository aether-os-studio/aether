#ifndef AETHER_BPF_H
#define AETHER_BPF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ubpf_instruction {
    uint16_t code;
    uint8_t yes;
    uint8_t no;
    uint32_t value;
};

/* Classic socket BPF. Callers own and synchronize the validated program.
 * The reader permits both contiguous records and packet buffer chains. */
bool ubpf_validate(const void *program, size_t bytes);
uint32_t ubpf_run(const struct ubpf_instruction *program, size_t count,
                  size_t length, const void *context,
                  bool (*read)(const void *, size_t, void *, size_t));

#endif
