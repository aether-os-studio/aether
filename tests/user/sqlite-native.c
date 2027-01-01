#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <sqlite-aether.h>
#include <sqlite3.h>

static int exec(sqlite3 *db, const char *sql, int expected) {
    int rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
    if (rc == expected)
        return AETHER_OK;
    const char *message = sqlite3_errmsg(db);
    (void)aether_log_print(AETHER_LOG_ERROR, message, strlen(message));
    return AETHER_FAULT;
}

static int check_value(sqlite3 *db, const char *sql, const char *expected) {
    sqlite3_stmt *statement = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &statement, NULL);
    if (!rc && sqlite3_step(statement) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(statement, 0);
        size_t length = strlen(expected);
        if (text && (size_t)sqlite3_column_bytes(statement, 0) == length &&
            memcmp(text, expected, length) == 0 &&
            sqlite3_step(statement) == SQLITE_DONE)
            rc = SQLITE_OK;
        else
            rc = SQLITE_ERROR;
    } else {
        rc = SQLITE_ERROR;
    }
    sqlite3_finalize(statement);
    return rc ? AETHER_FAULT : AETHER_OK;
}

static int exercise(void) {
    sqlite3 *writer = NULL, *reader = NULL, *late = NULL;
    int rc = sqlite3_open("/native.db", &writer);
    if (!rc)
        rc = exec(writer,
                  "CREATE TABLE t(v TEXT); "
                  "INSERT INTO t VALUES('persisted')",
                  SQLITE_OK);
    if (!rc)
        rc = sqlite3_open("/./native.db", &reader);
    if (!rc)
        rc = sqlite3_open("native.db", &late);
    if (!rc)
        rc = exec(reader, "BEGIN; SELECT * FROM t", SQLITE_OK);
    if (!rc)
        rc =
            exec(writer, "BEGIN IMMEDIATE; INSERT INTO t VALUES('rolled back')",
                 SQLITE_OK);
    if (!rc)
        rc = exec(late, "BEGIN IMMEDIATE", SQLITE_BUSY);
    if (!rc)
        rc = exec(writer, "COMMIT", SQLITE_BUSY);
    if (!rc)
        rc = exec(late, "SELECT * FROM t", SQLITE_BUSY);
    if (!rc)
        rc = exec(reader, "COMMIT", SQLITE_OK);
    if (!rc)
        rc = exec(writer, "ROLLBACK", SQLITE_OK);
    if (!rc)
        rc = check_value(late, "SELECT v FROM t", "persisted");
    sqlite3_close(late);
    sqlite3_close(reader);
    sqlite3_close(writer);
    return rc;
}

int aether_main(const struct aether_bootstrap *boot) {
    if (boot->argument_count > 2)
        return AETHER_INVALID;
    int rc = sqlite3_aether_mount("fs/0");
    if (rc)
        return rc;
    if (boot->argument_count == 1) {
        rc = exercise();
        if (!rc) {
            static const char text[] =
                "sqlite: rollback and lock contention passed";
            (void)aether_log_print(AETHER_LOG_INFO, text, sizeof(text) - 1);
        }
    } else {
        sqlite3 *db = NULL;
        rc = sqlite3_open_v2("native.db", &db, SQLITE_OPEN_READONLY, NULL);
        if (!rc)
            rc = check_value(db, "PRAGMA integrity_check", "ok");
        if (!rc)
            rc = check_value(db, "SELECT v FROM t", "persisted");
        sqlite3_close(db);
        if (!rc) {
            static const char text[] =
                "sqlite: reopened ext2 database and verified integrity";
            (void)aether_log_print(AETHER_LOG_INFO, text, sizeof(text) - 1);
        }
    }
    sqlite3_shutdown();
    return rc;
}
