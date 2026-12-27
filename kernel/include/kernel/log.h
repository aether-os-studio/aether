#ifndef KERNEL_LOG_H
#define KERNEL_LOG_H

#include <kernel/base.h>

enum log_level { LOG_TRACE, LOG_DEBUG, LOG_INFO, LOG_WARN, LOG_ERROR };

struct memory;
uint64_t log_delegate(struct memory *owner);
void log_reclaim(struct memory *owner);

void log_write(enum log_level level, const char *message, size_t length);
void log_stream(enum log_level level, const char *message, size_t length);
void log_capture(const char *message, size_t length);
void log_printf(enum log_level level, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

/* The log as a thing that is read rather than printed -- what /dev/kmsg hands
 * back to userland. */
size_t log_read(uint64_t since, char *out, size_t capacity, uint64_t *sequence);
/* Whether there is a record at or after `since`, which is the same question
 * `log_read` answers by handing one over -- asked without handing anything
 * over, because a readiness probe asks it far more often than a reader asks for
 * a record. */
bool log_pending(uint64_t since);
/* The largest record this can hand back, so a caller can size its buffer. */
#define LOG_RECORD_MAX 640U

NORETURN void kernel_fatal(const char *message);

#endif
