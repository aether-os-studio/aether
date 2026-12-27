#include <aether/format.h>
#include <aether/string.h>
#include <limits.h>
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

/* shortcut: integer and byte-string formats only; add floats when a native
 * caller needs them. */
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
