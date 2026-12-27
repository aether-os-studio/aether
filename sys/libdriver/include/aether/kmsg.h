#ifndef AETHER_KMSG_H
#define AETHER_KMSG_H

#include <aether/info.h>
#include <stdbool.h>

struct aether_kmsg {
    uint64_t priority;
    bool continuation;
    const char *text;
    size_t length;
    char record[AETHER_INFO_KMSG_MAX];
};

/* Advances the caller's sequence, including over records evicted while
 * this reader was busy. text is borrowed until the next record. */
int aether_kmsg_next(uint64_t *sequence, struct aether_kmsg *message);
#endif
