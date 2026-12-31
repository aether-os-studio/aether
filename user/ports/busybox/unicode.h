#pragma once
#define init_unicode() ((void)0)
#define unicode_status 0
#define UNICODE_ON 1
#define isprint_asciionly(c) isprint(c)
typedef struct {
    unsigned unicode_width;
} uni_stat_t;
static inline const char *printable_string2(uni_stat_t *stat,
                                            const char *name) {
    stat->unicode_width = strlen(name);
    return name;
}
