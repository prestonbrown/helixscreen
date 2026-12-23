// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "usb_scanner_monitor.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// Define evdev keycodes for test builds (values match linux/input-event-codes.h)
#ifndef KEY_1
#define KEY_1 2
#define KEY_2 3
#define KEY_3 4
#define KEY_4 5
#define KEY_5 6
#define KEY_6 7
#define KEY_7 8
#define KEY_8 9
#define KEY_9 10
#define KEY_0 11
#define KEY_MINUS 12
#define KEY_EQUAL 13
#define KEY_Q 16
#define KEY_W 17
#define KEY_E 18
#define KEY_R 19
#define KEY_T 20
#define KEY_Y 21
#define KEY_U 22
#define KEY_I 23
#define KEY_O 24
#define KEY_P 25
#define KEY_A 30
#define KEY_S 31
#define KEY_D 32
#define KEY_F 33
#define KEY_G 34
#define KEY_H 35
#define KEY_J 36
#define KEY_K 37
#define KEY_L 38
#define KEY_SEMICOLON 39
#define KEY_Z 44
#define KEY_X 45
#define KEY_C 46
#define KEY_V 47
#define KEY_B 48
#define KEY_N 49
#define KEY_M 50
#define KEY_COMMA 51
#define KEY_DOT 52
#define KEY_SLASH 53
#define KEY_LEFTSHIFT 42
#define KEY_LEFTCTRL 29
#define KEY_ENTER 28
#endif

using helix::UsbScannerMonitor;

namespace {
/// Feed a keycode/shift sequence through keycode_to_char on the given layout
/// and return the accumulated decoded string. Skips keycodes that map to 0
/// (as monitor_thread_func does).
struct KeyEvent {
    int keycode;
    bool shift;
};
std::string decode_sequence(const std::vector<KeyEvent>& seq, helix::ScannerKeymap layout) {
    std::string out;
    for (const auto& e : seq) {
        char c = UsbScannerMonitor::keycode_to_char(e.keycode, e.shift, layout);
        if (c != 0)
            out += c;
    }
    return out;
}
} // namespace

