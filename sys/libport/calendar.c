#include "port.h"
#include <limits.h>
#include <stdio.h>
#include <time.h>

/* The system clock is UTC. Floor division also covers dates before 1970. */
static int64_t floor_div(int64_t n, int64_t d) { return n / d - (n % d < 0); }

static int64_t jan1(int64_t y) {
    int64_t n = y - 1;
    return 365 * n + floor_div(n, 4) - floor_div(n, 100) + floor_div(n, 400) -
           719162;
}

static int month_days(int64_t y, int m) {
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return days[m] + (m == 1 && !(y % 4) && (y % 100 || !(y % 400)));
}

struct tm *gmtime_r(const time_t *time, struct tm *out) {
    int64_t days = floor_div(*time, 86400);
    int seconds = (int)(*time % 86400);
    if (seconds < 0)
        seconds += 86400;
    /* Locate the containing Gregorian year using the 400-year cycle. */
    int64_t y = 1970 + floor_div(days * 400, 146097);
    while (days < jan1(y))
        --y;
    while (days >= jan1(y + 1))
        ++y;
    if (y - 1900 < INT_MIN || y - 1900 > INT_MAX) {
        errno = EOVERFLOW;
        return NULL;
    }
    int day = (int)(days - jan1(y)), month = 0;
    *out = (struct tm){.tm_sec = seconds % 60,
                       .tm_min = seconds / 60 % 60,
                       .tm_hour = seconds / 3600,
                       .tm_year = (int)(y - 1900),
                       .tm_wday = (int)(((days + 4) % 7 + 7) % 7),
                       .tm_yday = day};
    while (day >= month_days(y, month)) {
        day -= month_days(y, month);
        ++month;
    }
    out->tm_mon = month;
    out->tm_mday = day + 1;
    return out;
}

struct tm *localtime_r(const time_t *time, struct tm *out) {
    return gmtime_r(time, out);
}

struct tm *gmtime(const time_t *t) {
    static struct tm result;
    return gmtime_r(t, &result);
}
struct tm *localtime(const time_t *t) { return gmtime(t); }

double difftime(time_t end, time_t start) {
    if (end < start)
        return -(double)((uint64_t)start - (uint64_t)end);
    return (double)((uint64_t)end - (uint64_t)start);
}

char *asctime_r(const struct tm *tm, char *text) {
    if (!strftime(text, 26, "%a %b %e %T %Y\n", tm)) {
        errno = EOVERFLOW;
        return NULL;
    }
    return text;
}

char *ctime_r(const time_t *time, char *text) {
    struct tm tm;
    return localtime_r(time, &tm) ? asctime_r(&tm, text) : NULL;
}

char *asctime(const struct tm *tm) {
    static char text[26];
    return asctime_r(tm, text);
}

char *ctime(const time_t *time) {
    struct tm tm;
    return localtime_r(time, &tm) ? asctime(&tm) : NULL;
}

time_t timegm(struct tm *tm) {
    int64_t carry = floor_div(tm->tm_mon, 12);
    int64_t y = (int64_t)tm->tm_year + 1900 + carry;
    int64_t day = jan1(y) + tm->tm_mday - 1;
    for (int m = 0; m < tm->tm_mon - carry * 12; ++m)
        day += month_days(y, m);
    time_t seconds =
        ((day * 24 + tm->tm_hour) * 60 + tm->tm_min) * 60 + tm->tm_sec;
    return gmtime_r(&seconds, tm) ? seconds : (time_t)-1;
}

time_t mktime(struct tm *tm) { return timegm(tm); }

