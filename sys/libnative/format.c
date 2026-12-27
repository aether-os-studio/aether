#include <aether/format.h>
#include <aether/string.h>
#include <limits.h>
#include <float.h>
#include <stdbool.h>
#include <stdint.h>

struct output {
    char *buffer;
    size_t size, count;
    bool failed;
};

static void append(struct output *out, const char *text, size_t length,
                   char repeated) {
    if (length > (size_t)INT_MAX - out->count) {
        out->failed = true;
        return;
    }
    size_t amount = out->count < out->size ? out->size - out->count - 1U : 0;
    if (amount > length)
        amount = length;
    if (amount != 0) {
        if (text != NULL)
            memcpy(out->buffer + out->count, text, amount);
        else
            memset(out->buffer + out->count, repeated, amount);
    }
    out->count += length;
}

static bool number(const char **text, size_t *value) {
    *value = 0;
    while (**text >= '0' && **text <= '9') {
        unsigned int digit = (unsigned int)(*(*text)++ - '0');
        if (*value > ((size_t)INT_MAX - digit) / 10U)
            return false;
        *value = *value * 10U + digit;
    }
    return true;
}

enum length { DEFAULT, CHAR, SHORT, LONG, LONG_LONG, SIZE, PTRDIFF, MAXIMUM };

static uintmax_t unsigned_argument(va_list *arguments, enum length length) {
    switch (length) {
    case CHAR:
        return (unsigned char)va_arg(*arguments, int);
    case SHORT:
        return (unsigned short)va_arg(*arguments, int);
    case LONG:
        return va_arg(*arguments, unsigned long);
    case LONG_LONG:
        return va_arg(*arguments, unsigned long long);
    case SIZE:
        return va_arg(*arguments, size_t);
    case PTRDIFF:
        return va_arg(*arguments, uintptr_t);
    case MAXIMUM:
        return va_arg(*arguments, uintmax_t);
    default:
        return va_arg(*arguments, unsigned int);
    }
}

static intmax_t signed_argument(va_list *arguments, enum length length) {
    switch (length) {
    case CHAR:
        return (signed char)va_arg(*arguments, int);
    case SHORT:
        return (short)va_arg(*arguments, int);
    case LONG:
        return va_arg(*arguments, long);
    case LONG_LONG:
        return va_arg(*arguments, long long);
    case SIZE:
        return va_arg(*arguments, intptr_t);
    case PTRDIFF:
        return va_arg(*arguments, ptrdiff_t);
    case MAXIMUM:
        return va_arg(*arguments, intmax_t);
    default:
        return va_arg(*arguments, int);
    }
}

/* Expand a binary64 into exact decimal digits, then round once. Multiplying
 * by 5^n represents division by 2^n with the point moved n places left.
 * The scratch space depends on the floating type alone. Additional output
 * precision is emitted as repeated zeros, including for a size-only call. */
_Static_assert(DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024 &&
                   sizeof(double) == sizeof(uint64_t),
               "binary64 representation");
enum { DECIMAL_DIGITS = 2 * DBL_MANT_DIG - DBL_MIN_EXP + 1 };
struct significand {
    char digit[DECIMAL_DIGITS];
    size_t count;
    int point;
};

