// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/gcode_filename.h"
#include "firmware_3mf_extract.h"
#include "print_file_data.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::choose_usb_copy_target;
using helix::firmware_3mf::is_plate_extract;
using helix::gcode::resolve_gcode_filename;

namespace {

/// Names the plugin's link directory for one test and forgets it after.
struct PluginLinkDir {
    explicit PluginLinkDir(const std::string& dir) {
        helix::gcode::set_plugin_link_dir(dir);
    }
    ~PluginLinkDir() {
        helix::gcode::set_plugin_link_dir("");
    }
};

int g_hook_calls = 0;

std::string g_hook_name;

} // namespace

// firmware_3mf::is_plate_extract() - a firmware plate-numbered .3mf extract

TEST_CASE("is_plate_extract() matches only a plate-numbered shadow name",
          "[filename_utils][qidi]") {
    const struct {
        const char* name;
        bool extract;
    } rows[] = {
        // Any non-empty plate id, numeric or not.
        {"shadow_native_plate_1.gcode", true},
        {"shadow_native_plate_12.gcode", true},
        {"shadow_native_plate_007.gcode", true},
        {"shadow_native_plate_A.gcode", true},
        {"shadow_native_plate_.gcode", false},
        {"native_plate_1.gcode", false},
        {"foo_shadow_native_plate_1.gcode", false},
        {"shadow_plate_1.gcode", false},
        {"shadow_native_plate_1.gco", false},
        {"shadow_native_plate_1.txt", false},
        {"shadow_native_plate_1", false},
        {"MyModel.3mf", false},
        {"SHADOW_NATIVE_PLATE_1.GCODE", false},
        {"shadow_native_plate_1.GCODE", false},
        {"", false},
        {".gcode", false},
        {"shadow_native_plate_", false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        CHECK(is_plate_extract(row.name) == row.extract);
    }
}

// resolve_gcode_filename() - rewritten temp path -> original
//
// This is the shared primitive under every "which print is this?" decision in
// ActivePrintMediaManager and PrintStatusPanel. Both sides must agree on its
// answer or the panel's identity comparison against the manager's published
// stamp fails silently, with no retry (prestonbrown/helixscreen#1339).

TEST_CASE("resolve_gcode_filename() recovers the original name from a rewrite",
          "[filename_utils][identity]") {
    const struct {
        const char* path;
        const char* original;
    } rows[] = {
        {".helix_temp/modified_1748_Widget.gcode", "Widget.gcode"},
        {"x/gcode_mod/mod_123_Model.gcode", "Model.gcode"},
        // FIXED_TMP_OK: compared as text only
        {"/tmp/helixscreen_mod_123_Model.gcode", "Model.gcode"},
        // print_stats reports the path relative to the gcodes root.
        {"gcodes/.helix_temp/modified_1748_Widget.gcode", "Widget.gcode"},
        // Only the first underscore after the prefix ends the timestamp.
        {".helix_temp/modified_9876543210_My_Cool_Print.gcode", "My_Cool_Print.gcode"},
        {"plain.gcode", "plain.gcode"},
        {"sub/dir/plain.gcode", "sub/dir/plain.gcode"},
        {"", ""},
        // No timestamp, or nothing after it: a guess would name no file.
        {".helix_temp/modified_mine.gcode", ".helix_temp/modified_mine.gcode"},
        {".helix_temp/modified_123_", ".helix_temp/modified_123_"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.path);
        CHECK(resolve_gcode_filename(row.path) == row.original);
    }
}

TEST_CASE("make_extracted_plate_path() keeps its plate suffix within NAME_MAX",
          "[filename_utils][identity][three_mf]") {
    std::string deep;
    for (int i = 0; i < 30; ++i) {
        deep += "folder_" + std::to_string(i) + "/";
    }
    const std::string staged =
        helix::gcode::make_extracted_plate_path(deep + "Long_Part.gcode.3mf", 4);
    INFO(staged);
    CHECK(staged.size() - std::string(".helix_temp/").size() <= 255);
    CHECK(staged.compare(staged.size() - 9, 9, "~p4.gcode") == 0);
    // Too long to place the archive: a bare name, which is not vouched for.
    CHECK_FALSE(helix::gcode::trusted_original_path(staged));
    CHECK(resolve_gcode_filename(staged) == "Long_Part.gcode.3mf");
    CHECK(helix::gcode::rewritten_archive_plate(staged) == 4);
}

TEST_CASE("make_rewritten_gcode_path() keeps a staged name within NAME_MAX",
          "[filename_utils][identity][reprint]") {
    std::string deep;
    for (int i = 0; i < 30; ++i) {
        deep += "folder_" + std::to_string(i) + "/";
    }
    const std::string original = deep + "benchy.gcode";
    const std::string staged = helix::gcode::make_rewritten_gcode_path(original);
    INFO(staged);
    const std::string name = staged.substr(std::string(".helix_temp/").size());
    CHECK(name.size() <= 255);
    CHECK(name.find('/') == std::string::npos);
    CHECK(helix::gcode::is_uploaded_rewrite_path(staged));
    // Too long to carry the path, so it cannot vouch for one.
    CHECK_FALSE(helix::gcode::trusted_original_path(staged));
    CHECK(resolve_gcode_filename(staged) == "benchy.gcode");

    // A cut that falls inside a multibyte character moves to the next one.
    for (int pad = 0; pad < 3; ++pad) {
        std::string cjk;
        for (int i = 0; i < 90; ++i) {
            cjk += "\xE6\xA8\xA1"; // 模, three bytes
        }
        const std::string staged_cjk = helix::gcode::make_rewritten_gcode_path(
            cjk + std::string(static_cast<size_t>(pad), 'a') + ".gcode");
        const std::string cut = staged_cjk.substr(std::string(".helix_temp/modified_").size());
        const std::string kept = cut.substr(cut.find('_') + 1);
        INFO("pad " << pad);
        CHECK(staged_cjk.size() - std::string(".helix_temp/").size() <= 255);
        REQUIRE_FALSE(kept.empty());
        CHECK((static_cast<unsigned char>(kept[0]) & 0xC0) != 0x80);
        CHECK(kept.substr(kept.size() - 6) == ".gcode");
    }

    const std::string long_name = std::string(250, 'x') + ".gcode";
    const std::string staged_long = helix::gcode::make_rewritten_gcode_path(long_name);
    CHECK(staged_long.size() - std::string(".helix_temp/").size() <= 255);
    CHECK(staged_long.substr(staged_long.size() - 6) == ".gcode");
}

// thumbnail_source_describes() - may this override still name this print?

TEST_CASE("the plugin's link directory comes from its status, the hidden default always",
          "[filename_utils][identity][staging]") {
    // Not reported yet: only the plugin's default resolves.
    CHECK(resolve_gcode_filename(".helix_print/full/parts/benchy.gcode") == "parts/benchy.gcode");
    CHECK_FALSE(helix::gcode::is_rewritten_gcode_path("helix_print/full/parts/benchy.gcode"));
    CHECK_FALSE(helix::gcode::is_app_managed_directory("helix_print"));

    PluginLinkDir dir("helix_print/");
    CHECK(resolve_gcode_filename(".helix_print/full/parts/benchy.gcode") == "parts/benchy.gcode");
    CHECK(resolve_gcode_filename("helix_print/full/parts/benchy.gcode") == "parts/benchy.gcode");
    CHECK(helix::gcode::trusted_original_path("helix_print/full/parts/benchy.gcode") ==
          "parts/benchy.gcode");
    CHECK(helix::gcode::is_rewritten_gcode_path("helix_print/benchy.gcode"));
    CHECK_FALSE(helix::gcode::is_uploaded_rewrite_path("helix_print/benchy.gcode"));
    CHECK(helix::gcode::is_app_managed_directory("helix_print"));
}

TEST_CASE("contains_cjk() finds the CJK blocks and nothing beside them", "[filename_utils][cjk]") {
    using helix::gcode::contains_cjk;
    CHECK(contains_cjk("测试"));
    CHECK(contains_cjk("benchy_ねこ"));
    CHECK(contains_cjk("カメラ"));
    CHECK(contains_cjk("part（1）"));
    CHECK(contains_cjk("\xe3\x80\x81")); // U+3001, the first block's comma
    CHECK(contains_cjk("\xe3\x83\xbf")); // U+30FF, last katakana
    CHECK(contains_cjk("\xe3\x90\x80")); // U+3400, extension A
    CHECK(contains_cjk("\xe9\xbf\xbf")); // U+9FFF
    CHECK(contains_cjk("\xef\xbd\x9e")); // U+FF5E, last fullwidth ASCII
    CHECK(contains_cjk("\xef\xbd\xa1")); // U+FF61, first halfwidth katakana
    CHECK(contains_cjk("\xef\xbe\x9f")); // U+FF9F, last halfwidth katakana
    CHECK_FALSE(contains_cjk(""));
    CHECK_FALSE(contains_cjk("benchy_v2.gcode"));
    CHECK_FALSE(contains_cjk("Überteil — Привет"));
    CHECK_FALSE(contains_cjk("한국어"));
    CHECK_FALSE(contains_cjk("\xe3\x84\x85"));     // U+3105 bopomofo, past katakana
    CHECK_FALSE(contains_cjk("\xe4\xb7\x80"));     // U+4DC0, between ext A and unified
    CHECK_FALSE(contains_cjk("\xef\xbd\x9f"));     // U+FF5F, a fullwidth paren nothing bakes
    CHECK_FALSE(contains_cjk("\xef\xbe\xa0"));     // U+FFA0, halfwidth hangul
    CHECK_FALSE(contains_cjk("\xe3\x82\x97"));     // U+3097, unassigned in hiragana
    CHECK_FALSE(contains_cjk("\xf0\x9f\x98\x80")); // emoji
    CHECK_FALSE(contains_cjk("\xe6\xb5"));         // truncated sequence
    CHECK_FALSE(contains_cjk("\xe6\x41\x8b"));     // broken continuation byte
}

// Naming a USB file's copy in Moonraker's usb_prints folder.

TEST_CASE("choose_usb_copy_target never replaces a different file", "[usb][usb_copy_name]") {
    SECTION("absent: the file's own name, uploaded") {
        const auto t = choose_usb_copy_target("part.gcode", 100, {});
        CHECK(t.name == "part.gcode");
        CHECK_FALSE(t.reuse);
    }

    SECTION("present with the same size: reused") {
        const auto t = choose_usb_copy_target("part.gcode", 100, {{"part.gcode", 100}});
        CHECK(t.name == "part.gcode");
        CHECK(t.reuse);
    }

    SECTION("present with another size: the first suffix") {
        const auto t = choose_usb_copy_target("part.gcode", 100, {{"part.gcode", 99}});
        CHECK(t.name == "part (2).gcode");
        CHECK_FALSE(t.reuse);
    }

    SECTION("suffix (2) holding another file too: (3)") {
        const auto t =
            choose_usb_copy_target("part.gcode", 100, {{"part.gcode", 99}, {"part (2).gcode", 98}});
        CHECK(t.name == "part (3).gcode");
        CHECK_FALSE(t.reuse);
    }

    SECTION("an earlier suffixed copy of the same size is reused") {
        const auto t = choose_usb_copy_target("part.gcode", 100,
                                              {{"part.gcode", 99}, {"part (2).gcode", 100}});
        CHECK(t.name == "part (2).gcode");
        CHECK(t.reuse);
    }

    SECTION("the suffix goes before the last extension only") {
        const auto t = choose_usb_copy_target("cube.v2.gcode", 1, {{"cube.v2.gcode", 2}});
        CHECK(t.name == "cube.v2 (2).gcode");
    }

    SECTION("no extension") {
        const auto t = choose_usb_copy_target("part", 1, {{"part", 2}});
        CHECK(t.name == "part (2)");
    }
}

// macOS writes a Hangul name as conjoining jamo, which no font draws.
TEST_CASE("A decomposed Hangul filename is shown composed", "[filename_utils][hangul]") {
    using helix::gcode::compose_hangul;
    // 한글: lead + vowel + trail, twice.
    const std::string jamo = "\u1112\u1161\u11AB\u1100\u1173\u11AF";
    CHECK(helix::gcode::get_display_filename("models/" + jamo + ".gcode") == "한글");
    CHECK(helix::gcode::strip_slicer_suffix(jamo + "_PLA_1h2m.gcode") == "한글.gcode");
    // A composed syllable takes a following trail; a lone jamo stays as it is.
    CHECK(compose_hangul("\uAC00\u11A8a\u1100") == "각a\u1100");
}
