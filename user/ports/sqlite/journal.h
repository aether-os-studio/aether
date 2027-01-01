#ifndef AETHER_SQLITE_JOURNAL_H
#define AETHER_SQLITE_JOURNAL_H
#include <stdint.h>

/* Private file control for a rollback journal record. Other VFSes can
 * return SQLITE_NOTFOUND to use the ordinary writes. */
#define AETHER_SQLITE_FCNTL_JOURNAL_RECORD 0x41455401

struct aether_sqlite_journal_record {
    int64_t offset;
    const void *page;
    uint32_t page_size;
    uint8_t number[4], checksum[4];
};
#endif
