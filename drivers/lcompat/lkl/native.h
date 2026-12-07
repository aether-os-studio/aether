#ifndef LCOMPAT_NATIVE_H
#define LCOMPAT_NATIVE_H

#include <aether/archive.h>
#include <aether/boot.h>
#include <aether/format.h>
#include <aether/umalloc.h>
#include <stdbool.h>

void lcompat_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
int lcompat_errno(int64_t status);
void lcompat_delay(uint64_t ns);
bool lcompat_decimal(const char *text, const char **end, uint32_t *value);
int lcompat_archive_open(const struct aether_bootstrap *boot,
                         struct aether_archive *archive);
void lcompat_archive_close(const struct aether_archive *archive);
bool lcompat_matches(const char *text, const char *const *aliases);
int lcompat_spawn(const struct aether_bootstrap *boot,
                  const struct aether_archive *archive, const char *path,
                  const char *device, aether_handle_t *child);

#endif
