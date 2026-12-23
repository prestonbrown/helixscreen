// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file decimal_parse.h
 * @brief Header-only stand-in for std::from_chars<float>.
 *
 * GCC 10 (AD5M toolchain) has no std::from_chars overload for floating
 * point, and Apple libc++ deletes it, so nothing in this tree may call
 * std::from_chars<float> directly. parse_decimal() matches its grammar and
 * {ptr, ec} contract, reading ASCII digits directly instead of going
 * through strtof/atof. That keeps it independent of LC_NUMERIC by
 * construction rather than by the convention that nothing setlocale()s it.
 */

#pragma once

#include <cstdint>
#include <iterator>
#include <limits>
#include <system_error>

namespace helix {

/// Result of parse_decimal(), matching std::from_chars's {ptr, ec} contract:
/// ec == std::errc{} on success, with ptr past the consumed characters. No
/// recognizable number: ptr == first, ec == std::errc::invalid_argument.
/// A recognizable number too large for float: ptr past the consumed
/// characters (as on success) but value is left unmodified and
/// ec == std::errc::result_out_of_range.
struct DecimalParseResult {
    const char* ptr;
    std::errc ec;
};

/// Locale-independent float parse over [first, last), matching
/// std::from_chars<float>'s grammar and error reporting: an optional '-' (a
/// leading '+' is not part of the grammar and is rejected, same as
/// std::from_chars), a digit sequence, an optional '.' with a digit
/// sequence, and no exponent -- none of this tree's callers need scientific
/// notation. A magnitude too large for float is rejected with
/// result_out_of_range, leaving value unmodified, the same as
/// std::from_chars.
inline DecimalParseResult parse_decimal(const char* first, const char* last, float& value) {
    const char* p = first;
    bool negative = false;
    if (p != last && *p == '-') {
        negative = true;
        ++p;
    }

    // Digits gather in an integer and are scaled once, by a division. Double multiplies on
    // one core of a K1C make those on the other, where Klipper times its steps, return
    // wrong results (prestonbrown/helixscreen#2366), and a preview reads several numbers a
    // line. The integer becomes a double without a multiply only under the MIPS build's
    // -mfp64 (mk/cross.mk).
    constexpr double kPow10[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                 1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                                 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22}; // all exact
    constexpr uint64_t kMantissaFull = 100000000000000000; // far past a float's precision
    uint64_t mantissa = 0;
    int int_digits_dropped = 0;
    int frac_digits = 0;
    bool have_digits = false;
    for (; p != last && *p >= '0' && *p <= '9'; ++p) {
        have_digits = true;
        if (mantissa < kMantissaFull) {
            mantissa = mantissa * 10 + static_cast<uint64_t>(*p - '0');
        } else {
            ++int_digits_dropped;
        }
    }
    if (p != last && *p == '.') {
        for (++p; p != last && *p >= '0' && *p <= '9'; ++p) {
            have_digits = true;
            if (mantissa < kMantissaFull && frac_digits + 1 < static_cast<int>(std::size(kPow10))) {
                mantissa = mantissa * 10 + static_cast<uint64_t>(*p - '0');
                ++frac_digits;
            }
        }
    }
    if (!have_digits) {
        return {first, std::errc::invalid_argument};
    }
    double magnitude = static_cast<double>(mantissa) / kPow10[frac_digits];
    constexpr double kFloatMax = std::numeric_limits<float>::max();
    for (; int_digits_dropped > 0 && magnitude <= kFloatMax; --int_digits_dropped) {
        magnitude /= 0.1; // times ten, for the same reason
    }
    if (magnitude > kFloatMax) {
        return {p, std::errc::result_out_of_range};
    }
    value = static_cast<float>(negative ? -magnitude : magnitude);
    return {p, std::errc{}};
}

} // namespace helix
