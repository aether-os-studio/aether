#include <aether/boot.h>
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <sqlite-aether.h>
#include <sqlite3.h>
#include <stdbool.h>

#define NS_PER_SECOND UINT64_C(1000000000)

static uint64_t now(void) {
    return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
}

static void log(const char *format, ...) {
    char line[256];
    va_list args;
    va_start(args, format);
    int length = uvsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length > 0 && (size_t)length < sizeof(line))
        (void)aether_log_print(AETHER_LOG_INFO, line, (size_t)length);
}

static void counter(const char *label, struct sqlite3_aether_io_counter c) {
    if (c.calls)
        log("  %s: %llu calls, %llu bytes, %.3f ms", label,
            (unsigned long long)c.calls, (unsigned long long)c.bytes,
            (double)c.nanoseconds / 1000000.0);
}

static void report(const char *name, unsigned operations, uint64_t elapsed) {
    struct sqlite3_aether_io_stats stats;
    sqlite3_aether_io_measure(&stats);
    double seconds = (double)elapsed / NS_PER_SECOND;
    log("sqlite %s: %u operations in %.3f ms, %.0f ops/s", name, operations,
        seconds * 1000, elapsed ? operations / seconds : 0.0);
    counter("read RPC", stats.read);
    counter("write RPC", stats.write);
    counter("flush RPC", stats.flush);
    counter("lock RPC", stats.lock);
    counter("metadata RPC", stats.metadata);
}

static int execute(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, NULL, NULL, NULL);
}

static int insert(sqlite3 *db, unsigned rows, unsigned batch) {
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "INSERT INTO t VALUES (?1, ?2)", -1, &stmt,
                                NULL);
    char payload[128];
    memset(payload, 'x', sizeof(payload));
    for (unsigned i = 0; !rc && i < rows; ++i) {
        if (batch > 1 && i % batch == 0)
            rc = execute(db, "BEGIN IMMEDIATE");
        if (!rc)
            rc = sqlite3_bind_int(stmt, 1, (int)i + 1);
        if (!rc)
            rc = sqlite3_bind_text(stmt, 2, payload, sizeof(payload),
                                   SQLITE_STATIC);
        if (rc)
            break;
        rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            break;
        rc = sqlite3_reset(stmt);
        if (!rc && batch > 1 && ((i + 1) % batch == 0 || i + 1 == rows))
            rc = execute(db, "COMMIT");
    }
    sqlite3_finalize(stmt);
    return rc;
}

static int reads(sqlite3 *db, unsigned rows, unsigned count, unsigned batch) {
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT length(body) FROM t WHERE id=?1",
                                -1, &stmt, NULL);
    uint32_t index = 1;
    for (unsigned i = 0; !rc && i < count; ++i) {
        if (batch > 1 && i % batch == 0) {
            rc = execute(db, "BEGIN");
            if (rc)
                break;
        }
        index = index * UINT32_C(1664525) + UINT32_C(1013904223);
        rc = sqlite3_bind_int(stmt, 1, (int)(index % rows) + 1);
        if (rc)
            break;
        if (sqlite3_step(stmt) != SQLITE_ROW ||
            sqlite3_column_int(stmt, 0) != 128 ||
            sqlite3_step(stmt) != SQLITE_DONE) {
            rc = SQLITE_ERROR;
            break;
        }
        rc = sqlite3_reset(stmt);
        if (!rc && batch > 1 && ((i + 1) % batch == 0 || i + 1 == count))
            rc = execute(db, "COMMIT");
    }
    sqlite3_finalize(stmt);
    return rc;
}

static int verified(sqlite3 *db, unsigned rows) {
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT count(*) FROM t", -1, &stmt, NULL);
    if (!rc && (sqlite3_step(stmt) != SQLITE_ROW ||
                sqlite3_column_int(stmt, 0) != (int)rows))
        rc = SQLITE_CORRUPT;
    sqlite3_finalize(stmt);
    if (!rc)
        rc = sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &stmt, NULL);
    if (!rc) {
        if (sqlite3_step(stmt) != SQLITE_ROW) {
            rc = SQLITE_CORRUPT;
        } else {
            const unsigned char *result = sqlite3_column_text(stmt, 0);
            if (!result || sqlite3_column_bytes(stmt, 0) != 2 ||
                memcmp(result, "ok", 2))
                rc = SQLITE_CORRUPT;
        }
        sqlite3_finalize(stmt);
    }
    return rc;
}

static int workload(const char *file, const char *label, unsigned rows,
                    unsigned batch, bool disk) {
    sqlite3 *db = NULL;
    int rc = sqlite3_open(file, &db);
    if (!rc)
        rc = execute(db, "PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL; "
                         "DROP TABLE IF EXISTS t; "
                         "CREATE TABLE t(id INTEGER PRIMARY KEY, body TEXT)");
    if (!rc) {
        sqlite3_aether_io_measure(NULL);
        uint64_t start = now();
        rc = insert(db, rows, batch);
        report(label, rows, now() - start);
    }
    if (!rc && disk) {
        sqlite3_close(db);
        db = NULL;
        rc = sqlite3_open_v2(file, &db, SQLITE_OPEN_READONLY, NULL);
    }
    if (!rc && batch > 1) {
        unsigned count = disk ? 20000 : 100000;
        sqlite3_aether_io_measure(NULL);
        uint64_t start = now();
        rc = reads(db, rows, count, 1);
        report(disk ? "ext2 point reads" : "memory point reads", count,
               now() - start);
        if (!rc && disk) {
            rc = execute(db, "PRAGMA shrink_memory");
            if (!rc) {
                sqlite3_aether_io_measure(NULL);
                start = now();
                rc = reads(db, rows, count, 1000);
                report("ext2 point reads (1000/transaction)", count,
                       now() - start);
            }
            if (!rc)
                rc = execute(db,
                             "PRAGMA cache_size=-8192; PRAGMA shrink_memory");
            if (!rc) {
                sqlite3_aether_io_measure(NULL);
                start = now();
                rc = reads(db, rows, count, 1000);
                report("ext2 point reads (1000/transaction, 8 MiB cache)",
                       count, now() - start);
            }
        }
    }
    if (!rc)
        rc = verified(db, rows);
    if (rc)
        log("sqlite %s failed (%d), %s", label, rc, sqlite3_errmsg(db));
    sqlite3_close(db);
    return rc;
}

int aether_main(const struct aether_bootstrap *boot) {
    (void)boot;
    int rc = workload(":memory:", "memory inserts (1000/transaction)", 100000,
                      1000, false);
    if (!rc)
        rc = sqlite3_aether_mount("fs/0");
    if (!rc)
        rc = workload("/batched.db", "ext2 inserts (1000/transaction)", 20000,
                      1000, true);
    if (!rc)
        rc = workload("/autocommit.db", "ext2 inserts (1/transaction)", 1000, 1,
                      true);
    if (!rc)
        log("sqlite: pressure benchmark passed");
    sqlite3_shutdown();
    return rc;
}
