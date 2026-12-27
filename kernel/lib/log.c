#include <kernel/log.h>
#include <arch/platform.h>
#include <kernel/spinlock.h>

static struct spinlock console_lock;

static void put_string(const char *string) {
    while (*string != '\0')
        arch_console_putc(*string++);
}

static bool begin_line(enum log_level level) {
    static const char *const colors[] = {"\033[90m", "\033[36m", "\033[32m",
                                         "\033[33m", "\033[31m"};
    static const char *const names[] = {"TRACE", "DEBUG", "INFO", "WARN",
                                        "ERROR"};
    if ((unsigned int)level >= ARRAY_SIZE(names))
        return false;
    put_string(colors[level]);
    arch_console_putc('[');
    put_string(names[level]);
    put_string("] ");
    return true;
}

/* How many records the log remembers, and how much of one it keeps. */
#define LOG_RECORDS 512
#define LOG_TEXT_MAX 480

/* One line of the log, as it is kept. */
struct log_record {
    uint64_t sequence;
    uint64_t usec;
    uint32_t priority;
    uint32_t length;
    bool stream;
    char text[LOG_TEXT_MAX];
};

static struct log_record log_records[LOG_RECORDS];
/* The sequence the next record will be given, and therefore the number one past
 * the newest that exists. */
static uint64_t log_next = 1;
static struct memory *console_owner;

/* Hand off at an exact record boundary. All records from this sequence
 * onward go through the user driver. Dropping the device restores boot I/O. */
uint64_t log_delegate(struct memory *owner) {
    uint64_t flags = spin_lock_irqsave(&console_lock);
    uint64_t since = 0;
    if (!console_owner) {
        console_owner = owner;
        since = log_next;
    }
    spin_unlock_irqrestore(&console_lock, flags);
    return since;
}

void log_reclaim(struct memory *owner) {
    uint64_t flags = spin_lock_irqsave(&console_lock);
    if (!owner || owner == console_owner)
        console_owner = NULL;
    spin_unlock_irqrestore(&console_lock, flags);
}

/* The priority a record carries, in the numbering a reader of /dev/kmsg knows:
 * the facility in the bits above the level. */
static uint32_t priority_of(enum log_level level) {
    static const uint32_t levels[] = {7, 7, 6, 4, 3};
    if ((unsigned int)level >= ARRAY_SIZE(levels))
        return 6;
    return levels[level];
}

/* Add one line to the ring. */
static void remember(enum log_level level, const char *text, size_t length,
                     bool stream) {
    /* A sequence of zero is what a reader means by "wherever the log begins",
     * so a log that had counted all the way round would hand out a number with
     * another meaning. */
    if (log_next == 0)
        return;
    if (!stream && length != 0 && text[length - 1] == '\n')
        --length;
    if (length > LOG_TEXT_MAX)
        length = LOG_TEXT_MAX;
    struct log_record *record = &log_records[(log_next - 1) % LOG_RECORDS];
    record->usec = arch_time_ns() / 1000;
    record->priority = priority_of(level);
    record->length = (uint32_t)length;
    record->stream = stream;
    for (size_t index = 0; index < length; ++index)
        record->text[index] = text[index] != '\0' ? text[index] : '?';
    /* The sequence goes last, and it is what makes the record exist: a reader
     * looks for a record by its number, so a slot whose number has not been
     * written yet is a slot no reader will pick up. */
    record->sequence = log_next++;
}

static void log_emit(enum log_level level, const char *text, size_t length) {
    uint64_t flags = spin_lock_irqsave(&console_lock);
    if (!console_owner && begin_line(level)) {
        for (size_t index = 0; index < length; ++index) {
            unsigned char character = (unsigned char)text[index];
            arch_console_putc(character == '\n' || character == '\t' ||
                                      (character >= 32 && character < 127)
                                  ? (char)character
                                  : '?');
        }
        put_string("\033[0m\n");
    }
    do {
        size_t count = MIN(length, (size_t)LOG_TEXT_MAX);
        remember(level, text, count, length > count);
        text += count;
        length -= count;
    } while (length != 0);
    spin_unlock_irqrestore(&console_lock, flags);
}

void log_write(enum log_level level, const char *message, size_t length) {
    log_emit(level, message, length);
}

void log_stream(enum log_level level, const char *message, size_t length) {
    uint64_t flags = spin_lock_irqsave(&console_lock);
    while (length != 0) {
        size_t count = MIN(length, (size_t)LOG_TEXT_MAX);
        if (!console_owner)
            for (size_t index = 0; index < count; ++index)
                arch_console_putc(message[index]);
        remember(level, message, count, true);
        message += count;
        length -= count;
    }
    spin_unlock_irqrestore(&console_lock, flags);
}

void log_capture(const char *message, size_t length) {
    uint64_t flags = spin_lock_irqsave(&console_lock);
    while (length != 0) {
        size_t count = MIN(length, (size_t)LOG_TEXT_MAX);
        remember(LOG_INFO, message, count, true);
        message += count;
        length -= count;
    }
    spin_unlock_irqrestore(&console_lock, flags);
}

/* A line being built rather than printed, so that the same bytes can be both
 * shown and kept. */
struct builder {
    char *text;
    size_t used;
};

static void build_char(struct builder *builder, char character) {
    if (builder->used < LOG_TEXT_MAX)
        builder->text[builder->used++] = character;
}

static void build_string(struct builder *builder, const char *string) {
    while (*string != '\0')
        build_char(builder, *string++);
}

