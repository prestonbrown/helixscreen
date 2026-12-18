// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_preview_fetch.cpp
 * @brief What the print-status G-code fetch does with the disk cache, a
 *        closed panel and a failing metadata lookup.
 *
 * Every download is held by the transfer mock until the test releases it, so a
 * test decides when a transfer lands relative to a close, a reopen or a second
 * fetch.
 */

#include "ui_gcode_viewer.h"
#include "ui_panel_print_status.h"

#include "../test_helpers/print_status_preview_fixture.h"
#include "config.h"
#include "gcode_preview_cache.h"

#include <fstream>

using print_status_preview_test::PrintStatusPreviewFixture;

namespace {

constexpr const char* kPrintA = "pause_markers_demo.gcode";

/// The one cached preview copy in the fixture's private cache directory, or
/// empty when there is none.
std::filesystem::path cached_copy(const std::filesystem::path& cache_root) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(cache_root / "gcode_temp", ec)) {
        if (entry.path().filename().string().rfind(helix::gcode::kPreviewCachePrefix, 0) == 0) {
            return entry.path();
        }
    }
    return {};
}

/// Points the connected printer at @p host for the test, then puts the previous
/// address back.
class ScopedMoonrakerHost {
  public:
    explicit ScopedMoonrakerHost(const std::string& host)
        : key_(helix::Config::get_instance()->df() + "moonraker_host"),
          previous_(helix::Config::get_instance()->get<std::string>(key_, "")) {
        helix::Config::get_instance()->set(key_, host);
    }
    ~ScopedMoonrakerHost() {
        helix::Config::get_instance()->set(key_, previous_);
    }

