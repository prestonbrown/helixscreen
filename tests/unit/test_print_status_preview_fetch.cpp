// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_gcode_viewer.h"
#include "ui_panel_print_status.h"

#include "../test_helpers/print_status_preview_fixture.h"
#include "config.h"
#include "gcode_preview_cache.h"
#include "gcode_render_mode_policy.h"
#include "print_status_preview_decision.h"

#include <fstream>

#include "../catch_amalgamated.hpp"

using print_status_preview_test::PrintStatusPreviewFixture;

// What the print-status G-code fetch does with the disk cache, a
//        closed panel and a failing metadata lookup.
//
// Every download is held by the transfer mock until the test releases it, so a
// test decides when a transfer lands relative to a close, a reopen or a second
// fetch.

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
                 "Print status: a download that outlives its tree shows nothing",
                 "[print_status][preview_fetch][slow]") {
    report_print(kPrintA);
    start_fetch(kPrintA);
    const bool new_tree = GENERATE(false, true);
    CAPTURE(new_tree);

    PrintStatusPanelTestAccess::ui_destroyed(*panel_);
    if (new_tree) {
        PrintStatusPanelTestAccess::set_gcode_viewer(*panel_, viewer_);
    }
    land_dropped(kPrintA);

    CHECK(gcode_displayed_file().empty());
    CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer_));
}

TEST_CASE_METHOD(PrintStatusPreviewFixture,
                 "Print status: only this printer's right-sized cached copy is reused",
                 "[print_status][preview_fetch][slow]") {
    report_print(kPrintA);
    ScopedMoonrakerHost first("printer-one.local");
    start_fetch(kPrintA);
    land(kPrintA);
    const auto copy = cached_copy(cache_.dir);
    REQUIRE_FALSE(copy.empty());
    const auto load = [&] {
        PrintStatusPanelTestAccess::load_gcode_for_viewing(*panel_, kPrintA);
        drain();
    };

    load();
    CHECK(transfers_.held_count() == 0);

    // A copy the server's file cannot match is downloaded again.
    { std::ofstream(copy, std::ios::binary | std::ios::trunc) << "partial"; }
    load();
    REQUIRE(transfers_.held_count() == 1);
    REQUIRE(transfers_.release(kPrintA));
    drain();

    // So is a same-named file on another printer.
    ScopedMoonrakerHost second("printer-two.local");
    load();
    CHECK(transfers_.held_count() == 1);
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

// Tests for the pure preview-reconciliation decision function.
//
// These tests call the REAL helix::ui::decide_preview_action() (not a shadow
// copy), so they also pin the self-healing re-entry
// behavior: the decision reads ACTUAL widget state (thumbnail has source, gcode
// has geometry) rather than intent bools that can lie after destroy-on-close /
// memory reclaim.
//
// Navigating away from Print Status mid-print and back must not leave the
// preview blank when dedup guards say "showing X" but the recreated/cleared
// widget shows nothing. decide_preview_action() makes a blank widget always
// reload because it compares against widget reality.
//
// The thumbnail and the gcode viewer track which file they hold SEPARATELY:
// the thumbnail subject observer can advance the thumbnail's marker (even while
// the panel is hidden) long before the deferred gcode load runs. The gcode
// mismatch must be computed against the gcode viewer's own marker, never the
// thumbnail's, or a stale render from the previous print is left on screen.

// The viewer_enabled flag comes from the command line > HELIX_GCODE_MODE > persisted
// setting ladder, never from a bare reading of the persisted setting.
TEST_CASE("Preview decision: a command-line render mode outranks Thumbnail Only",
          "[print_status][preview][render_mode]") {
    using helix::gcode_viewer::decide_preview_mode;
    using helix::gcode_viewer::kRenderModeThumbnailOnly;

    CHECK(decide_preview_mode(/*cmdline=*/2, /*env_set=*/false, kRenderModeThumbnailOnly)
              .uses_viewer());
    CHECK_FALSE(decide_preview_mode(/*cmdline=*/-1, /*env_set=*/false, kRenderModeThumbnailOnly)
                    .uses_viewer());
}