TEST_CASE("keycode_to_char decodes the QWERTY keys a scanner types", "[usb_scanner]") {
    struct Row {
        const char* name;
        std::vector<int> keys;
        bool shift;
        const char* typed;
    };
    const Row rows[] = {
        {"digits",
         {KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0},
         false,
         "1234567890"},
        {"letters", {KEY_A, KEY_B, KEY_C, KEY_Z, KEY_M, KEY_Q, KEY_P}, false, "abczmqp"},
        {"shifted letters", {KEY_A, KEY_Z, KEY_M, KEY_S}, true, "AZMS"},
        {"punctuation",
         {KEY_MINUS, KEY_DOT, KEY_SLASH, KEY_EQUAL, KEY_COMMA, KEY_SEMICOLON},
         false,
         "-./=,;"},
        {"shifted punctuation",
         {KEY_SEMICOLON, KEY_MINUS, KEY_EQUAL, KEY_SLASH, KEY_DOT, KEY_COMMA},
         true,
         ":_+?><"},
        {"unmapped keys type nothing", {KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_ENTER, 999}, false, ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        std::vector<KeyEvent> events;
        for (const int key : row.keys) {
            events.push_back({key, row.shift});
        }
        CHECK(decode_sequence(events, helix::ScannerKeymap::Qwerty) == row.typed);
    }
}

TEST_CASE("keycode_to_char: QWERTZ swaps Y and Z", "[usb_scanner]") {
    using helix::ScannerKeymap;
    // KEY_Y keycode (21) yields 'z' on QWERTZ; KEY_Z keycode (44) yields 'y'.
    CHECK(UsbScannerMonitor::keycode_to_char(KEY_Y, false, ScannerKeymap::Qwertz) == 'z');
    CHECK(UsbScannerMonitor::keycode_to_char(KEY_Z, false, ScannerKeymap::Qwertz) == 'y');
    CHECK(UsbScannerMonitor::keycode_to_char(KEY_Y, true, ScannerKeymap::Qwertz) == 'Z');
    CHECK(UsbScannerMonitor::keycode_to_char(KEY_Z, true, ScannerKeymap::Qwertz) == 'Y');
    // All other letters match QWERTY.
    CHECK(UsbScannerMonitor::keycode_to_char(KEY_A, false, ScannerKeymap::Qwertz) == 'a');
    CHECK(UsbScannerMonitor::keycode_to_char(KEY_M, false, ScannerKeymap::Qwertz) == 'm');
}

TEST_CASE("keycode_to_char: AZERTY scanner through QWERTZ produces garbled output",
          "[usb_scanner]") {
    using helix::ScannerKeymap;
    // An AZERTY scanner decoded through the QWERTZ layout types
    // "yeb+spool;qn.s6!" where the label says "web+spoolman:s-1".
    //
    // The AZERTY scanner emits these keycodes for "web+spoolman:s-1":
    const std::vector<KeyEvent> azerty_keycodes = {
        {KEY_Z, false},         // 'w' on AZERTY (keycode 44)
        {KEY_E, false},         // 'e'
        {KEY_B, false},         // 'b'
        {KEY_EQUAL, true},      // '+' (Shift+= on QWERTY/QWERTZ)
        {KEY_S, false},         // 's'
        {KEY_P, false},         // 'p'
        {KEY_O, false},         // 'o'
        {KEY_O, false},         // 'o'
        {KEY_L, false},         // 'l'
        {KEY_SEMICOLON, false}, // 'm' on AZERTY (keycode 39)
        {KEY_Q, false},         // 'a' on AZERTY (keycode 16)
        {KEY_N, false},         // 'n'
        {KEY_DOT, false},       // ':' on AZERTY (unshifted keycode 52)
        {KEY_S, false},         // 's'
        {KEY_6, false},         // '-' on AZERTY (unshifted 6 key → keycode 7)
        {KEY_1, true},          // '1' on AZERTY (shifted 1 key → keycode 2)
    };

    // When decoded through QWERTZ (wrong layout), we get garbled output.
    // KEY_Z(44) → QWERTZ 'y' (not 'w'), KEY_SEMICOLON(39) → QWERTZ ';' (not 'm'),
    // KEY_Q(16) → QWERTZ 'q' (not 'a'), KEY_DOT(52) → QWERTZ '.' (not ':'),
    // KEY_6(7) → QWERTZ '6' (not '-'), KEY_1+shift(2) → QWERTZ '!' (not '1').
    std::string qwertz_result = decode_sequence(azerty_keycodes, ScannerKeymap::Qwertz);
    CHECK(qwertz_result == "yeb+spool;qn.s6!");

    // When decoded through AZERTY (correct layout), we get the right output.
    std::string azerty_result = decode_sequence(azerty_keycodes, ScannerKeymap::Azerty);
    CHECK(azerty_result == "web+spoolman:s-1");
    // The two letters that string does not reach.
    CHECK(UsbScannerMonitor::keycode_to_char(KEY_W, false, ScannerKeymap::Azerty) == 'z');
    CHECK(UsbScannerMonitor::keycode_to_char(KEY_A, false, ScannerKeymap::Azerty) == 'q');

    // The correctly decoded string should parse as Spoolman spool ID 1.
    CHECK(UsbScannerMonitor::check_spoolman_pattern(azerty_result) == 1);

    // The garbled string should NOT parse as Spoolman.
    CHECK(UsbScannerMonitor::check_spoolman_pattern(qwertz_result) == -1);
}

TEST_CASE("parse_keymap recognises supported layouts", "[usb_scanner]") {
    using helix::ScannerKeymap;
    CHECK(UsbScannerMonitor::parse_keymap("qwerty") == ScannerKeymap::Qwerty);
    CHECK(UsbScannerMonitor::parse_keymap("qwertz") == ScannerKeymap::Qwertz);
    CHECK(UsbScannerMonitor::parse_keymap("azerty") == ScannerKeymap::Azerty);
    CHECK(UsbScannerMonitor::parse_keymap("garbage") == ScannerKeymap::Qwerty);
    CHECK(UsbScannerMonitor::parse_keymap("") == ScannerKeymap::Qwerty);
}

TEST_CASE("check_spoolman_pattern reads the spool id from each label format", "[usb_scanner]") {
    struct Row {
        const char* text;
        int id;
    };
    const Row rows[] = {
        {"web+spoolman:s-42", 42},
        {"web+spoolman:s-1", 1},
        {"SM:SPOOL=123", 123},
        {"https://spoolman.local/view/spool/7", 7},
        {"http://localhost:7912/spool/42", 42},
        {"https://example.com/spool/100/", 100},
        {"random text", -1},
        {"12345", -1},
        {"", -1},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text);
        CHECK(UsbScannerMonitor::check_spoolman_pattern(row.text) == row.id);
    }
}

TEST_CASE("UsbScannerMonitor: only a present configured scanner replaces the camera",
          "[usb_scanner][scanner_choice]") {
    const std::string usb_id = "1a2c:4c5e";
    const std::string bt_mac = "AA:BB:CC:DD:EE:FF";

    SECTION("nothing configured uses the camera even with a keyboard attached") {
        // Presence flags describe only configured devices; an auto-detected
        // keyboard can never make them true when nothing is configured.
        CHECK_FALSE(UsbScannerMonitor::use_configured_scanner("", "", false, false));
        CHECK_FALSE(UsbScannerMonitor::use_configured_scanner("", "", true, true));
    }
    SECTION("configured USB scanner present skips the camera") {
        CHECK(UsbScannerMonitor::use_configured_scanner(usb_id, "", true, false));
    }
    SECTION("configured USB scanner absent uses the camera") {
        CHECK_FALSE(UsbScannerMonitor::use_configured_scanner(usb_id, "", false, false));
    }
    SECTION("configured BT scanner present skips the camera") {
        CHECK(UsbScannerMonitor::use_configured_scanner("", bt_mac, false, true));
    }
    SECTION("configured BT absent but configured USB present skips the camera") {
        CHECK(UsbScannerMonitor::use_configured_scanner(usb_id, bt_mac, true, false));
    }
    SECTION("both configured and both absent uses the camera") {
        CHECK_FALSE(UsbScannerMonitor::use_configured_scanner(usb_id, bt_mac, false, false));
    }
}
