#ifndef SQLITE_AETHER_H
#define SQLITE_AETHER_H
#include <stdint.h>
/* Select the native filesystem endpoint before opening disk databases.
 * In-memory databases need no mount. The mount lasts until sqlite3_shutdown.
 * Returns an SQLite result code. */
int sqlite3_aether_mount(const char *service);

struct sqlite3_aether_io_counter {
    uint64_t calls, bytes, nanoseconds;
};

struct sqlite3_aether_io_stats {
    struct sqlite3_aether_io_counter read, write, flush, lock, metadata;
};

/* Start a fresh measurement, or stop and copy the counters to result. */
void sqlite3_aether_io_measure(struct sqlite3_aether_io_stats *result);

#endif