static void decimal_digits(struct significand *s, uint64_t bits, int power) {
    if (!bits) {
        s->digit[0] = '0';
        s->count = 1;
        s->point = 1;
        return;
    }
    while (power < 0 && !(bits & 1)) {
        bits >>= 1;
        ++power;
    }
    const uint32_t base = 1000000000U;
    uint32_t limb[(DECIMAL_DIGITS + 8) / 9];
    size_t used = 0;
    do {
        limb[used++] = (uint32_t)(bits % base);
        bits /= base;
    } while (bits);
    int fractional = power < 0 ? -power : 0;
    unsigned left = (unsigned)(power < 0 ? -power : power);
    while (left) {
        uint32_t multiplier = 1;
        /* Each factor and the carry fit in one base-10^9 limb. */
        unsigned step = power < 0 ? 12 : 29;
        if (step > left)
            step = left;
        left -= step;
        for (unsigned i = 0; i < step; ++i)
            multiplier *= power < 0 ? 5U : 2U;
        uint32_t carry = 0;
        for (size_t i = 0; i < used; ++i) {
            uint64_t product = (uint64_t)limb[i] * multiplier + carry;
            limb[i] = (uint32_t)(product % base);
            carry = (uint32_t)(product / base);
        }
        if (carry)
            limb[used++] = carry;
    }
    s->count = 0;
    for (size_t i = used; i; --i) {
        uint32_t value = limb[i - 1];
        for (uint32_t divisor = base / 10; divisor; divisor /= 10) {
            unsigned digit = value / divisor;
            value %= divisor;
            if (s->count || digit)
                s->digit[s->count++] = (char)('0' + digit);
        }
    }
    s->point = (int)s->count - fractional;
}

static void round_decimal(struct significand *s, int64_t keep) {
    if (keep >= (int64_t)s->count)
        return;
    bool up = false;
    if (keep >= 0) {
        size_t at = (size_t)keep;
        up = s->digit[at] > '5';
        if (s->digit[at] == '5') {
            up = at && (s->digit[at - 1] - '0') % 2;
            for (size_t i = at + 1; !up && i < s->count; ++i)
                up = s->digit[i] != '0';
        }
    }
    s->count = keep > 0 ? (size_t)keep : 0;
    if (up) {
        while (s->count && s->digit[s->count - 1] == '9')
            --s->count;
        if (s->count)
            ++s->digit[s->count - 1];
        else {
            s->digit[s->count++] = '1';
            ++s->point;
        }
    } else if (!s->count) {
        s->digit[s->count++] = '0';
        s->point = 1;
    }
}

static void hexadecimal_digits(struct significand *s, uint64_t bits, bool upper,
                               bool specified, size_t precision) {
    const char *alphabet = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    size_t places = (DBL_MANT_DIG - 1) / 4;
    if (specified && places > precision) {
        size_t shift = (places - precision) * 4;
        uint64_t half = UINT64_C(1) << (shift - 1);
        uint64_t remainder = bits & (2 * half - 1);
        bits >>= shift;
        if (remainder > half || (remainder == half && (bits & 1)))
            ++bits;
        places = precision;
    }
    s->point = 1;
    s->count = places + 1;
    for (size_t i = s->count; i; --i) {
        s->digit[i - 1] = alphabet[bits & 15];
        bits >>= 4;
    }
}

