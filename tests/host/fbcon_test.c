#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct aether_bootstrap;
static int aether_main(const struct aether_bootstrap *) __attribute__((unused));
#include "../../drivers/fbcon/main.c"

static void feed(const char *text) {
    put_message((const uint8_t *)text, strlen(text));
}

static void line(const char *expected) {
    size_t length = strlen(expected);
    assert(console.length[console.first] == length);
    assert(memcmp(console.text + (size_t)console.first * console.columns,
                  expected, length) == 0);
}

int main(void) {
    console.columns = 24;
    console.rows = 8;
    console.lines = 1;
    console.length =
        calloc(console.rows, sizeof(*console.length) + console.columns);
    assert(console.length);
    console.text = (uint8_t *)(console.length + console.rows);
    feed("serial ");
    feed("\033[");
    feed("31mred\033");
    feed("[0m output");
    line("serial red output");
    assert(console.lines == 1 && console.escape == 0);

    feed("\r\n\033]0;hidden title");
    feed("\033");
    feed("\\visible");
    line("visible");
    feed("\033]another title\007 text");
    line("visible text");

    feed("\rnew\bX\tend");
    line("neX     endt");
    feed("\n012345678901234567890123next");
    line("next");
    assert(console.lines == 4);
    for (uint32_t i = 0; i <= console.rows; ++i)
        feed("\nrow");
    line("row");
    free(console.length);
    puts("fbcon: split serial escapes, cursor controls and wrapping passed");
    return 0;
}
