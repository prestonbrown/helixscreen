// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../mock_input_tree.h"
#include "input_device_scanner.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::input::check_capability_bit;
using helix::input::check_capability_bit_at_width;
using helix::input::sysfs_bitmap_word_bits;
using helix::input::sysfs_bitmap_word_bits_for_machine;

namespace fs = std::filesystem;

using helix::test::caps_string;
using helix::test::MockInputTree;
using helix::test::mouse_key_caps;

namespace {

using Caps = std::map<std::string, std::string>;

const Caps kKeyboard{{"key", "40000000"}, {"rel", "0"}, {"abs", "0"}};
constexpr const char* kMceKeys = "30000 0 7 ff87207a c14057ff febeffdf ffefffff ffffffff fffffffe";

struct Dev {
    int event;
    const char* name;
    Caps caps;
    const char* bus = "0003";     // "0005" Bluetooth, "0019" host, "" no bustype file
    const char* vendor = nullptr; // nullptr: the tree's default ids
    const char* product = nullptr;
};

void add_all(MockInputTree& tree, const std::vector<Dev>& devices) {
    for (const auto& d : devices) {
        if (d.vendor) {
            tree.add_device_with_ids(d.event, d.name, d.caps, d.bus, d.vendor, d.product);
        } else {
            tree.add_device(d.event, d.name, d.caps, d.bus);
        }
    }
}

} // namespace

TEST_CASE("check_capability_bit reads sysfs hex bitmaps at the kernel's word width", "[input]") {
    // The kernel prints words with %lx, unpadded, highest first, leading zero words
    // stripped, so the digit count says nothing about the word width.
    const std::string mouse64 = "1f0000 0 0 0 0"; // BTN_LEFT..BTN_EXTRA, x86_64 field report
    const std::string mouse32 = "1f0000 0 0 0 0 0 0 0 0";
    const std::string kb64 = "1000000000007 ff800000000007ff febeffdff3cfffff fffffffffffffffe";
    const std::string pi5_combo = "3 0 0 0 0 0 403ffff 73ffff206efffd f3cfffff ffffffff fffffffe";
    const std::string power32 = "0 0 0 0 0 100000 0 0 0"; // KEY_POWER
    struct Row {
        std::string bitmap;
        int bit;
        int width; // 0: the running kernel's
        bool set;
    };
    const Row rows[] = {
        {"", 0, 0, false},
        {"", 30, 32, false},
        {"", 30, 64, false},
        {"ffffffff", -1, 0, false},
        {"ffffffff", -1, 32, false},
        {"ffffffff", -1, 64, false},
        {"1", 0, 0, true},
        {"0", 0, 0, false},
        {"2", 1, 0, true},
        {"1", 1, 0, false},
        {"40000000", 30, 0, true},
        {"20000000", 30, 0, false},
        {"0 0 0 0 0 0 0 0 0", 272, 0, false},
        {"10000 40000000", 30, 32, true},
        {"10000 40000000", 30, 64, true},
        {"1000040000000", 30, 64, true},
        {"1000040000000", 48, 64, true},
        {mouse64, 272, 64, true},
        {mouse64, 273, 64, true},
        {mouse64, 276, 64, true},
        {mouse64, 330, 64, false},
        {mouse64, 30, 64, false},
        {mouse32, 272, 32, true},
        {mouse32, 273, 32, true},
        {mouse32, 30, 32, false},
        {kb64, 30, 64, true},
        {kb64, 272, 64, false},
        {pi5_combo, 30, 64, true},
        {pi5_combo, 272, 64, true},
        {power32, 116, 32, true},
        {power32, 30, 32, false},
        {"600000 0", 53, 32, true}, // ABS_MT_POSITION_X
        {"600000 0", 54, 32, true},
        // As this machine's own kernel prints a mouse.
        {mouse_key_caps(), 272, 0, true},
        {mouse_key_caps(), 30, 0, false},
    };
    for (const auto& row : rows) {
        INFO("'" << row.bitmap << "' bit " << row.bit << " width " << row.width);
        CHECK((row.width ? check_capability_bit_at_width(row.bitmap, row.bit, row.width)
                         : check_capability_bit(row.bitmap, row.bit)) == row.set);
    }
}