static void floating(struct output *out, double value, char conversion,
                     size_t width, bool specified, size_t precision, bool left,
                     bool plus, bool space, bool alternate, bool zero) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    int field = (int)((bits >> 52) & 0x7ffU);
    uint64_t fraction = bits & ((UINT64_C(1) << 52) - 1);
    bool upper = conversion >= 'A' && conversion <= 'Z';
    char style = upper ? (char)(conversion + 'a' - 'A') : conversion;
    char sign = bits >> 63 ? '-' : plus ? '+' : space ? ' ' : 0;
    bool hex = style == 'a';
    if (field == 0x7ff) {
        const char *text =
            fraction ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");
        size_t length = sign ? 4U : 3U;
        size_t padding = width > length ? width - length : 0;
        if (!left)
            append(out, NULL, padding, ' ');
        if (sign)
            append(out, &sign, 1, 0);
        append(out, text, 3, 0);
        if (left)
            append(out, NULL, padding, ' ');
        return;
    }
    if (field)
        fraction |= UINT64_C(1) << 52;
    int exponent = field ? field - 1023 : fraction ? -1022 : 0;
    bool scientific = style == 'e';
    struct significand s;
    if (hex) {
        hexadecimal_digits(&s, fraction, upper, specified, precision);
        if (!specified) {
            while (s.count > 1 && s.digit[s.count - 1] == '0')
                --s.count;
            precision = s.count - 1;
        }
    } else {
        decimal_digits(&s, fraction, exponent - 52);
        if (!specified)
            precision = 6;
        if (style == 'g' && !precision)
            precision = 1;
        round_decimal(&s, (int64_t)precision + (style == 'f' ? s.point
                                                : scientific ? 1
                                                             : 0));
        exponent = s.point - 1;
        if (style == 'g') {
            scientific = exponent < -4 || exponent >= (int64_t)precision;
            if (!alternate) {
                while (s.count > 1 && s.digit[s.count - 1] == '0')
                    --s.count;
                precision = s.count;
            }
            int64_t places = (int64_t)precision - (scientific ? 1 : s.point);
            precision = places > 0 ? (size_t)places : 0;
        }
        if (scientific)
            s.point = 1;
    }

    char suffix[sizeof("e-1022")];
    char *end = suffix + sizeof(suffix), *start = end;
    if (scientific || hex) {
        unsigned magnitude = (unsigned)(exponent < 0 ? -exponent : exponent);
        do {
            *--start = (char)('0' + magnitude % 10U);
            magnitude /= 10;
        } while (magnitude || (!hex && end - start < 2));
        *--start = exponent < 0 ? '-' : '+';
        *--start = hex ? (upper ? 'P' : 'p') : (upper ? 'E' : 'e');
    }
    size_t before = s.point > 0 ? (size_t)s.point : 0;
    size_t leading = s.point < 0 ? (size_t)-s.point : 0;
    if (leading > precision)
        leading = precision;
    size_t whole = before < s.count ? before : s.count;
    size_t decimals = s.count - whole;
    if (decimals > precision - leading)
        decimals = precision - leading;
    size_t total = (sign ? 1U : 0U) + (hex ? 2U : 0U) + (before ? before : 1) +
                   (precision || alternate) + precision + (size_t)(end - start);
    size_t padding = width > total ? width - total : 0;
    if (!left && !zero)
        append(out, NULL, padding, ' ');
    if (sign)
        append(out, &sign, 1, 0);
    if (hex)
        append(out, upper ? "0X" : "0x", 2, 0);
    if (!left && zero)
        append(out, NULL, padding, '0');
    append(out, s.digit, whole, 0);
    append(out, NULL, before ? before - whole : 1, '0');
    if (precision || alternate)
        append(out, ".", 1, 0);
    append(out, NULL, leading, '0');
    append(out, s.digit + whole, decimals, 0);
    append(out, NULL, precision - leading - decimals, '0');
    append(out, start, (size_t)(end - start), 0);
    if (left)
        append(out, NULL, padding, ' ');
}

