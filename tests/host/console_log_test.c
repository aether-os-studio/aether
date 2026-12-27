#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/base.h>

#define ARCH_PLATFORM_H
static char serial[8192];
static size_t serial_size;
static uint64_t arch_irq_save(void) { return 0; }
static void arch_irq_restore(uint64_t flags) { (void)flags; }
static void arch_relax(void) { abort(); }
static uint64_t arch_time_ns(void) { return 123000; }
static void arch_console_putc(char byte) {
    assert(serial_size < sizeof(serial));
    serial[serial_size++] = byte;
}
static NORETURN void arch_halt(void) { abort(); }

#include "../../kernel/lib/log.c"

int main(void) {
    log_write(LOG_INFO, "kernel message", 14);
    size_t emitted = serial_size;
    uint64_t sequence = 0;
    char record[640];
    size_t length = log_read(0, record, sizeof(record), &sequence);
    assert(sequence == 1 && length != 0);
    record[length] = 0;
    assert(strstr(record, ",-;kernel message\n") != NULL);
    log_capture("partial ", 8);
    log_capture("\033[31moutput\033[0m\r\n", 17);
    assert(serial_size == emitted);
    length = log_read(2, record, sizeof(record), &sequence);
    assert(sequence == 2);
    record[length] = 0;
    assert(strstr(record, ",c;partial \n") != NULL);
    length = log_read(3, record, sizeof(record), &sequence);
    record[length] = 0;
    assert(sequence == 3 && strstr(record, ",c;\033[31moutput\033[0m\r\n\n"));
    char long_message[1000];
    memset(long_message, 'x', sizeof(long_message));
    log_write(LOG_ERROR, long_message, sizeof(long_message));
    size_t total = 0;
    for (uint64_t index = 4; index <= 6; ++index) {
        length = log_read(index, record, sizeof(record), &sequence);
        assert(sequence == index && length != 0);
        char *text = memchr(record, ';', length);
        assert(text != NULL);
        size_t count = length - (size_t)(text + 1 - record) - 1;
        for (size_t at = 0; at < count; ++at)
            assert(text[at + 1] == 'x');
        assert(text[-1] == (index < 6 ? 'c' : '-'));
        total += count;
    }
    assert(total == sizeof(long_message));
    log_capture(long_message, sizeof(long_message));
    for (uint64_t index = 7; index <= 9; ++index) {
        length = log_read(index, record, sizeof(record), &sequence);
        assert(sequence == index && length != 0);
        char *text = memchr(record, ';', length);
        assert(text != NULL && text[-1] == 'c');
    }
    assert(!log_pending(10));
    emitted = serial_size;
    log_stream(LOG_WARN, "part ", 5);
    log_stream(LOG_WARN, "two\n", 4);
    assert(serial_size == emitted + 9);
    assert(memcmp(serial + emitted, "part two\n", 9) == 0);
    for (uint64_t index = 10; index <= 11; ++index) {
        length = log_read(index, record, sizeof(record), &sequence);
        assert(sequence == index && length != 0);
        assert(strncmp(record, "4,", 2) == 0);
        assert(strstr(record, ",c;") != NULL);
    }
    log_stream(LOG_ERROR, long_message, sizeof(long_message));
    assert(serial_size == emitted + 9 + sizeof(long_message));
    assert(memcmp(serial + emitted + 9, long_message, sizeof(long_message)) ==
           0);
    assert(!log_pending(15));
    struct memory *owner = (struct memory *)(void *)serial;
    uint64_t first = log_delegate(owner);
    assert(first == 15 && log_delegate(owner) == 0);
    emitted = serial_size;
    log_write(LOG_INFO, "held", 4);
    log_stream(LOG_WARN, "body", 4);
    assert(serial_size == emitted && log_pending(first));
    length = log_read(first, record, sizeof(record), &sequence);
    assert(sequence == first && length);
    record[length] = 0;
    assert(strstr(record, ",-;held\n"));
    log_reclaim(owner);
    log_stream(LOG_INFO, "returned", 8);
    assert(serial_size == emitted + 8);
    puts("console: stream capture, no serial duplication and long records "
         "passed");
    return 0;
}
