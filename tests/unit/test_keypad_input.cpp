// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "keypad_input.h"

#include <cmath>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::KeypadInput;

namespace {

/// Presses each key of @p keys ('.' dot, '-' sign, '<' backspace, anything else a digit counted
/// from '0') and returns the keys that were refused.
std::string press(KeypadInput& kp, const char* keys) {
    std::string refused;
    for (const char* k = keys; *k; ++k) {
        const bool ok = *k == '.'   ? kp.append_dot()
                        : *k == '-' ? kp.toggle_sign()
                        : *k == '<' ? kp.backspace()
                                    : kp.append_digit(*k - '0');
        if (!ok)
            refused += *k;
    }
    return refused;
}

} // namespace

TEST_CASE("KeypadInput keys build the draft within its caps", "[keypad]") {
    struct Row {
        const char* name;
        int int_digits, total_digits, frac_digits;
        bool allow_dot, allow_sign;
        const char* current; ///< value shown before the first key, or nullptr
        const char* keys;
        const char* refused;
        const char* text;
        float value;
    };
    const Row rows[] = {
        {"fourth integer digit", 3, 5, 16, true, false, nullptr, "1234", "4", "123", 123.0f},
        {"five digits with a point", 3, 5, 16, true, false, nullptr, "250.759", "9", "250.75",
         250.75f},
        {"one point only", 3, 5, 16, true, false, nullptr, "12..3456", ".6", "12.345", 12.345f},
        {"point first", 3, 5, 16, true, false, nullptr, ".5", "", ".5", 0.5f},
        {"trailing point", 3, 5, 16, true, false, nullptr, "42.", "", "42.", 42.0f},
        {"not a digit, and zero", 3, 5, 16, true, false, nullptr, "/:0", "/:", "0", 0.0f},
        {"backspace on empty", 3, 5, 16, true, false, nullptr, "<", "<", "", 0.0f},
        {"backspace frees the point", 3, 5, 16, true, false, nullptr, "1.<.5<<<9", "", "9", 9.0f},
        {"point lifts the integer cap", 3, 5, 16, true, false, nullptr, "1234.456", "46", "123.45",
         123.45f},
        {"backspace below the cap", 3, 5, 16, true, false, nullptr, "123<9", "", "129", 129.0f},
        {"widened cap", 5, 7, 16, true, false, nullptr, "500001", "1", "50000", 50000.0f},
        {"narrowed cap", 1, 3, 16, true, false, nullptr, "60", "0", "6", 6.0f},
        {"point past a narrowed cap", 1, 3, 16, true, false, nullptr, "0.851", "1", "0.85", 0.85f},
        {"integer-only field", 3, 5, 16, false, false, nullptr, "2.5", ".", "25", 25.0f},
        {"fraction cap", 3, 4, 1, true, false, nullptr, "2.55", "5", "2.5", 2.5f},
        {"integer digits skip the fraction cap", 3, 4, 1, true, false, nullptr, "123.4", "",
         "123.4", 123.4f},
        {"unsigned field", 3, 5, 16, true, false, nullptr, "-5-", "--", "5", 5.0f},
        {"sign first", 3, 5, 16, true, true, nullptr, "-5", "", "-5", -5.0f},
        {"lone sign", 3, 5, 16, true, true, nullptr, "-", "", "-", 0.0f},
        {"sign flips back", 3, 5, 16, true, true, nullptr, "12--", "", "12", 12.0f},
        {"sign never doubles", 3, 5, 16, true, true, nullptr, "12-----", "", "-12", -12.0f},
        {"caps hold under a sign", 3, 5, 2, true, true, nullptr, "1.2-59", "9", "-1.25", -1.25f},
        {"sign is not a digit", 3, 5, 16, true, true, nullptr, "123-4", "4", "-123", -123.0f},
        {"backspace removes a sign", 3, 5, 16, true, true, nullptr, "-<", "", "", 0.0f},
        {"negative zero", 3, 5, 16, true, true, nullptr, "-0.", "", "-0.", 0.0f},
        {"current value shown", 5, 5, 16, true, false, "750", "", "", "750", 750.0f},
        {"digit replaces it", 5, 5, 16, true, false, "750", "50", "", "50", 50.0f},
        {"point replaces it", 5, 5, 16, true, false, "750", ".", "", ".", 0.0f},
        {"backspace edits it", 5, 5, 16, true, false, "750", "<1", "", "751", 751.0f},
        {"a number is no IP address", 5, 5, 16, true, false, nullptr, "9999.5.", ".", "9999.5",
         9999.5f},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        KeypadInput kp;
        kp.max_int_digits = row.int_digits;
        kp.max_total_digits = row.total_digits;
        kp.max_frac_digits = row.frac_digits;
        kp.allow_dot = row.allow_dot;
        kp.allow_sign = row.allow_sign;
        if (row.current)
            kp.show_current(row.current);
        CHECK(press(kp, row.keys) == row.refused);
        CHECK(std::string(kp.text()) == row.text);
        CHECK(kp.value() == Catch::Approx(row.value));
        CHECK(std::signbit(kp.value()) == (row.value < 0));
        kp.clear();
        CHECK(std::string(kp.text()).empty());
        CHECK(kp.value() == 0.0f);
    }
}

