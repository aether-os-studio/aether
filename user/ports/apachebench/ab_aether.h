#ifndef AB_AETHER_H
#define AB_AETHER_H
#include <stdint.h>

extern const char ab_version[];
void ab_print(const char *format, ...);
void ab_print_rates(unsigned done, unsigned concurrency, double timetaken,
                    uint64_t totalread);
void ab_print_percentiles(unsigned done, uint64_t (*sample)(unsigned));
#endif
