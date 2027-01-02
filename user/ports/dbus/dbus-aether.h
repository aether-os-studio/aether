#ifndef DBUS_AETHER_H
#define DBUS_AETHER_H

#include <aether/types.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct dbus_aether_stream;
struct aether_futex_wait;

/* Stream operations return an Aether status or the number of bytes moved.
 * The caller owns the stream. Close may run concurrently with a wait. Free
 * must run only after all other operations have returned. */
int dbus_aether_stream_open(const char *name, struct dbus_aether_stream **out);
void dbus_aether_stream_close(struct dbus_aether_stream *stream);
void dbus_aether_stream_free(struct dbus_aether_stream *stream);
int64_t dbus_aether_stream_read(struct dbus_aether_stream *stream, void *data,
                                size_t size);
int64_t dbus_aether_stream_write(struct dbus_aether_stream *stream,
                                 const void *data, size_t size);
/* Wait until the stream may make progress. An accompanying futex can
 * interrupt the wait. The deadline is a monotonic time in nanoseconds. */
int dbus_aether_stream_wait(struct dbus_aether_stream *stream, bool writing,
                            const struct aether_futex_wait *interrupt,
                            uint64_t deadline);

#ifdef __cplusplus
}
#endif
#endif
