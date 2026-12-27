/* A log long enough to make the console scroll. */

#include <aether/boot.h>
#include <aether/syscall.h>
#include <stdbool.h>

/* More lines than any screen this runs on has rows, so the whole of the first
 * screenful is gone by the end and every line on the screen arrived after the
 * scrolling started. */
#define LINE_COUNT 400

/* How long to let the console catch up before saying the writing is done. */
#define SETTLE_NS INT64_C(1000000000)

static void write_line(const char *prefix, size_t prefix_length,
                       uint32_t number) {
    char line[64];
    size_t at = 0;
    for (size_t index = 0; index < prefix_length && at < sizeof(line) - 12;
         ++index)
        line[at++] = prefix[index];
    /* Fixed width, so that every line is the same length and a screen read
     * back has the numbers in the same columns on every row. */
    char digits[10];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + number % 10U);
        number /= 10U;
    } while (number != 0);
    while (count < 4)
        digits[count++] = '0';
    while (count != 0)
        line[at++] = digits[--count];
    line[at++] = '\n';
    (void)aether_log_print(AETHER_LOG_INFO, line, at);
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    (void)bootstrap;
    static const char prefix[] = "scroll line ";
    for (uint32_t number = 0; number < LINE_COUNT; ++number)
        write_line(prefix, sizeof(prefix) - 1, number);
    /* The console draws when it wakes, not when a line arrives, so the last of
     * these is not on the screen yet. */
    int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + SETTLE_NS;
    while (aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
        (void)aether_yield();
    static const char done[] = "scroll: the log is long enough to scroll\n";
    (void)aether_log_print(AETHER_LOG_INFO, done, sizeof(done) - 1);
    for (;;)
        (void)aether_yield();
}