TEST_CASE("KeypadInput refuses a sign the buffer cannot hold", "[keypad]") {
    KeypadInput kp;
    kp.allow_sign = true;
    kp.max_int_digits = static_cast<int>(KeypadInput::BUF_SIZE) - 1;
    for (size_t i = 0; i < KeypadInput::BUF_SIZE - 1; ++i)
        REQUIRE(kp.append_digit(9));
    CHECK_FALSE(kp.toggle_sign());
    CHECK(kp.buf[0] == '9');
}

TEST_CASE("keypad_int_digits_for derives the cap from the range maximum", "[keypad]") {
    struct Row {
        double maximum;
        int digits;
    };
    const Row rows[] = {
        {50000.0, 5}, {1000.0, 4}, {999.0, 3}, {350.0, 3},
        {100.0, 3},   {99.9, 2},   {10.0, 2},  {9.0, 1},
        {6.5, 1},     {0.0, 1},    {-50.0, 2}, {1e30, static_cast<int>(KeypadInput::BUF_SIZE) - 1},
    };
    for (const Row& row : rows) {
        CAPTURE(row.maximum);
        CHECK(helix::ui::keypad_int_digits_for(row.maximum) == row.digits);
    }
}

TEST_CASE("KeypadInput Ipv4 mode types a dotted quad", "[keypad][ipv4]") {
    struct Row {
        const char* keys;
        const char* refused;
        const char* text;
    };
    // Every row allows the sign, which an address still refuses.
    const Row rows[] = {
        {"192.168.1.50.-", ".-", "192.168.1.50"}, // a fourth point
        {"0011", "1", "001"},                     // three digits an octet
        {".10..", "..", "10."},                   // a point needs an octet before it
        {"2565.260", "60", "255.26"},             // an octet stops at 255
        {"10.0.<<<00", "0", "100"},               // backspace resumes the octet before the point
    };
    for (const Row& row : rows) {
        INFO(row.keys);
        KeypadInput kp;
        kp.mode = KeypadInput::Mode::Ipv4;
        kp.allow_sign = true;
        CHECK(press(kp, row.keys) == row.refused);
        CHECK(std::string(kp.text()) == row.text);
    }
}

TEST_CASE("KeypadInput types a whole value key by key", "[keypad]") {
    KeypadInput kp;
    REQUIRE(kp.append_digit(7));
    CHECK(kp.type("12.5"));
    CHECK(std::string(kp.text()) == "12.5");
    kp.max_int_digits = 2;
    CHECK_FALSE(kp.type("500")); // a refused key leaves the draft empty
    CHECK(std::string(kp.text()).empty());
    kp.allow_sign = true;
    CHECK(kp.type("-3"));
    CHECK(kp.value() == -3.0f);
}
