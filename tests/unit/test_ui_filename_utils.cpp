// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/gcode_filename.h"
#include "firmware_3mf_extract.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::firmware_3mf::extract_name;
using helix::firmware_3mf::is_plate_extract;
using helix::gcode::has_printable_extension;
using helix::gcode::resolve_gcode_filename;
using helix::gcode::thumbnail_source_describes;

// has_printable_extension() - the one printable-extension list
//
// The Moonraker file list, the USB stick scanner and the display-name stripper
// all decide "is this a printable file" through this predicate. A FAT stick
// mounted without long-filename support hands the scanner 8.3 upper-case names
// like 3DBENC~1.GCO, so case-insensitivity and the short extensions are not
// cosmetic.

TEST_CASE("has_printable_extension() knows what Klipper can print", "[filename_utils][printable]") {
    const struct {
        const char* name;
        bool printable;
    } rows[] = {
        {"benchy.gcode", true},
        {"benchy.gco", true},
        {"benchy.g", true},
        {"plate.3mf", true},
        {"3DBENC~1.GCO", true},
        {"BENCHY.GCODE", true},
        {"Job.G", true},
        {"PLATE.3MF", true},
        {"a.g", true},
        {"a.gco", true},
        // Klipper cannot execute .bgcode or .ufp; a bare extension is a hidden dotfile.
        {"notes.txt", false},
        {"firmware.bin", false},
        {"job.bgcode", false},
        {"package.ufp", false},
        {"", false},
        {"gcode", false},
        {".gcode", false},
        {".g", false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        CHECK(has_printable_extension(row.name) == row.printable);
    }
}

// names_a_print_file() - could a print job by this name be a file Moonraker holds

TEST_CASE("names_a_print_file() tells a file from a job with none behind it",
          "[filename_utils][printable]") {
    const struct {
        const char* name;
        bool is_file;
    } rows[] = {
        // Moonraker's VALID_GCODE_EXTS, plus the helix_print plugin's .3mf.
        {"part.gcode", true},
        {"part.g", true},
        {"part.gco", true},
        {"part.ufp", true},
        {"part.nc", true},
        {"plate.gcode.3mf", true},
        {"PA tower v2.GCODE", true},
        {"MILL.NC", true},
        {"PA tower", false}, // Kalico PRINT_PA_TOWER
        {"", false},
        {".nc", false},
        {"notes.txt", false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        CHECK(helix::gcode::names_a_print_file(row.name) == row.is_file);
    }
}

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

TEST_CASE("extract_name() names the plate G-code QIDI extracts into .temp",
          "[filename_utils][qidi]") {
    CHECK(extract_name("Benchy.gcode.3mf") == "Benchy.gcode");
    CHECK(extract_name("sub/dir/Benchy.gcode.3mf") == "Benchy.gcode");
    CHECK(extract_name("Benchy.3mf") == "Benchy.gcode");
    // QIDI tests the inner ".gcode" case-sensitively and so appends one to
    // an upper-case name.
    CHECK(extract_name("X.GCODE.3MF") == "X.GCODE.gcode");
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

TEST_CASE("make_rewritten_gcode_path() keeps the original's whole path recoverable",
          "[filename_utils][identity][reprint]") {
    for (const std::string original :
         {"benchy.gcode", "parts/benchy.gcode", "a/b/My_Part.gcode", "odd~s~~name/x~.gcode"}) {
        const std::string staged = helix::gcode::make_rewritten_gcode_path(original);
        INFO(staged);
        // One flat file in the staging directory: the cleanups list it there.
        CHECK(staged.rfind(".helix_temp/modified_", 0) == 0);
        CHECK(staged.find('/', std::string(".helix_temp/").size()) == std::string::npos);
        CHECK(helix::gcode::is_uploaded_rewrite_path(staged));
        CHECK(resolve_gcode_filename(staged) == original);
        CHECK(resolve_gcode_filename("gcodes/" + staged) == original);
    }
}

TEST_CASE("resolve_gcode_filename() decodes a staged subfolder path",
          "[filename_utils][identity][reprint]") {
    CHECK(resolve_gcode_filename(".helix_temp/modified_1748p_parts~sbenchy.gcode") ==
          "parts/benchy.gcode");
    // Without the path marker the name is a bare filename, taken literally.
    CHECK(resolve_gcode_filename(".helix_temp/modified_1748_a~sb.gcode") == "a~sb.gcode");
}

TEST_CASE("resolve_gcode_filename() unwraps a HelixPrint plugin symlink path",
          "[filename_utils][identity][reprint]") {
    CHECK(resolve_gcode_filename(".helix_print/parts/benchy.gcode") == "parts/benchy.gcode");
    CHECK(resolve_gcode_filename(".helix_print/benchy.gcode") == "benchy.gcode");
    // Only the plugin's own directory, as the leading segment.
    CHECK(resolve_gcode_filename("my.helix_print/b.gcode") == "my.helix_print/b.gcode");
    CHECK_FALSE(helix::gcode::is_rewritten_gcode_path("models/.helix_print/full/x.gcode"));
    CHECK(resolve_gcode_filename("models/.helix_print/full/x.gcode") ==
          "models/.helix_print/full/x.gcode");
    CHECK(helix::gcode::trusted_original_path("models/.helix_print/full/x.gcode") ==
          "models/.helix_print/full/x.gcode");
    CHECK(resolve_gcode_filename(".helix_print/") == ".helix_print/");

    // A plugin-started print is ours, but its symlink is the plugin's to remove.
    CHECK(helix::gcode::is_rewritten_gcode_path(".helix_print/parts/benchy.gcode"));
    CHECK_FALSE(helix::gcode::is_uploaded_rewrite_path(".helix_print/parts/benchy.gcode"));
    CHECK_FALSE(helix::gcode::is_rewritten_gcode_path("my.helix_print/b.gcode"));
}

TEST_CASE("trusted_original_path() answers only for names that place the original",
          "[filename_utils][identity][reprint]") {
    using helix::gcode::trusted_original_path;
    // Not a rewrite: the path names itself.
    CHECK(trusted_original_path("parts/benchy.gcode") == "parts/benchy.gcode");
    // Whole-path forms.
    CHECK(trusted_original_path(helix::gcode::make_rewritten_gcode_path("parts/benchy.gcode")) ==
          "parts/benchy.gcode");
    CHECK(trusted_original_path(".helix_print/full/parts/benchy.gcode") == "parts/benchy.gcode");
    CHECK(trusted_original_path(".helix_print/full/benchy.gcode") == "benchy.gcode");
    // Bare-filename forms could be a same-named file in any folder.
    CHECK_FALSE(trusted_original_path(".helix_temp/modified_1748_benchy.gcode"));
    CHECK_FALSE(trusted_original_path(".helix_print/benchy.gcode"));
    CHECK_FALSE(trusted_original_path("x/gcode_mod/mod_1_benchy.gcode"));
    CHECK_FALSE(trusted_original_path(".helix_temp/modified_mine.gcode"));
    // resolve_gcode_filename() still guesses, for display and lookups.
    CHECK(resolve_gcode_filename(".helix_print/benchy.gcode") == "benchy.gcode");
    CHECK(resolve_gcode_filename(".helix_print/full/parts/benchy.gcode") == "parts/benchy.gcode");
}

TEST_CASE("make_extracted_plate_path() stages a .gcode that maps back to its archive",
          "[filename_utils][identity][three_mf]") {
    using helix::gcode::make_extracted_plate_path;
    using helix::gcode::rewritten_archive_plate;
    using helix::gcode::trusted_original_path;
    for (const std::string original :
         {"X.gcode.3mf", "parts/X.gcode.3mf", "odd~p9~s/x~~.3mf", "a~p3.gcode.3mf"}) {
        const std::string staged = make_extracted_plate_path(original, 9);
        INFO(staged);
        CHECK(staged.rfind(".helix_temp/modified_", 0) == 0);
        CHECK(staged.size() > 6);
        CHECK(staged.compare(staged.size() - 6, 6, ".gcode") == 0);
        CHECK(helix::gcode::is_uploaded_rewrite_path(staged));
        CHECK(resolve_gcode_filename(staged) == original);
        CHECK(trusted_original_path(staged) == original);
        CHECK(rewritten_archive_plate(staged) == 9);
    }
    // An ordinary staged copy names no plate.
    CHECK(rewritten_archive_plate(helix::gcode::make_rewritten_gcode_path("X.gcode")) == 0);
    CHECK(rewritten_archive_plate("X.gcode") == 0);
    CHECK(rewritten_archive_plate(make_extracted_plate_path("X.gcode.3mf", 12)) == 12);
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

TEST_CASE("thumbnail_source_describes() keeps a source only for its own print",
          "[filename_utils][identity]") {
    const struct {
        const char* print;
        const char* source;
        bool describes;
    } rows[] = {
        {"Widget.gcode", "Widget.gcode", true},
        {".helix_temp/modified_1748_Widget.gcode", "Widget.gcode", true},
        // print_stats may report a path while the override holds a bare name, or the reverse.
        {"sub/dir/Widget.gcode", "Widget.gcode", true},
        {"Widget.gcode", "other/dir/Widget.gcode", true},
        // ANY rewritten path: only this app produces one, for a print it started with the
        // override being held, and the original may not be recoverable from the string.
        {".helix_temp/modified_1748_Widget.gcode", "SomethingElse.gcode", true},
        {".helix_temp/modified_mine.gcode", "Unrecoverable.gcode", true},
        // Print A's override must not survive into print B.
        {"printB.gcode", "printA.gcode", false},
        {"dir/printB.gcode", "other/printA.gcode", false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.print, row.source);
        CHECK(thumbnail_source_describes(row.print, row.source) == row.describes);
    }
}

TEST_CASE("is_3mf() matches a .3mf suffix in any case", "[filename_utils][qidi_3mf]") {
    using helix::gcode::is_3mf;
    CHECK(is_3mf("Foo (PETG).gcode.3mf"));
    CHECK(is_3mf("dir/Model.3MF"));
    CHECK_FALSE(is_3mf(".3mf"));
    CHECK_FALSE(is_3mf("Foo.gcode"));
    CHECK_FALSE(is_3mf("shadow_native_plate_1.gcode"));
    CHECK_FALSE(is_3mf("3mf"));
    CHECK_FALSE(is_3mf("foo3mf"));
    CHECK_FALSE(is_3mf("Foo.3mf.gcode"));
    CHECK_FALSE(is_3mf(""));
}

TEST_CASE("strip_gcode_extension() removes a whole .gcode.3mf", "[filename_utils][qidi_3mf]") {
    using helix::gcode::get_display_filename;
    using helix::gcode::strip_gcode_extension;
    CHECK(strip_gcode_extension("Foo (PETG).gcode.3mf") == "Foo (PETG)");
    CHECK(strip_gcode_extension("Foo.GCODE.3MF") == "Foo");
    CHECK(strip_gcode_extension("Foo.gco.3mf") == "Foo");
    CHECK(strip_gcode_extension("Model.3mf") == "Model");
    CHECK(strip_gcode_extension("Model.3mf.3mf") == "Model.3mf");
    CHECK(strip_gcode_extension(".3mf") == ".3mf");
    CHECK(strip_gcode_extension("Foo.gcode") == "Foo");
    CHECK(get_display_filename("dir/Foo (PETG).gcode.3mf") == "Foo (PETG)");
}

TEST_CASE("get_filename_basename() and gcode_dir_of() split at the last slash only",
          "[filename_utils][path_split]") {
    const std::pair<std::string, std::pair<std::string, std::string>> cases[] = {
        {"a.gcode", {"a.gcode", ""}},
        {"/a.gcode", {"a.gcode", ""}},
        {"dir/", {"", "dir"}},
        {"/", {"", ""}},
        {"a/b/c.gcode", {"c.gcode", "a/b"}},
        {"", {"", ""}},
        {"x.gcode/y.gcode", {"y.gcode", "x.gcode"}},
        {"sub.gcode/", {"", "sub.gcode"}},
        {"a\\b.gcode", {"a\\b.gcode", ""}},
    };
    for (const auto& [path, want] : cases) {
        INFO("path='" << path << "'");
        CHECK(helix::gcode::get_filename_basename(path) == want.first);
        CHECK(helix::gcode_dir_of(path) == want.second);
    }
}

TEST_CASE("a visible staging root stages where dot-directory-blind Klipper can print",
          "[filename_utils][identity][staging]") {
    using helix::gcode::StagingRoot;
    const std::string rewritten =
        helix::gcode::make_rewritten_gcode_path("parts/benchy.gcode", StagingRoot::Visible);
    const std::string extracted =
        helix::gcode::make_extracted_plate_path("X.gcode.3mf", 9, StagingRoot::Visible);
    for (const auto& staged : {rewritten, extracted}) {
        INFO(staged);
        CHECK(staged.rfind("helix_staging/modified_", 0) == 0);
        CHECK(helix::gcode::is_uploaded_rewrite_path(staged));
        CHECK(helix::gcode::is_rewritten_gcode_path(staged));
    }
    CHECK(resolve_gcode_filename(rewritten) == "parts/benchy.gcode");
    CHECK(helix::gcode::trusted_original_path(rewritten) == "parts/benchy.gcode");
    CHECK(helix::gcode::trusted_original_path(extracted) == "X.gcode.3mf");
    CHECK(helix::gcode::rewritten_archive_plate(extracted) == 9);
    CHECK(helix::gcode::make_rewritten_gcode_path("a.gcode").rfind(".helix_temp/modified_", 0) ==
          0);

    // A user folder that merely ends in the name is not the staging directory.
    CHECK_FALSE(helix::gcode::is_uploaded_rewrite_path("myhelix_staging/modified_1p_a.gcode"));
    CHECK_FALSE(helix::gcode::is_uploaded_rewrite_path("x.helix_temp/modified_1p_a.gcode"));
}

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
} // namespace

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

TEST_CASE("staging follows the plugin's answer, else the printer database",
          "[filename_utils][staging]") {
    using helix::gcode::staging_root_for;
    using helix::gcode::StagingRoot;
    // The plugin present and its directory known: its visibility decides.
    CHECK(staging_root_for(true, "helix_print", false) == StagingRoot::Visible);
    CHECK(staging_root_for(true, ".helix_print", true) == StagingRoot::Hidden);
    // No plugin, or one that named no directory: the database flag.
    CHECK(staging_root_for(false, "helix_print", false) == StagingRoot::Hidden);
    CHECK(staging_root_for(false, "", true) == StagingRoot::Visible);
    CHECK(staging_root_for(true, "", true) == StagingRoot::Visible);
    CHECK(staging_root_for(true, "", false) == StagingRoot::Hidden);
}

TEST_CASE("only the root's staging directories hold the app's copies",
          "[filename_utils][staging]") {
    CHECK(helix::gcode::staging_dirs() == std::vector<std::string>{".helix_temp", "helix_staging"});
    CHECK(helix::gcode::is_app_managed_directory("helix_staging"));
    CHECK_FALSE(helix::gcode::is_app_managed_directory("helix_print")); // until the plugin says
    CHECK_FALSE(helix::gcode::is_app_managed_directory("parts"));
    CHECK_FALSE(helix::gcode::is_app_managed_directory(".helix_temp"));

    const struct {
        const char* path;
        bool ours;
    } rows[] = {
        {".helix_temp/modified_1p_a.gcode", true},
        {"gcodes/.helix_temp/modified_1p_a.gcode", true},
        {"helix_staging/modified_1p_a.gcode", true},
        // A user folder of that name deeper down is the user's: never deleted.
        {"jobs/helix_staging/modified_1p_a.gcode", false},
        {"jobs/.helix_temp/modified_1p_a.gcode", false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.path);
        CHECK(helix::gcode::is_uploaded_rewrite_path(row.path) == row.ours);
    }
    CHECK(resolve_gcode_filename("jobs/helix_staging/modified_1p_a.gcode") ==
          "jobs/helix_staging/modified_1p_a.gcode");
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

namespace {
int g_hook_calls = 0;
std::string g_hook_name;
void count_displayed_filename(std::string_view name) {
    ++g_hook_calls;
    g_hook_name = std::string(name);
}
} // namespace

TEST_CASE("formatting a filename for display reports only CJK names to the hook",
          "[filename_utils][cjk]") {
    g_hook_calls = 0;
    helix::gcode::set_displayed_filename_hook(&count_displayed_filename);

    helix::gcode::get_display_filename("dir/benchy.gcode");
    helix::gcode::strip_gcode_extension("cube.gcode.3mf");
    CHECK(g_hook_calls == 0);

    helix::gcode::get_display_filename("模型/猫.gcode");
    CHECK(g_hook_calls >= 1);
    CHECK(g_hook_name == "猫.gcode");

    helix::gcode::set_displayed_filename_hook(nullptr);
    g_hook_calls = 0;
    helix::gcode::get_display_filename("猫.gcode");
    CHECK(g_hook_calls == 0);
}

// strip_slicer_suffix() - the slicer's "_{filament}_{layer}_{time}" tail on a
// job's shown name

TEST_CASE("strip_slicer_suffix() drops the slicer's tail and nothing else",
          "[filename_utils][slicer_suffix]") {
    const struct {
        const char* name;
        const char* shown;
    } rows[] = {
        // {filament}_{layer}_{time}, any of the first two missing.
        {"ECC_0.4_180_long_m2_nut_adapter_x6_Elegoo ASA _0.2_1h54m",
         "ECC_0.4_180_long_m2_nut_adapter_x6"},
        {"Benchy_PLA_1h2m", "Benchy"},
        {"bracket_PETG_45m", "bracket"},
        {"gear_PLA-CF_0.28mm_2d3h12m", "gear"},
        {"clip_Generic petg_0.16_1h2m3s", "clip"},
        {"hook_12m", "hook"},
        {"pin_PLA_40s", "pin"},
        {"tab_PETG_0.2_35m12s", "tab"},
        // No trailing print time: untouched.
        {"3DBenchy", "3DBenchy"},
        {"PLA_test", "PLA_test"},
        {"part_v2_0.2", "part_v2_0.2"},
        {"part_PLA_0.2", "part_PLA_0.2"},
        {"part_1h2m_PLA", "part_1h2m_PLA"},
        {"part_h2m", "part_h2m"},
        {"part_12", "part_12"},
        {"part_2m1h", "part_2m1h"},
        {"Logo_3D", "Logo_3D"},
        {"lithophane_2d", "lithophane_2d"},
        {"Part_1H54M", "Part_1H54M"},
        {"", ""},
        // Stops at the first token that is not slicer metadata.
        {"PLA_holder_PLA_1h", "PLA_holder"},
        {"planter_x2_0.2_3h", "planter_x2"},
        {"my_explanation_0.2_3h", "my_explanation"},
        {"displayed_name_3h", "displayed_name"},
        // Never leaves an empty name; keeps the extension and the folder.
        {"1h2m", "1h2m"},
        {"_1h2m", "_1h2m"},
        {"PLA_1h2m", "PLA"},
        {"Benchy_PLA_1h2m.gcode", "Benchy.gcode"},
        {"dir/Benchy_PLA_0.2_1h2m.gcode.3mf", "dir/Benchy.gcode.3mf"},
        {"PLA/_1h2m.gcode", "PLA/_1h2m.gcode"},
        {"dir_PLA/x_1h.gcode", "dir_PLA/x.gcode"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        CHECK(helix::gcode::strip_slicer_suffix(row.name) == row.shown);
    }
}

TEST_CASE("get_job_display_name() is the display filename without the slicer tail",
          "[filename_utils][slicer_suffix]") {
    using helix::gcode::get_job_display_name;
    CHECK(get_job_display_name("sub/Benchy_PLA_0.2_1h2m.gcode") == "Benchy");
    CHECK(get_job_display_name("sub/3DBenchy.gcode") == "3DBenchy");
}
