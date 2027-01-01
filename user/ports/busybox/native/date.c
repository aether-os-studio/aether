#include "command.h"
#include <aether/format.h>

int command(int argc, const char *const *argv) {
    const char *format = "%Y-%m-%d %H:%M:%S UTC";
    for (int i = 1; i < argc; ++i) {
        if (uequal(argv[i], "-u"))
            continue;
        if (argv[i][0] != '+')
            return error("usage: date [-u] [+FORMAT]", AETHER_INVALID);
        format = argv[i] + 1;
    }
    int64_t time = aether_clock(AETHER_CLOCK_RTC);
    if (time < 0)
        return error("realtime clock", (int)time);
    uint64_t days = (uint64_t)time / 86400;
    uint64_t era_day = days + 719468;
    uint64_t era = era_day / 146097;
    uint64_t day = era_day % 146097;
    uint64_t year = (day - day / 1460 + day / 36524 - day / 146096) / 365;
    day -= 365 * year + year / 4 - year / 100;
    uint64_t month = (5 * day + 2) / 153;
    unsigned date = (unsigned)(day - (153 * month + 2) / 5 + 1);
    month = month < 10 ? month + 3 : month - 9;
    year += era * 400 + (month <= 2);
    unsigned hour = (unsigned)((time / 3600) % 24);
    unsigned minute = (unsigned)((time / 60) % 60);
    unsigned second = (unsigned)(time % 60);
    struct bytes result = {0};
    int status = 0;
    while (*format && !status) {
        const char *next = format++;
        if (*next != '%') {
            status = append(&result, next, 1);
            continue;
        }
        char field[32];
        int length;
        switch (*format) {
        case 'Y':
            length = usnprintf(field, sizeof(field), "%04u", (unsigned)year);
            break;
        case 'm':
            length = usnprintf(field, sizeof(field), "%02u", (unsigned)month);
            break;
        case 'd':
            length = usnprintf(field, sizeof(field), "%02u", date);
            break;
        case 'H':
            length = usnprintf(field, sizeof(field), "%02u", hour);
            break;
        case 'M':
            length = usnprintf(field, sizeof(field), "%02u", minute);
            break;
        case 'S':
            length = usnprintf(field, sizeof(field), "%02u", second);
            break;
        case 's':
            length = usnprintf(field, sizeof(field), "%lld", (long long)time);
            break;
        case 'F':
            length = usnprintf(field, sizeof(field), "%04u-%02u-%02u",
                               (unsigned)year, (unsigned)month, date);
            break;
        case 'T':
            length = usnprintf(field, sizeof(field), "%02u:%02u:%02u", hour,
                               minute, second);
            break;
        case 'Z':
            length = usnprintf(field, sizeof(field), "UTC");
            break;
        case 'z':
            length = usnprintf(field, sizeof(field), "+0000");
            break;
        case 'n':
            field[0] = '\n';
            length = 1;
            break;
        case '%':
            field[0] = '%';
            length = 1;
            break;
        default:
            status = error("unsupported date format", AETHER_INVALID);
            continue;
        }
        status = append(&result, field, (size_t)length);
        ++format;
    }
    if (!status)
        status = append(&result, "\n", 1);
    if (!status)
        status = aether_output_write(&output, result.data, result.size);
    ufree(result.data);
    return status;
}