TEST_CASE("sysfs bitmap word width maps kernel arch to word bits", "[input]") {
    SECTION("64-bit kernels") {
        REQUIRE(sysfs_bitmap_word_bits_for_machine("x86_64") == 64);
        REQUIRE(sysfs_bitmap_word_bits_for_machine("aarch64") == 64);
        REQUIRE(sysfs_bitmap_word_bits_for_machine("mips64") == 64);
        REQUIRE(sysfs_bitmap_word_bits_for_machine("riscv64") == 64);
        REQUIRE(sysfs_bitmap_word_bits_for_machine("s390x") == 64);
    }

    SECTION("armv8l is 32-bit userland on a 64-bit kernel") {
        // A 32-bit process on an aarch64 kernel sees COMPAT_UTS_MACHINE
        // "armv8l"; the kernel that printed the bitmap is still 64-bit.
        REQUIRE(sysfs_bitmap_word_bits_for_machine("armv8l") == 64);
    }

    SECTION("32-bit kernels") {
        REQUIRE(sysfs_bitmap_word_bits_for_machine("armv7l") == 32);
        REQUIRE(sysfs_bitmap_word_bits_for_machine("armv6l") == 32);
        REQUIRE(sysfs_bitmap_word_bits_for_machine("i686") == 32);
    }

    SECTION("running machine resolves to a real kernel word width") {
        const int bits = sysfs_bitmap_word_bits();
        REQUIRE((bits == 32 || bits == 64));
    }
}