/* How wide the argument a conversion reads is. A single `l` and `z` name the
 * target's own `long`, which is 32 bits on a 32-bit kernel. */
enum log_length {
    LOG_LENGTH_INT,
    LOG_LENGTH_LONG,
    LOG_LENGTH_LLONG,
};

static uint64_t read_unsigned(va_list *arguments, enum log_length length) {
    if (length == LOG_LENGTH_LLONG)
        return va_arg(*arguments, unsigned long long);
    if (length == LOG_LENGTH_LONG && sizeof(long) == sizeof(uint64_t))
        return va_arg(*arguments, unsigned long);
    return va_arg(*arguments, unsigned int);
}

static int64_t read_signed(va_list *arguments, enum log_length length) {
    if (length == LOG_LENGTH_LLONG)
        return va_arg(*arguments, long long);
    if (length == LOG_LENGTH_LONG && sizeof(long) == sizeof(uint64_t))
        return va_arg(*arguments, long);
    return va_arg(*arguments, int);
}

static void build_number(struct builder *builder, uint64_t value,
                         unsigned int base) {
    static const char digits[] = "0123456789abcdef";
    char buffer[32];
    size_t count = 0;
    do {
        buffer[count++] = digits[value % base];
        value /= base;
    } while (value != 0);
    while (count != 0)
        build_char(builder, buffer[--count]);
}

void log_printf(enum log_level level, const char *format, ...) {
    char line[LOG_TEXT_MAX];
    struct builder builder = {line, 0};
    va_list arguments;
    va_start(arguments, format);
    while (*format != '\0') {
        if (*format != '%') {
            build_char(&builder, *format++);
            continue;
        }
        ++format;
        enum log_length length = LOG_LENGTH_INT;
        if (*format == 'l') {
            length = LOG_LENGTH_LONG;
            ++format;
            if (*format == 'l') {
                length = LOG_LENGTH_LLONG;
                ++format;
            }
        } else if (*format == 'z') {
            length = LOG_LENGTH_LONG;
            ++format;
        }
        char kind = *format;
        if (kind == '\0')
            break;
        ++format;
        if (kind == 's') {
            const char *string = va_arg(arguments, const char *);
            build_string(&builder, string != NULL ? string : "(null)");
        } else if (kind == 'c') {
            build_char(&builder, (char)va_arg(arguments, int));
        } else if (kind == 'p') {
            build_string(&builder, "0x");
            build_number(&builder, (uintptr_t)va_arg(arguments, void *), 16);
        } else if (kind == 'u' || kind == 'x') {
            build_number(&builder, read_unsigned(&arguments, length),
                         kind == 'x' ? 16 : 10);
        } else if (kind == 'd') {
            int64_t value = read_signed(&arguments, length);
            if (value < 0)
                build_char(&builder, '-');
            build_number(&builder,
                         value < 0 ? -(uint64_t)value : (uint64_t)value, 10);
        } else {
            build_char(&builder, kind);
        }
    }
    va_end(arguments);
    log_emit(level, line, builder.used);
}

/* The sequence a read at `since` would actually start from. */
static uint64_t log_clamp(uint64_t since) {
    uint64_t oldest = log_next > LOG_RECORDS ? log_next - LOG_RECORDS : 1;
    return since < oldest ? oldest : since;
}

bool log_pending(uint64_t since) {
    uint64_t flags = spin_lock_irqsave(&console_lock);
    bool pending = log_clamp(since) < log_next;
    spin_unlock_irqrestore(&console_lock, flags);
    return pending;
}

size_t log_read(uint64_t since, char *out, size_t capacity,
                uint64_t *sequence) {
    uint64_t flags = spin_lock_irqsave(&console_lock);
    since = log_clamp(since);
    size_t written = 0;
    if (since < log_next) {
        const struct log_record *record =
            &log_records[(since - 1) % LOG_RECORDS];
        uint64_t usec = record->usec;
        uint32_t priority = record->priority;
        size_t length = record->length;
        char digits[24];
        /* "<priority>,<sequence>,<usec>,-;", then the text, then a newline: the
         * line is assembled by hand because a kernel built without a formatter
         * for its own log is a kernel that cannot say why it died. */
        size_t used = 0;
        uint64_t fields[] = {priority, record->sequence, usec};
        for (size_t index = 0; index < ARRAY_SIZE(fields); ++index) {
            size_t count = 0;
            uint64_t value = fields[index];
            do {
                digits[count++] = (char)('0' + value % 10);
                value /= 10;
            } while (value != 0);
            while (count != 0 && used + 1 < capacity)
                out[used++] = digits[--count];
            if (used + 1 < capacity)
                out[used++] = ',';
        }
        const char tail[] = {record->stream ? 'c' : '-', ';', '\0'};
        for (size_t index = 0; index < sizeof(tail) - 1 && used + 1 < capacity;
             ++index)
            out[used++] = tail[index];
        for (size_t index = 0; index < length && used + 1 < capacity; ++index)
            out[used++] = record->text[index];
        if (used + 1 < capacity)
            out[used++] = '\n';
        written = used;
        *sequence = record->sequence;
    }
    spin_unlock_irqrestore(&console_lock, flags);
    return written;
}

NORETURN void kernel_fatal(const char *message) {
    (void)arch_irq_save();
    log_reclaim(NULL);
    log_printf(LOG_ERROR, "unrecoverable kernel failure: %s", message);
    arch_halt();
}
