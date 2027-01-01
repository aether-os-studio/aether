#include "sqlite-aether.h"
#include <aether/boot.h>
#include <aether/output.h>
#include <aether/string.h>
#include <sqlite3.h>

static int output(struct aether_output *out, const char *text) {
    return aether_output_write(out, text, strlen(text));
}

static int print_row(void *context, int count, char **values, char **names) {
    (void)names;
    struct aether_output *out = context;
    for (int i = 0; i < count; ++i) {
        if ((i && output(out, "|")) ||
            output(out, values[i] ? values[i] : "NULL"))
            return 1;
    }
    return output(out, "\n") != AETHER_OK;
}

static int run(const struct aether_bootstrap *boot, struct aether_output *out,
               struct aether_output *error) {
    const char *const *args = (const void *)(uintptr_t)boot->argv;
    bool memory = boot->argument_count >= 2 && strlen(args[1]) == 8 &&
                  memcmp(args[1], ":memory:", 8) == 0;
    unsigned first = memory ? 2 : 3;
    if (boot->argument_count <= first) {
        (void)output(error, "usage: sqlite3 :memory: SQL ...\n"
                            "       sqlite3 FS-SERVICE DB-PATH SQL ...\n");
        return 1;
    }
    sqlite3 *db = NULL;
    int rc = memory ? SQLITE_OK : sqlite3_aether_mount(args[1]);
    if (!rc)
        rc = sqlite3_open(args[first - 1], &db);
    for (unsigned i = first; !rc && i < boot->argument_count; ++i)
        rc = sqlite3_exec(db, args[i], print_row, out, NULL);
    if (rc) {
        (void)output(error, db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
        (void)output(error, "\n");
    }
    sqlite3_close(db);
    sqlite3_shutdown();
    return rc;
}

int aether_main(const struct aether_bootstrap *boot) {
    struct aether_output out, error;
    int rc = aether_output_open(&out, boot, AETHER_OUTPUT_NORMAL);
    if (rc)
        return rc;
    rc = aether_output_open(&error, boot, AETHER_OUTPUT_ERROR);
    if (!rc) {
        rc = run(boot, &out, &error);
        aether_output_close(&error);
    }
    aether_output_close(&out);
    return rc;
}