TEST_CASE("find_mouse_device detects USB HID mice via sysfs", "[input]") {
    const std::string mouse = mouse_key_caps();
    const Caps usb_mouse{{"rel", "3"}, {"key", mouse}, {"abs", "0"}};
    const Caps touch{{"abs", "3"}, {"rel", "0"}, {"key", "0"}};
    // Goodix GT911 reports only ABS_MT_POSITION_X/Y and BTN_TOUCH.
    const Caps mt_touch{{"abs", caps_string({53, 54})}, {"rel", "0"}, {"key", caps_string({330})}};
    // Allwinner sunxi-ir-tx: mouse and keyboard capabilities on the platform bus.
    const Caps mce{{"abs", "0"}, {"rel", "3"}, {"key", kMceKeys}};

    struct Row {
        const char* name;
        std::vector<Dev> devices;
        int found; // event number; -1: none
    };
    const Row rows[] = {
        {"a mouse", {{3, "Logitech USB Mouse", usb_mouse}}, 3},
        {"a Bluetooth mouse", {{0, "BT Mouse", usb_mouse, "0005"}}, 0},
        {"no devices", {}, -1},
        {"a touchscreen", {{0, "Goodix Touchscreen", touch}}, -1},
        {"no BTN_LEFT", {{1, "Some Sensor", {{"rel", "3"}, {"key", "0"}, {"abs", "0"}}}}, -1},
        {"both ABS and REL",
         {{0, "TouchMouseCombo", {{"abs", "3"}, {"rel", "3"}, {"key", mouse}}}},
         -1},
        {"an MT-only touchscreen", {{0, "Goodix Capacitive TouchScreen", mt_touch}}, -1},
        {"BTN_TOUCH without ABS axes",
         {{0,
           "WeirdTouchDevice",
           {{"abs", "0"}, {"rel", "3"}, {"key", caps_string({330, 272, 273, 274, 275, 276})}}}},
         -1},
        {"a mouse beside an MT touchscreen",
         {{0, "Goodix Capacitive TouchScreen", mt_touch}, {2, "USB Mouse", usb_mouse}},
         2},
        {"an IR receiver", {{3, "MCE IR Keyboard/Mouse (sunxi-ir-tx)", mce, "0019"}}, -1},
        {"no bustype file", {{0, "Virtual Mouse", usb_mouse, ""}}, -1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        MockInputTree tree("mouse");
        add_all(tree, row.devices);
        const auto result = helix::input::find_mouse_device(tree.dev_dir, tree.sysfs_dir);
        CHECK((result ? result->event_num : -1) == row.found);
    }
}

TEST_CASE("find_touch_device picks the touchscreen via sysfs", "[input]") {
    const std::string mt_abs = caps_string({53, 54});
    const Caps panel{{"abs", "3"}};
    const Caps gpio_keys{{"abs", "0"}, {"key", caps_string({116})}};
    const char* usb_phys = "usb-0000:01:00.0-1.3/input0";

    struct Attr {
        int event;
        const char* file;
        const char* value;
    };
    struct Row {
        const char* name;
        std::vector<Dev> devices;
        std::vector<Attr> attrs;
        int found; // event number; -1: none
    };
    const Row rows[] = {
        {"an MT-only touchscreen, which the mouse scan skips",
         {{0, "tlsc6x_touch", {{"abs", mt_abs}, {"key", caps_string({330})}}, "0018"}},
         {},
         0},
        {"no touch axes",
         {{0, "gpio-keys", gpio_keys, "0019"},
          {1, "USB Mouse", {{"rel", "3"}, {"key", mouse_key_caps()}, {"abs", "0"}}}},
         {},
         -1},
        {"a non-touch device on a lower event number",
         {{0, "gpio-keys", gpio_keys, "0019"}, {1, "Generic ABS Panel", panel, "0019"}},
         {},
         1},
        {"a known name outranks an unknown one",
         {{0, "Generic ABS Panel", panel, "0019"},
          {3, "Goodix Capacitive TouchScreen", {{"abs", mt_abs}}, "0019"}},
         {},
         3},
        {"INPUT_PROP_DIRECT outranks a USB phys",
         {{0, "USB Digitizer", panel}, {2, "Panel ABS", panel, "0019"}},
         {{0, "phys", usb_phys}, {2, "properties", "2"}},
         2},
        {"a USB phys breaks an equal score",
         {{0, "Panel A", panel, "0019"}, {4, "Panel B", panel}},
         {{4, "phys", usb_phys}},
         4},
        {"equal scores go to the lowest event number",
         {{5, "Panel A", panel, "0019"},
          {2, "Panel B", panel, "0019"},
          {7, "Panel C", panel, "0019"}},
         {},
         2},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        MockInputTree tree("touch");
        add_all(tree, row.devices);
        for (const auto& attr : row.attrs) {
            std::ofstream(tree.sysfs_dir + "/event" + std::to_string(attr.event) + "/device/" +
                          attr.file)
                << attr.value;
        }
        const auto result = helix::input::find_touch_device(tree.dev_dir, tree.sysfs_dir);
        CHECK((result ? result->event_num : -1) == row.found);
        if (result) {
            CHECK(result->path == tree.dev_dir + "/event" + std::to_string(row.found));
        }
    }
}

TEST_CASE("a touch panel that dropped off the bus is reopened only on a real touch device",
          "[input][display]") {
    using helix::input::find_touch_reopen_path;

    SECTION("an override is reopened once its node is back") {
        MockInputTree tree("reopen_override_back");
        tree.add_device(4, "Generic ABS Panel", {{"abs", "3"}}, "0019");

        auto result =
            find_touch_reopen_path(tree.dev_dir + "/event4", tree.dev_dir, tree.sysfs_dir);
        REQUIRE(result.has_value());
        CHECK(*result == tree.dev_dir + "/event4");
    }

    SECTION("an override whose node is still missing waits, even beside another touch panel") {
        MockInputTree tree("reopen_override_missing");
        tree.add_device(1, "Generic ABS Panel", {{"abs", "3"}}, "0019");

        CHECK_FALSE(find_touch_reopen_path(tree.dev_dir + "/event4", tree.dev_dir, tree.sysfs_dir)
                        .has_value());
    }

    SECTION("without an override the panel is found on the node it re-enumerated as") {
        MockInputTree tree("reopen_renumbered");
        tree.add_device(0, "gpio-keys", {{"abs", "0"}, {"key", caps_string({116})}}, "0019");
        tree.add_device(5, "WaveShare WS170120", {{"abs", "3"}});

        auto result = find_touch_reopen_path("", tree.dev_dir, tree.sysfs_dir);
        REQUIRE(result.has_value());
        CHECK(*result == tree.dev_dir + "/event5");
    }

    SECTION("without an override a node with no touch axes is never taken") {
        // Startup on fbdev settles on the first readable event node when no
        // touchscreen exists; a reopen that did the same would end the retry
        // on a keyboard while the panel is still away.
        MockInputTree tree("reopen_no_touch");
        tree.add_device(0, "gpio-keys", {{"abs", "0"}, {"key", caps_string({116})}}, "0019");
        tree.add_device(1, "USB Mouse", {{"rel", "3"}, {"key", mouse_key_caps()}, {"abs", "0"}});

        CHECK_FALSE(find_touch_reopen_path("", tree.dev_dir, tree.sysfs_dir).has_value());
    }
}

TEST_CASE("event_number_for_device reads the number only from an event node", "[input][display]") {
    using helix::input::event_number_for_device;

    SECTION("an event node gives its number") {
        CHECK(event_number_for_device("/dev/input/event7") == 7);
    }

    SECTION("a path with no event node gives none") {
        CHECK(event_number_for_device("/dev/input/mouse0") == -1);
        CHECK(event_number_for_device("/dev/input/by-id/usb-Panel-touch") == -1);
        CHECK(event_number_for_device("event") == -1);
        CHECK(event_number_for_device("") == -1);
    }

    SECTION("an event name in a directory is not the node") {
        CHECK(event_number_for_device("/tmp/event3/touch") == -1);
    }

    SECTION("a link to an event node gives the node's number") {
        MockInputTree tree("event_number_link");
        tree.add_device(5, "Panel", {{"abs", "3"}});
        const std::string link = tree.dev_dir + "/by-id-panel";
        fs::create_symlink(tree.dev_dir + "/event5", link);
        CHECK(event_number_for_device(link) == 5);
    }
}

TEST_CASE("pointer devices are classified by how they position themselves", "[input][rotation]") {
    using helix::input::classify_pointer_capabilities;
    using helix::input::PointerKind;

    // The Pi 3B's ft5x06 and Logitech M705, as its InputScanner logs them.
    const std::string ft5x06_abs = caps_string({0, 1, 47, 53, 54, 57});
    const std::string btn_touch = caps_string({330});

    SECTION("a USB mouse is relative") {
        CHECK(classify_pointer_capabilities("0", "1943", mouse_key_caps()) ==
              PointerKind::Relative);
    }

    SECTION("a touch panel is panel-absolute") {
        CHECK(classify_pointer_capabilities(ft5x06_abs, "0", btn_touch) ==
              PointerKind::PanelAbsolute);
        CHECK(classify_pointer_capabilities("3", "0", "0") == PointerKind::PanelAbsolute);
        CHECK(classify_pointer_capabilities(caps_string({53, 54}), "0", "0") ==
              PointerKind::PanelAbsolute);
    }

    SECTION("touchscreen capabilities win over relative axes") {
        CHECK(classify_pointer_capabilities("3", "3", mouse_key_caps()) ==
              PointerKind::PanelAbsolute);
        CHECK(classify_pointer_capabilities("0", "3", btn_touch) == PointerKind::PanelAbsolute);
    }

    SECTION("relative motion needs both REL_X and REL_Y") {
        CHECK(classify_pointer_capabilities("0", "1", mouse_key_caps()) ==
              PointerKind::PanelAbsolute);
        CHECK(classify_pointer_capabilities("", "", "") == PointerKind::PanelAbsolute);
    }
}

TEST_CASE("pointer_kind_for_device reads the capabilities of the device it names",
          "[input][rotation]") {
    using helix::input::pointer_kind_for_device;
    using helix::input::PointerKind;

    MockInputTree tree("pointer_kind");
    tree.add_device(
        2, "generic ft5x06 (79)",
        {{"abs", caps_string({0, 1, 47, 53, 54, 57})}, {"rel", "0"}, {"key", caps_string({330})}},
        "0018");
    tree.add_device(5, "Logitech M705", {{"abs", "0"}, {"rel", "1943"}, {"key", mouse_key_caps()}});

    SECTION("an event node") {
        CHECK(pointer_kind_for_device(tree.dev_dir + "/event2", tree.sysfs_dir) ==
              PointerKind::PanelAbsolute);
        CHECK(pointer_kind_for_device(tree.dev_dir + "/event5", tree.sysfs_dir) ==
              PointerKind::Relative);
    }

    SECTION("a link to an event node classifies as its target") {
        // Configured devices are often named through /dev/input/by-id, whose names
        // do not start with "event".
        const std::string by_id = tree.base + "/dev/input/by-id";
        fs::create_directories(by_id);
        fs::create_symlink(tree.dev_dir + "/event5", by_id + "/usb-Logitech_M705-event-mouse");
        CHECK(pointer_kind_for_device(by_id + "/usb-Logitech_M705-event-mouse", tree.sysfs_dir) ==
              PointerKind::Relative);
    }

    SECTION("a path whose capabilities cannot be read is panel-absolute") {
        CHECK(pointer_kind_for_device("", tree.sysfs_dir) == PointerKind::PanelAbsolute);
        CHECK(pointer_kind_for_device(tree.dev_dir + "/event9", tree.sysfs_dir) ==
              PointerKind::PanelAbsolute);
    }
}

TEST_CASE("find_keyboard_device finds a keyboard and skips scanners", "[input]") {
    const Dev keyboard{2, "USB Keyboard", kKeyboard};
    const Dev tms{1, "TMS HIDKeyBoard", kKeyboard, "0003", "1a2c", "4c5e"};
    const Caps combo{
        {"key", caps_string({30, 272, 273, 274, 275, 276})}, {"rel", "3"}, {"abs", "0"}};
    const Caps mce{{"abs", "0"}, {"rel", "3"}, {"key", kMceKeys}};

    struct Row {
        const char* name;
        std::vector<Dev> devices;
        const char* exclude; // vendor:product
        const char* found;   // nullptr: none
    };
    const Row rows[] = {
        {"no devices", {}, "", nullptr},
        {"a power button has no KEY_A",
         {{0, "Power Button", {{"key", caps_string({116})}, {"rel", "0"}, {"abs", "0"}}, "0019"}},
         "",
         nullptr},
        {"a keyboard among other devices",
         {{0, "Goodix Touchscreen", {{"key", "0"}, {"abs", "3"}, {"rel", "0"}}, "0018"},
          {1, "Power Button", {{"key", "100000"}, {"abs", "0"}, {"rel", "0"}}, "0019"},
          {2, "USB Keyboard", {{"key", "10000 40000000"}, {"abs", "0"}, {"rel", "0"}}}},
         "",
         "USB Keyboard"},
        {"a keyboard and mouse combo", {{0, "Logitech K400", combo}}, "", "Logitech K400"},
        {"an IR receiver", {{3, "MCE IR Keyboard/Mouse (sunxi-ir-tx)", mce, "0019"}}, "", nullptr},
        {"'scanner' in the name", {{1, "QR SCANNER Pro", kKeyboard}}, "", nullptr},
        {"'barcode' in the name",
         {{1, "Tera Barcode Scanner", kKeyboard}, keyboard},
         "",
         "USB Keyboard"},
        {"the excluded vendor:product", {tms, keyboard}, "1a2c:4c5e", "USB Keyboard"},
        {"only the excluded vendor:product", {tms}, "1a2c:4c5e", nullptr},
        {"nothing excluded", {tms}, "", "TMS HIDKeyBoard"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        MockInputTree tree("kb");
        add_all(tree, row.devices);
        const auto result =
            helix::input::find_keyboard_device(tree.dev_dir, tree.sysfs_dir, row.exclude);
        CHECK((result ? result->name : "") == (row.found ? row.found : ""));
    }
}

TEST_CASE("find_hid_keyboard_devices detects USB HID keyboards for scanner use", "[input]") {
    const Dev barcode{1, "Tera Barcode Scanner", kKeyboard, "0003", "aaaa", "bbbb"};
    const Dev tms{2, "TMS HIDKeyBoard", kKeyboard, "0003", "1a2c", "4c5e"};
    const Dev generic{1, "USBKey Module", kKeyboard, "0003", "1234", "5678"};
    const Dev scanner{2, "Tera Barcode Scanner", kKeyboard, "0003", "aaaa", "bbbb"};

    struct Row {
        const char* name;
        std::vector<Dev> devices;
        const char* configured; // vendor:product; nullptr: the overload without one
        std::vector<std::string> found;
    };
    const Row rows[] = {
        {"a generic keyboard beside a touchscreen",
         {{0, "goodix-ts", {{"abs", "3"}, {"key", "0"}, {"rel", "0"}}, "0018"},
          {2, "USBKey Chip USBKey Module", kKeyboard}},
         nullptr,
         {"USBKey Chip USBKey Module"}},
        {"a named scanner comes first",
         {generic, scanner},
         nullptr,
         {"Tera Barcode Scanner", "USBKey Module"}},
        {"a touchscreen with KEY_A",
         {{0, "goodix-ts", {{"abs", "3"}, {"key", "40000000"}, {"rel", "0"}}}},
         nullptr,
         {}},
        {"not on USB", {{0, "MCE IR Keyboard", kKeyboard, "0019"}}, nullptr, {}},
        {"no KEY_A",
         {{0, "Power Button", {{"key", "100000"}, {"abs", "0"}, {"rel", "0"}}}},
         nullptr,
         {}},
        {"the configured device wins", {barcode, tms}, "1a2c:4c5e", {"TMS HIDKeyBoard"}},
        {"configured but absent", {barcode}, "1a2c:4c5e", {"Tera Barcode Scanner"}},
        {"an empty configured id",
         {generic, scanner},
         "",
         {"Tera Barcode Scanner", "USBKey Module"}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        MockInputTree tree("hid");
        add_all(tree, row.devices);
        const auto result =
            row.configured ? helix::input::find_hid_keyboard_devices(tree.dev_dir, tree.sysfs_dir,
                                                                     row.configured)
                           : helix::input::find_hid_keyboard_devices(tree.dev_dir, tree.sysfs_dir);
        std::vector<std::string> names;
        for (const auto& d : result) {
            names.push_back(d.name);
        }
        CHECK(names == row.found);
    }
}

TEST_CASE("is_vid_pid_blacklisted matches normalized vid:pid entries", "[input]") {
    const struct {
        const char* vendor;
        const char* product;
        std::vector<std::string> blacklist;
        bool listed;
    } rows[] = {
        {"1a2c", "0003", {}, false},
        {"1a2c", "0003", {"1a2c:0003"}, true},
        {"1a2c", "0003", {"1A2C:0003"}, true},
        {"1A2C", "0003", {"1a2c:0003"}, true},
        {"1a2c", "0003", {"  1a2c : 0003  "}, true},
        {"0x1a2c", "0x0003", {"1a2c:0003"}, true},
        {"1a2c", "0003", {"0x1a2c:0x0003"}, true},
        {"1a2c", "0003", {"aaaa:bbbb"}, false},
        {"1a2c", "0003", {"1a2c:9999"}, false},
        {"002c", "261a", {"aaaa:bbbb", "002c:261a", "1111:2222"}, true},
        {"1a2c", "0003", {"1a2c0003"}, false},
        {"1a2c", "0003", {"garbage", "1a2c:0003"}, true},
        {"", "", {"1a2c:0003"}, false},
    };
    for (const auto& row : rows) {
        INFO(row.vendor << ":" << row.product << " in " << row.blacklist.size() << " entries");
        CHECK(helix::input::is_vid_pid_blacklisted(row.vendor, row.product, row.blacklist) ==
              row.listed);
    }
}

TEST_CASE("the keyboard finders honor the device blacklist", "[input]") {
    MockInputTree tree("blacklist");
    add_all(tree, {{1, "Generic HID Keyboard", kKeyboard, "0003", "002c", "261a"},
                   {2, "Real Keyboard", kKeyboard, "0003", "04d9", "a070"}});
    const std::vector<std::string> listed{"002c:261a"};
    const std::vector<std::string> none;

    // Each in turn, since the directory order decides which one is found first.
    auto first = helix::input::find_keyboard_device(tree.dev_dir, tree.sysfs_dir, "", listed);
    REQUIRE(first.has_value());
    CHECK(first->name == "Real Keyboard");
    first = helix::input::find_keyboard_device(tree.dev_dir, tree.sysfs_dir, "", {"04d9:a070"});
    REQUIRE(first.has_value());
    CHECK(first->name == "Generic HID Keyboard");

    auto all = helix::input::find_hid_keyboard_devices(tree.dev_dir, tree.sysfs_dir, listed);
    REQUIRE(all.size() == 1);
    CHECK(all[0].name == "Real Keyboard");
    CHECK(helix::input::find_hid_keyboard_devices(tree.dev_dir, tree.sysfs_dir, none).size() == 2);
    // The overload that takes a configured vendor:product filters it too.
    all = helix::input::find_hid_keyboard_devices(tree.dev_dir, tree.sysfs_dir, std::string(""),
                                                  listed);
    REQUIRE(all.size() == 1);
    CHECK(all[0].name == "Real Keyboard");
}

TEST_CASE("find_configured_hid_device reports only the configured device", "[input]") {
    using helix::input::find_configured_hid_device;
    const std::map<std::string, std::string> kbd_caps{
        {"key", "40000000"}, {"abs", "0"}, {"rel", "0"}};

    SECTION("configured device present is returned") {
        MockInputTree tree("cfg_hid_present");
        tree.add_device_with_ids(1, "Tera Barcode Scanner", kbd_caps, "0003", "aaaa", "bbbb");
        tree.add_device_with_ids(2, "TMS HIDKeyBoard", kbd_caps, "0003", "1a2c", "4c5e");

        auto result = find_configured_hid_device(tree.dev_dir, tree.sysfs_dir, "1a2c:4c5e");
        REQUIRE(result.has_value());
        REQUIRE(result->name == "TMS HIDKeyBoard");
    }

    SECTION("configured device absent does not fall back to another keyboard") {
        MockInputTree tree("cfg_hid_absent");
        tree.add_device_with_ids(1, "Tera Barcode Scanner", kbd_caps, "0003", "aaaa", "bbbb");

        REQUIRE_FALSE(find_configured_hid_device(tree.dev_dir, tree.sysfs_dir, "1a2c:4c5e"));
    }

    SECTION("empty or malformed configured id finds nothing") {
        MockInputTree tree("cfg_hid_empty");
        tree.add_device_with_ids(1, "Tera Barcode Scanner", kbd_caps, "0003", "aaaa", "bbbb");

        REQUIRE_FALSE(find_configured_hid_device(tree.dev_dir, tree.sysfs_dir, ""));
        REQUIRE_FALSE(find_configured_hid_device(tree.dev_dir, tree.sysfs_dir, "aaaabbbb"));
    }

    SECTION("blacklisted configured device is not present") {
        MockInputTree tree("cfg_hid_blacklisted");
        tree.add_device_with_ids(1, "TMS HIDKeyBoard", kbd_caps, "0003", "1a2c", "4c5e");

        REQUIRE_FALSE(find_configured_hid_device(tree.dev_dir, tree.sysfs_dir, "1a2c:4c5e",
                                                 std::vector<std::string>{"1a2c:4c5e"}));
    }
}

TEST_CASE("enumerate_usb_hid_devices returns devices with vendor/product IDs", "[input]") {
    MockInputTree tree("enum");
    CHECK(helix::input::enumerate_usb_hid_devices(tree.dev_dir, tree.sysfs_dir).empty());

    add_all(tree, {{0,
                    "Goodix TS",
                    {{"abs", "3"}, {"key", "40000000"}, {"rel", "0"}},
                    "0003",
                    "1234",
                    "5678"},
                   {1, "USB Keyboard", kKeyboard, "0003", "04d9", "a070"},
                   {2, "TMS HIDKeyBoard", kKeyboard, "0003", "1a2c", "4c5e"},
                   {3, "MCE IR Keyboard", kKeyboard, "0019"}});
    // The touchscreen and the platform-bus device are left out.
    const auto result = helix::input::enumerate_usb_hid_devices(tree.dev_dir, tree.sysfs_dir);
    REQUIRE(result.size() == 2);
    const auto tms = std::find_if(result.begin(), result.end(),
                                  [](const auto& d) { return d.name == "TMS HIDKeyBoard"; });
    REQUIRE(tms != result.end());
    CHECK(tms->vendor_id == "1a2c");
    CHECK(tms->product_id == "4c5e");
    CHECK(tms->event_path.find("event2") != std::string::npos);
}

TEST_CASE("find_volume_key_devices picks devices by their volume key capability", "[input]") {
    using helix::input::find_volume_key_devices;

    MockInputTree tree("volume_keys");
    tree.add_device(0, "mtk-pmic-keys", {{"key", caps_string({102, 116})}}, "0019");
    tree.add_device(1, "generic ft5x06 (79)", {{"key", caps_string({330})}, {"abs", "3"}}, "0018");
    tree.add_device(2, "mt6779-keypad", {{"key", caps_string({114, 115})}}, "0019");
    tree.add_device(3, "USB Keyboard", {{"key", caps_string({30})}});
    tree.add_device(4, "Consumer Control", {{"key", caps_string({115})}});
    tree.add_device(5, "Volume Down Button", {{"key", caps_string({114})}}, "0019");

    const auto found = find_volume_key_devices(tree.dev_dir, tree.sysfs_dir);
    std::vector<int> events;
    for (const auto& d : found) {
        events.push_back(d.event_num);
    }
    CHECK(events == std::vector<int>{2, 4, 5});
    REQUIRE_FALSE(found.empty());
    CHECK(found.front().name == "mt6779-keypad");
    CHECK(found.front().path == tree.dev_dir + "/event2");
}
