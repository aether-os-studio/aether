#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <system_error>
#include <cstddef>
#include <type_traits>

namespace std {
inline namespace __1 {

enum class chars_format { scientific = 1, fixed = 2, hex = 4, general = 3 };
struct to_chars_result {
    char *ptr;
    errc ec;
};
template <class Float> struct __from_chars_result {
    Float __value;
    ptrdiff_t __n;
    errc __ec;
};
template <class Float>
__from_chars_result<Float>
__from_chars_floating_point(_LIBCPP_NOESCAPE const char *,
                            _LIBCPP_NOESCAPE const char *, chars_format);

static to_chars_result format_float(char *first, char *last, long double value,
                                    chars_format format, int precision) {
    if (first >= last)
        return {last, errc::value_too_large};
    int written;
    if (format == chars_format::fixed)
        written = precision >= 0
                      ? snprintf(first, static_cast<size_t>(last - first),
                                 "%.*Lf", precision, value)
                      : snprintf(first, static_cast<size_t>(last - first),
                                 "%.21Lf", value);
    else if (format == chars_format::scientific)
        written = precision >= 0
                      ? snprintf(first, static_cast<size_t>(last - first),
                                 "%.*Le", precision, value)
                      : snprintf(first, static_cast<size_t>(last - first),
                                 "%.21Le", value);
    else
        written = precision >= 0
                      ? snprintf(first, static_cast<size_t>(last - first),
                                 "%.*Lg", precision, value)
                      : snprintf(first, static_cast<size_t>(last - first),
                                 "%.21Lg", value);
    if (written < 0 || first + written >= last)
        return {last, errc::value_too_large};
    return {first + written, errc{}};
}

to_chars_result to_chars(char *first, char *last, float value) {
    return format_float(first, last, value, chars_format::general, 9);
}
to_chars_result to_chars(char *first, char *last, double value) {
    return format_float(first, last, value, chars_format::general, 17);
}
to_chars_result to_chars(char *first, char *last, long double value) {
    return format_float(first, last, value, chars_format::general, 21);
}
to_chars_result to_chars(char *first, char *last, float value,
                         chars_format format) {
    return format_float(first, last, value, format, 9);
}
to_chars_result to_chars(char *first, char *last, double value,
                         chars_format format) {
    return format_float(first, last, value, format, 17);
}
to_chars_result to_chars(char *first, char *last, long double value,
                         chars_format format) {
    return format_float(first, last, value, format, 21);
}

template <class Float>
static __from_chars_result<Float> parse_float(const char *first,
                                              const char *last) {
    size_t length = static_cast<size_t>(last - first);
    char *text = static_cast<char *>(malloc(length + 1));
    if (!text)
        return {0, 0, errc::result_out_of_range};
    memcpy(text, first, length);
    text[length] = 0;
    char *end = text;
    errno = 0;
    Float value;
    if constexpr (is_same_v<Float, float>)
        value = strtof(text, &end);
    else
        value = static_cast<Float>(strtod(text, &end));
    size_t used = static_cast<size_t>(end - text);
    errc error = used ? (errno == ERANGE ? errc::result_out_of_range : errc{})
                      : errc::invalid_argument;
    free(text);
    return {value, static_cast<ptrdiff_t>(used), error};
}

template <>
__from_chars_result<float>
__from_chars_floating_point<float>(_LIBCPP_NOESCAPE const char *first,
                                   _LIBCPP_NOESCAPE const char *last,
                                   chars_format) {
    return parse_float<float>(first, last);
}

template <>
__from_chars_result<double>
__from_chars_floating_point<double>(_LIBCPP_NOESCAPE const char *first,
                                    _LIBCPP_NOESCAPE const char *last,
                                    chars_format) {
    return parse_float<double>(first, last);
}
to_chars_result to_chars(char *first, char *last, float value,
                         chars_format format, int precision) {
    return format_float(first, last, value, format, precision);
}
to_chars_result to_chars(char *first, char *last, double value,
                         chars_format format, int precision) {
    return format_float(first, last, value, format, precision);
}
to_chars_result to_chars(char *first, char *last, long double value,
                         chars_format format, int precision) {
    return format_float(first, last, value, format, precision);
}

} // namespace __1
} // namespace std