  private:
    std::string key_;
    std::string previous_;
};

} // namespace

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: a download that lands after the tree is destroyed shows nothing",
                 "[print_status][preview_fetch][slow]") {
    report_print(kPrintA);
    start_fetch(kPrintA);

    PrintStatusPanelTestAccess::ui_destroyed(*panel_);
    land_dropped(kPrintA);

    CHECK(gcode_displayed_file().empty());
    CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer_));
}

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: a cached copy of the wrong size is downloaded again",
                 "[print_status][preview_fetch][slow]") {
    report_print(kPrintA);

    // Seed the cache with a copy the server's file cannot match.
    start_fetch(kPrintA);
    const auto cache_root = cache_.dir;
    REQUIRE(transfers_.release(kPrintA));
    drain();
    const auto copy = cached_copy(cache_root);
    REQUIRE_FALSE(copy.empty());
    {
        std::ofstream truncated(copy, std::ios::binary | std::ios::trunc);
        truncated << "partial";
    }

    const size_t held_before = transfers_.held_count();
    PrintStatusPanelTestAccess::load_gcode_for_viewing(*panel_, kPrintA);
    drain();

    CHECK(transfers_.held_count() == held_before + 1);
}

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: a cached copy of the right size is not downloaded again",
                 "[print_status][preview_fetch][slow]") {
    report_print(kPrintA);
    start_fetch(kPrintA);
    land(kPrintA);
    REQUIRE_FALSE(cached_copy(cache_.dir).empty());

    PrintStatusPanelTestAccess::load_gcode_for_viewing(*panel_, kPrintA);
    drain();

    CHECK(transfers_.held_count() == 0);
}

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: a metadata failure leaves a rendered preview on screen",
                 "[print_status][preview_fetch][slow]") {
    report_print(kPrintA);
    start_fetch(kPrintA);
    land(kPrintA);
    REQUIRE(helix::ui::gcode_viewer_has_content(viewer_));

    helix::ScopedEnv metadata_fails("HELIX_MOCK_METADATA_404", "1");
    PrintStatusPanelTestAccess::load_gcode_for_viewing(*panel_, kPrintA);
    drain();

    CHECK(helix::ui::gcode_viewer_has_content(viewer_));
    CHECK(gcode_displayed_file() == kPrintA);
    CHECK(transfers_.held_count() == 0);
}

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: closing and reopening mid-download keeps one transfer",
                 "[print_status][preview_fetch][slow]") {
    report_print(kPrintA);
    start_fetch(kPrintA);

    // Destroy-on-close, then the reopened tree asks for the same file again.
    PrintStatusPanelTestAccess::ui_destroyed(*panel_);
    PrintStatusPanelTestAccess::set_gcode_viewer(*panel_, viewer_);
    PrintStatusPanelTestAccess::load_gcode_for_viewing(*panel_, kPrintA);
    drain();

    CHECK(transfers_.held_count() == 1);

    // The one transfer serves the reopened tree.
    land(kPrintA);
    CHECK(gcode_displayed_file() == kPrintA);
}

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: a download started before a close is not loaded into a new tree",
                 "[print_status][preview_fetch][slow]") {
    report_print(kPrintA);
    start_fetch(kPrintA);

    PrintStatusPanelTestAccess::ui_destroyed(*panel_);
    PrintStatusPanelTestAccess::set_gcode_viewer(*panel_, viewer_);
    land_dropped(kPrintA);

    CHECK(gcode_displayed_file().empty());
    CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer_));
}

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: another printer's copy of a same-named file is not reused",
                 "[print_status][preview_fetch][slow]") {
    report_print(kPrintA);
    {
        ScopedMoonrakerHost first("printer-one.local");
        start_fetch(kPrintA);
        land(kPrintA);
        REQUIRE_FALSE(cached_copy(cache_.dir).empty());
    }

    ScopedMoonrakerHost second("printer-two.local");
    const size_t held_before = transfers_.held_count();
    PrintStatusPanelTestAccess::load_gcode_for_viewing(*panel_, kPrintA);
    drain();

    CHECK(transfers_.held_count() == held_before + 1);
}

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: a tree rebuilt for a layout change adopts the parsed preview",
                 "[print_status][preview_fetch][runtime-rotation][slow]") {
    report_print(kPrintA);
    start_fetch(kPrintA);
    land(kPrintA);
    REQUIRE(helix::ui::gcode_viewer_has_content(viewer_));

    PrintStatusPanelTestAccess::tear_down_preview_for_rebuild(*panel_);
    lv_obj_t* rebuilt = helix::ui::gcode_viewer_create(test_screen());
    REQUIRE(rebuilt != nullptr);
    lv_obj_set_size(rebuilt, 240, 240);
    lv_obj_update_layout(rebuilt);
    PrintStatusPanelTestAccess::set_gcode_viewer(*panel_, rebuilt);

    const size_t held_before = transfers_.held_count();
    PrintStatusPanelTestAccess::load_gcode_for_viewing(*panel_, kPrintA);
    drain();

    // No second download: the new viewer holds the file the old one parsed.
    CHECK(transfers_.held_count() == held_before);
    CHECK(helix::ui::gcode_viewer_has_content(rebuilt));
    CHECK(gcode_displayed_file() == kPrintA);

    PrintStatusPanelTestAccess::set_gcode_viewer(*panel_, viewer_);
    helix::ui::gcode_viewer_clear(rebuilt);
    lv_obj_delete(rebuilt);
    helix::ui::gcode_viewer_discard_handoff();
}

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: a rebuild leaves another file's parked handoff in place",
                 "[print_status][preview_fetch][runtime-rotation][slow]") {
    report_print(kPrintA);
    start_fetch(kPrintA);
    land(kPrintA);
    REQUIRE(helix::ui::gcode_viewer_has_content(viewer_));

    // The detail view parked another file while its start awaits confirmation.
    const std::string other = "other_print.gcode";
    const std::string other_path = (cache_.dir / "other_print.gcode").string();
    { std::ofstream(other_path) << "G1 X1\n"; }
    REQUIRE(helix::ui::gcode_viewer_park_file_handoff(other, other_path));
    REQUIRE(helix::ui::gcode_viewer_has_handoff_for(other));

    PrintStatusPanelTestAccess::tear_down_preview_for_rebuild(*panel_);

    CHECK(helix::ui::gcode_viewer_has_handoff_for(other));
    CHECK_FALSE(helix::ui::gcode_viewer_has_handoff_for(kPrintA));
    helix::ui::gcode_viewer_discard_handoff();
}