static size_t format_date(char *out, size_t capacity, const char *format,
                          const struct tm *tm) {
    static const char *const months[] = {
        "January", "February", "March",     "April",   "May",      "June",
        "July",    "August",   "September", "October", "November", "December"};
    static const char *const days[] = {"Sunday",    "Monday",   "Tuesday",
                                       "Wednesday", "Thursday", "Friday",
                                       "Saturday"};
    size_t used = 0;
    while (*format) {
        if (used >= capacity)
            return SIZE_MAX;
        if (*format != '%') {
            out[used++] = *format++;
            continue;
        }
        ++format;
        if (*format == 'E' || *format == 'O')
            ++format;
        if (!*format)
            return SIZE_MAX;
        char spec = *format++;
        int64_t year = (int64_t)tm->tm_year + 1900;
        const char *text = NULL, *subformat = NULL;
        int64_t value = 0;
        int width = 2;
        bool blank = false;
        switch (spec) {
        case 'a':
        case 'A':
            if ((unsigned)tm->tm_wday >= 7)
                return SIZE_MAX;
            text = days[tm->tm_wday];
            break;
        case 'h':
        case 'b':
        case 'B':
            if ((unsigned)tm->tm_mon >= 12)
                return SIZE_MAX;
            text = months[tm->tm_mon];
            break;
        case 'Y':
            value = year;
            width = 4;
            break;
        case 'y':
            value = (year % 100 + 100) % 100;
            break;
        case 'C':
            value = floor_div(year, 100);
            break;
        case 'm':
            value = tm->tm_mon + 1;
            break;
        case 'd':
        case 'e':
            value = tm->tm_mday;
            blank = spec == 'e';
            break;
        case 'H':
        case 'k':
            value = tm->tm_hour;
            blank = spec == 'k';
            break;
        case 'I':
        case 'l':
            value = (tm->tm_hour + 11) % 12 + 1;
            blank = spec == 'l';
            break;
        case 'M':
            value = tm->tm_min;
            break;
        case 'S':
            value = tm->tm_sec;
            break;
        case 'p':
            text = tm->tm_hour < 12 ? "AM" : "PM";
            break;
        case 'P':
            text = tm->tm_hour < 12 ? "am" : "pm";
            break;
        case 'j':
            value = tm->tm_yday + 1;
            width = 3;
            break;
        case 'u':
            value = tm->tm_wday ? tm->tm_wday : 7;
            width = 1;
            break;
        case 'w':
            value = tm->tm_wday;
            width = 1;
            break;
        case 'U':
            value = (tm->tm_yday + 7 - tm->tm_wday) / 7;
            break;
        case 'W':
            value = (tm->tm_yday + 7 - (tm->tm_wday + 6) % 7) / 7;
            break;
        case 'g':
        case 'G':
        case 'V': {
            int64_t thursday =
                jan1(year) + tm->tm_yday + 3 - (tm->tm_wday + 6) % 7;
            if (thursday < jan1(year))
                --year;
            else if (thursday >= jan1(year + 1))
                ++year;
            value = spec == 'V'   ? 1 + (thursday - jan1(year)) / 7
                    : spec == 'g' ? (year % 100 + 100) % 100
                                  : year;
            width = spec == 'G' ? 4 : 2;
            break;
        }
        case 's': {
            struct tm temp = *tm;
            value = timegm(&temp);
            width = 1;
            break;
        }
        case 'z':
            text = "+0000";
            break;
        case 'Z':
            text = "UTC";
            break;
        case '%':
            text = "%";
            break;
        case 'n':
            text = "\n";
            break;
        case 't':
            text = "\t";
            break;
        case 'T':
        case 'X':
            subformat = "%H:%M:%S";
            break;
        case 'R':
            subformat = "%H:%M";
            break;
        case 'F':
            subformat = "%Y-%m-%d";
            break;
        case 'D':
        case 'x':
            subformat = "%m/%d/%y";
            break;
        case 'r':
            subformat = "%I:%M:%S %p";
            break;
        case 'c':
            subformat = "%a %b %e %T %Y";
            break;
        default:
            if (capacity - used < 2)
                return SIZE_MAX;
            out[used++] = '%';
            out[used++] = spec;
            continue;
        }
        size_t space = capacity - used;
        if (text) {
            size_t len =
                spec == 'a' || spec == 'b' || spec == 'h' ? 3 : strlen(text);
            if (len > space)
                return SIZE_MAX;
            memcpy(out + used, text, len);
            used += len;
        } else if (subformat) {
            size_t len = format_date(out + used, space, subformat, tm);
            if (len == SIZE_MAX)
                return SIZE_MAX;
            used += len;
        } else {
            int len = snprintf(out + used, space, blank ? "%*lld" : "%0*lld",
                               width, (long long)value);
            if (len < 0 || (size_t)len >= space)
                return SIZE_MAX;
            used += (size_t)len;
        }
    }
    return used;
}

size_t strftime(char *out, size_t size, const char *format,
                const struct tm *tm) {
    size_t used = format_date(out, size, format, tm);
    if (used >= size)
        return 0;
    out[used] = 0;
    return used;
}
