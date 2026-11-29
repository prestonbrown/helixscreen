// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Number parsing and scanf-style field scanning with no iostreams, no
// std::locale and no exceptions. On ESP32 a single std::locale reference links
// every libstdc++ facet (~184K), and the firmware builds without exceptions, so
// code in the ESP32 cut reads numbers through these instead of std::sto* or
// sscanf.

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace helix::text_io {

// Numbers. Strict: the whole view must be the number, no surrounding
// whitespace. One leading '+' is accepted, as std::stoi/stod and >> accept it.
// Always '.' as the decimal point, whatever the process locale.

/// An integer of type T in `base` (2-36, no "0x" prefix). nullopt on empty
/// input, trailing characters, a sign T cannot hold, or overflow of T.
template <typename T = long long> std::optional<T> parse_int(std::string_view s, int base = 10) {
    static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>);
    if (s.size() > 1 && s[0] == '+' && s[1] != '-' && s[1] != '+') {
        s.remove_prefix(1);
    }
    if (s.empty()) {
        return std::nullopt;
    }
    T value{};
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value, base);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    return value;
}

/// A decimal floating-point number ("1.5", "-2e3", "inf", "nan"). nullopt on
/// empty input, trailing characters or out-of-range magnitude.
std::optional<double> parse_double(std::string_view s);

namespace detail {
/// parse_double's contract read through strtod. It is parse_double wherever the
/// standard library has no floating-point from_chars, and on the ESP32, where
/// libstdc++'s from_chars links about 20KB of tables the image has no room for.
std::optional<double> parse_double_strtod(std::string_view s);

/// The longest floating-point prefix of @p text, read through the locale-mapped
/// strtod (strtof when @p single). consumed is 0 when there is no number.
struct FloatScan {
    double value;
    size_t consumed;
    bool out_of_range;
};
FloatScan scan_float(std::string_view text, bool single);
} // namespace detail

// Scanning helpers: read several fields off one line, scanf-style.

/// Skips ASCII whitespace at the front of @p s, as a scanf conversion does.
inline void skip_ws(std::string_view& s) {
    size_t n = 0;
    while (n < s.size() && (s[n] == ' ' || (s[n] >= '\t' && s[n] <= '\r'))) {
        ++n;
    }
    s.remove_prefix(n);
}

/// scanf's literal matching: a space in @p lit matches any run of whitespace
/// (including none), every other character must match exactly. Advances @p s
/// past the match and returns true; leaves @p s untouched on a mismatch.
inline bool consume_literal(std::string_view& s, std::string_view lit) {
    std::string_view rest = s;
    for (const char c : lit) {
        if (c == ' ') {
            skip_ws(rest);
        } else if (!rest.empty() && rest.front() == c) {
            rest.remove_prefix(1);
        } else {
            return false;
        }
    }
    s = rest;
    return true;
}

/// scanf's "%<max_width>s": skips whitespace, then takes up to @p max_width
/// non-whitespace characters and advances @p s past them. nullopt (@p s
/// unchanged) when only whitespace or nothing is left.
inline std::optional<std::string_view> scan_word(std::string_view& s, size_t max_width) {
    std::string_view rest = s;
    skip_ws(rest);
    size_t n = 0;
    while (n < rest.size() && n < max_width && rest[n] != ' ' &&
           !(rest[n] >= '\t' && rest[n] <= '\r')) {
        ++n;
    }
    if (n == 0) {
        return std::nullopt;
    }
    const std::string_view word = rest.substr(0, n);
    rest.remove_prefix(n);
    s = rest;
    return word;
}

/// parse_leading that also advances @p s past the number, for reading several
/// values off one line (scanf's "%d:%d" shape). Leading whitespace is skipped
/// and counted as consumed. @p max_width bounds the characters the number may
/// span after the whitespace, sign included, like scanf's "%2d". @p s is
/// unchanged on failure.
template <typename T>
std::optional<T> scan_number(std::string_view& s, int base = 10, size_t max_width = SIZE_MAX) {
    static_assert(std::is_arithmetic_v<T> && !std::is_same_v<T, bool>);
    std::string_view rest = s;
    skip_ws(rest);
    const std::string_view field = rest.substr(0, max_width);
    size_t consumed = 0;
    std::optional<T> out;
    if constexpr (std::is_floating_point_v<T>) {
        static_assert(!std::is_same_v<T, long double>);
        const auto scan = detail::scan_float(field, std::is_same_v<T, float>);
        consumed = scan.consumed;
        if (scan.consumed != 0 && !scan.out_of_range) {
            out = static_cast<T>(scan.value);
        }
    } else if constexpr (std::is_signed_v<T>) {
        const std::string buf(field); // strto* reads up to a terminator
        const char* begin = buf.c_str();
        char* end = nullptr;
        errno = 0;
        const long long v = std::strtoll(begin, &end, base);
        consumed = static_cast<size_t>(end - begin);
        if (end != begin && errno != ERANGE && v >= std::numeric_limits<T>::min() &&
            v <= std::numeric_limits<T>::max()) {
            out = static_cast<T>(v);
        }
    } else {
        // strtoul/strtoull negate a leading '-' in the unsigned type, so "-1" is
        // the maximum rather than an error, as std::stoul and std::stoull return.
        using Wide = std::conditional_t<(sizeof(T) <= sizeof(unsigned long)), unsigned long,
                                        unsigned long long>;
        const std::string buf(field);
        const char* begin = buf.c_str();
        char* end = nullptr;
        errno = 0;
        const Wide v = std::is_same_v<Wide, unsigned long> ? std::strtoul(begin, &end, base)
                                                           : std::strtoull(begin, &end, base);
        consumed = static_cast<size_t>(end - begin);
        if (end != begin && errno != ERANGE && v <= std::numeric_limits<T>::max()) {
            out = static_cast<T>(v);
        }
    }
    if (out) {
        rest.remove_prefix(consumed);
        s = rest;
    }
    return out;
}

// Numbers by std::sto* rules: leading whitespace skipped, the number read up to
// the first character that cannot continue it, the rest ignored ("12abc" is 12,
// "3.9" is 3 as an int). nullopt exactly where the std:: form throws: no number
// at all, or a value outside T. The non-throwing drop-in for std::stoi, stol,
// stoll, stoul, stoull, stof and stod; prefer parse_int/parse_double where a
// caller has no reason to accept trailing text.

template <typename T> std::optional<T> parse_leading(std::string_view s, int base = 10) {
    return scan_number<T>(s, base);
}

} // namespace helix::text_io