int uvsnprintf(char *buffer, size_t size, const char *format, va_list input) {
    if (format == NULL || (size != 0 && buffer == NULL))
        return -1;
    struct output out = {.buffer = buffer, .size = size};
    va_list arguments;
    va_copy(arguments, input);
    while (*format != 0 && !out.failed) {
        const char *literal = format;
        while (*format != 0 && *format != '%')
            ++format;
        append(&out, literal, (size_t)(format - literal), 0);
        if (*format == 0)
            break;
        ++format;
        bool left = false, plus = false, space = false, alternate = false;
        bool zero = false, specified = false;
        for (;;) {
            if (*format == '-')
                left = true;
            else if (*format == '+')
                plus = true;
            else if (*format == ' ')
                space = true;
            else if (*format == '#')
                alternate = true;
            else if (*format == '0')
                zero = true;
            else
                break;
            ++format;
        }
        size_t width = 0, precision = 0;
        if (*format == '*') {
            int value = va_arg(arguments, int);
            left |= value < 0;
            width = value < 0 ? (size_t)-(intmax_t)value : (size_t)value;
            ++format;
        } else if (!number(&format, &width)) {
            out.failed = true;
            break;
        }
        if (*format == '.') {
            ++format;
            specified = true;
            if (*format == '*') {
                int value = va_arg(arguments, int);
                specified = value >= 0;
                precision = value >= 0 ? (size_t)value : 0;
                ++format;
            } else if (!number(&format, &precision)) {
                out.failed = true;
                break;
            }
        }
        enum length length = DEFAULT;
        if (*format == 'h') {
            length = *++format == 'h' ? (++format, CHAR) : SHORT;
        } else if (*format == 'l') {
            length = *++format == 'l' ? (++format, LONG_LONG) : LONG;
        } else if (*format == 'z' || *format == 't' || *format == 'j') {
            length = *format == 'z' ? SIZE : *format == 't' ? PTRDIFF : MAXIMUM;
            ++format;
        }
        char conversion = *format;
        if (conversion == 0) {
            out.failed = true;
            break;
        }
        ++format;
        if (conversion == 'f' || conversion == 'F' || conversion == 'e' ||
            conversion == 'E' || conversion == 'g' || conversion == 'G' ||
            conversion == 'a' || conversion == 'A') {
            if (length != DEFAULT && length != LONG) {
                out.failed = true;
                break;
            }
            floating(&out, va_arg(arguments, double), conversion, width,
                     specified, precision, left, plus, space, alternate, zero);
            continue;
        }
        char digits[sizeof(uintmax_t) * CHAR_BIT];
        char prefix[3];
        const char *text = digits;
        size_t count = 0, prefix_size = 0, zeros = 0;
        if (conversion == 's' || conversion == 'c' || conversion == '%') {
            if (length != DEFAULT) {
                out.failed = true;
                break;
            }
            if (conversion == 's') {
                text = va_arg(arguments, const char *);
                if (text == NULL)
                    text = "(null)";
                count = strnlen(text, specified ? precision : SIZE_MAX);
            } else {
                digits[0] =
                    conversion == '%' ? '%' : (char)va_arg(arguments, int);
                count = 1;
            }
        } else {
            unsigned int base =
                conversion == 'o' ? 8U
                : conversion == 'd' || conversion == 'i' || conversion == 'u'
                    ? 10U
                    : 16U;
            uintmax_t value;
            if (conversion == 'd' || conversion == 'i') {
                intmax_t signed_value = signed_argument(&arguments, length);
                value = (uintmax_t)signed_value;
                if (signed_value < 0) {
                    prefix[prefix_size++] = '-';
                    value = 0 - value;
                } else if (plus || space) {
                    prefix[prefix_size++] = plus ? '+' : ' ';
                }
            } else if (conversion == 'p') {
                value = (uintptr_t)va_arg(arguments, void *);
                alternate = true;
            } else if (conversion == 'u' || conversion == 'o' ||
                       conversion == 'x' || conversion == 'X') {
                value = unsigned_argument(&arguments, length);
            } else {
                out.failed = true;
                break;
            }
            uintmax_t remaining = value;
            size_t first = sizeof(digits);
            const char *alphabet =
                conversion == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            if (value != 0 || !specified || precision != 0) {
                do {
                    digits[--first] = alphabet[remaining % base];
                    remaining /= base;
                } while (remaining != 0);
            }
            text = digits + first;
            count = sizeof(digits) - first;
            if (specified && precision > count)
                zeros = precision - count;
            if (alternate && base == 8 && zeros == 0 &&
                (count == 0 || *text != '0'))
                zeros = 1;
            if (alternate && base == 16 && (value != 0 || conversion == 'p')) {
                prefix[prefix_size++] = '0';
                prefix[prefix_size++] = conversion == 'X' ? 'X' : 'x';
            }
            size_t total = prefix_size + zeros + count;
            if (zero && !left && !specified && width > total)
                zeros += width - total;
        }
        size_t total = prefix_size + zeros + count;
        size_t padding = width > total ? width - total : 0;
        if (!left)
            append(&out, NULL, padding, ' ');
        append(&out, prefix, prefix_size, 0);
        append(&out, NULL, zeros, '0');
        append(&out, text, count, 0);
        if (left)
            append(&out, NULL, padding, ' ');
    }
    va_end(arguments);
    if (size != 0)
        buffer[out.count < size ? out.count : size - 1U] = 0;
    return out.failed ? -1 : (int)out.count;
}

int usnprintf(char *buffer, size_t size, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = uvsnprintf(buffer, size, format, arguments);
    va_end(arguments);
    return result;
}
