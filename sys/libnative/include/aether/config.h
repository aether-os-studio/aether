#ifndef AETHER_CONFIG_H
#define AETHER_CONFIG_H
#include <aether/archive.h>
#include <aether/boot.h>
#include <stdbool.h>

int uarchive_map(const struct aether_bootstrap *boot,
                 struct aether_archive *archive);
void uarchive_unmap(struct aether_archive *archive);
bool uequal(const char *a, const char *b);
bool umatches(const char *pattern, const char *text);
bool udecimal(const char *text, uint64_t *value);

/* Tokens refer to storage owned by this line until uline_free. */
struct uline {
    char *text;
    char **words;
    size_t count;
};
int uline_next(const struct aether_archive_entry *file, size_t *cursor,
               struct uline *line);
void uline_free(struct uline *line);
#endif
