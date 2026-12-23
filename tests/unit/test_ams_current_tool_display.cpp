// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_current_tool.h"
#include "ui_swatch.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_statistics_view.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/data_root_resolver.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <filesystem>
#include <lvgl.h>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
void drain() {
    ui::UpdateQueue::instance().drain();
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_current_tool: the swatch paints the loaded slot's colours and finish",
                 "[ams][swatch][ams_current_tool]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);

    auto mock = std::make_unique<AmsBackendMock>(4);
    auto* mock_ptr = mock.get();
    mock_ptr->set_operation_delay(10);
    ams.set_backend(std::move(mock));
    mock_ptr->start();

    SlotInfo multi = mock_ptr->get_slot_info(1);
    multi.color_rgb = 0xFF0000;
    multi.multi_color_hexes = "#FF0000,#00FF00,#0000FF";
    multi.material = "PLA";
    multi.product_name = "Silk Tricolor";
    multi.translucent = true;
    REQUIRE(test::apply_edit(*mock_ptr, 1, multi).success());
    SlotInfo plain = mock_ptr->get_slot_info(2);
    plain.color_rgb = 0x2266AA;
    plain.multi_color_hexes.clear();
    plain.material = "PETG";
    plain.product_name.clear();
    plain.color_name.clear();
    plain.spool_name.clear();
    plain.translucent = false;
    REQUIRE(test::apply_edit(*mock_ptr, 2, plain).success());

    lv_obj_t* tool =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_current_tool", nullptr));
    REQUIRE(tool != nullptr);
    ui_ams_current_tool_setup(tool);
    lv_obj_t* swatch = lv_obj_find_by_name(tool, "color_swatch");
    REQUIRE(swatch != nullptr);
    lv_obj_t* disc = lv_obj_find_by_name(swatch, "color_swatch_disc");
    REQUIRE(disc != nullptr);

    mock_ptr->load_filament(1);
    mock_ptr->wait_for_operation_thread();
    REQUIRE(mock_ptr->get_current_slot() == 1);
    ams.sync_from_backend();
    drain();

    REQUIRE(lv_subject_get_int(ams.get_current_color_subject()) == 0xFF0000);
    CHECK(std::string(lv_subject_get_string(ams.get_current_colors_subject())) ==
          multi.multi_color_hexes);
    CHECK(ui::has_swatch_paint(disc));
    CHECK(ui::swatch_paint_colors(disc).size() == 3);
    CHECK(ui::swatch_paint_finish(disc) == ui::SwatchFinish::Silk);
    CHECK(ui::swatch_paint_translucent(disc));

    // A plain spool loaded after it paints its one colour, with no finish.
    mock_ptr->unload_filament(1);
    mock_ptr->wait_for_operation_thread();
    mock_ptr->load_filament(2);
    mock_ptr->wait_for_operation_thread();
    REQUIRE(mock_ptr->get_current_slot() == 2);
    ams.sync_from_backend();
    drain();

    const auto colors = ui::swatch_paint_colors(disc);
    REQUIRE(colors.size() == 1);
    CHECK((lv_color_to_u32(colors[0]) & 0xFFFFFF) == 0x2266AAu);
    CHECK(ui::swatch_paint_finish(disc) == ui::SwatchFinish::Plain);
    CHECK_FALSE(ui::swatch_paint_translucent(disc));

    lv_obj_delete(tool);
    mock_ptr->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_current_tool: a translucency change alone repaints the swatch",
                 "[ams][swatch][ams_current_tool][translucent]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    lv_obj_t* tool =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_current_tool", nullptr));
    REQUIRE(tool != nullptr);
    ui_ams_current_tool_setup(tool);
    lv_obj_t* disc = lv_obj_find_by_name(tool, "color_swatch_disc");
    REQUIRE(disc != nullptr);
    lv_subject_set_int(ams.get_current_color_subject(), 0xE8E8FF);
    drain();
    REQUIRE_FALSE(ui::swatch_paint_translucent(disc));

    // The color stays; only the flag moves.
    lv_subject_set_int(ams.get_current_translucent_subject(), 1);
    drain();
    CHECK(ui::swatch_paint_translucent(disc));
    lv_subject_set_int(ams.get_current_translucent_subject(), 0);
    drain();
    CHECK_FALSE(ui::swatch_paint_translucent(disc));
}

namespace {

// LVGL has no pack-unregister API, so selecting a language nothing has loaded
// makes every subsequent lookup miss again — the same restore idiom
// test_translation_loader.cpp uses.
class ScopedLanguage {
  public:
    ScopedLanguage() = default;
    ~ScopedLanguage() {
        lv_translation_set_language(helix::ui::kIdentityLocale);
    }
    ScopedLanguage(const ScopedLanguage&) = delete;
    ScopedLanguage& operator=(const ScopedLanguage&) = delete;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "ams_action_detail holds the longest translated composition whole",
                 "[ams][ams_state][i18n]") {
    ScopedLanguage restore_lang;

    get_printer_state().init_subjects(false);
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    // Read the actual worst composition off the shipped translation packs
    // rather than pinning one locale by hand: which pack is longest shifts as
    // translations are edited, so a hardcoded copy stops proving anything the
    // moment it drifts from the catalog. CFS's load-failure verdict
    // (AmsBackendCfs::phase_verdict_message) is the longest known producer.
    const std::string cfs_verdict_key =
        "The filament did not reach the nozzle. The CFS reported no error, but "
        "the toolhead sensor still sees no filament. Check that the spool is "
        "seated and the path is clear, then try again.";
    std::string worst_detail;
    for (const auto& entry :
         std::filesystem::directory_iterator(helix::asset_path("ui_xml/translations"))) {
        const std::string stem = entry.path().stem().string();
        if (entry.path().extension() != ".xml" || stem == "translations") {
            continue; // translations.xml is the merged catalog, not a per-locale pack
        }
        helix::ui::ensure_translation_loaded(stem);
        lv_translation_set_language(stem.c_str());
        const std::string detail(lv_tr(cfs_verdict_key.c_str()));
        if (detail.size() > worst_detail.size()) {
            worst_detail = detail;
        }
    }

    REQUIRE(worst_detail.size() > 128); // otherwise this test cannot distinguish old from new

    // A toolchange narration an earlier test left latched outranks the
    // operation detail in recompute_action_detail(), so clear it first
    // (the same reset idiom test_afc_fixture_contract.cpp uses).
    ams.set_narration_phase(-1, "");
    ams.set_action_detail(worst_detail);

    const std::string round_tripped(lv_subject_get_string(ams.get_ams_action_detail_subject()));
    CHECK(round_tripped == worst_detail);

    // last_operation_detail_ persists in the singleton; clear it so later
    // tests derive the detail from their own state.
    ams.set_action_detail("");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "ams_action_detail truncates an overrunning composition on a codepoint boundary",
                 "[ams][ams_state][i18n]") {
    get_printer_state().init_subjects(false);
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    ams.set_narration_phase(-1, "");

    // A raw firmware message (AFC's message.message) is passed through with no
    // length bound at all, so a composition can still overrun the buffer no
    // matter how generously it is sized for the translated producers. Build
    // one out of a repeated 3-byte CJK codepoint so a byte-oriented cut always
    // has a chance to land mid-character.
    const std::string glyph = "\xE6\xB1\x9A"; // U+6C61, 3 bytes
    std::string oversized;
    for (int i = 0; i < 300; ++i) {
        oversized += glyph;
    }
    ams.set_action_detail(oversized);

    const std::string stored(lv_subject_get_string(ams.get_ams_action_detail_subject()));
    REQUIRE(stored.size() < oversized.size()); // otherwise this input doesn't overrun the buffer
    // Every glyph is 3 identical bytes, so a byte count that isn't a multiple
    // of 3 is the signature of a cut landing inside one of them.
    CHECK(stored.size() % glyph.size() == 0);

    ams.set_action_detail("");
}

TEST_CASE_METHOD(LVGLTestFixture, "clog meter texts hold the longest Russian strings whole",
                 "[ams][ams_state][i18n]") {
    ScopedLanguage restore_lang;

    get_printer_state().init_subjects(false);
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    helix::ui::ensure_translation_loaded("ru");
    lv_translation_set_language("ru");

    AmsSystemInfo info{};
    SECTION("mode text") {
        info.encoder_info.enabled = true;
        info.encoder_info.detection_mode = 1; // manual: "Clog Manual"
        AmsStateTestAccess::sync_clog_meter(ams, info);
        const std::string mode(lv_subject_get_string(ams.get_clog_meter_mode_text_subject()));
        REQUIRE(mode.size() >= 24); // a 24-byte buffer would cut it mid-codepoint
        CHECK(mode == "Засор: вручную");
    }
    SECTION("endpoint label") {
        info.flowguard_info.enabled = true; // flowguard fills both endpoint labels
        AmsStateTestAccess::sync_clog_meter(ams, info);
        const std::string left(lv_subject_get_string(ams.get_clog_meter_label_left_subject()));
        REQUIRE(left.size() > 16); // past a 16-byte buffer
        CHECK(left == "СПУТЫВАНИЕ");
    }

    // The clog meter subjects are the singleton's, read by later tests.
    AmsStateTestAccess::sync_clog_meter(ams, AmsSystemInfo{});
}

using helix::AmsStatistics;
using helix::MaintenanceCounter;
using helix::SwapPhase;

TEST_CASE("Statistics screens show only the figures a system keeps", "[statistics]") {
    AmsStatistics s;
    s.available = true;
    s.total_swaps = 412;
    s.total_pauses = 6;
    CHECK(helix::statistics_summary_lines(s).size() == 2);

    s.load_errors = 3;
    s.swaps_since_incident = 37;
    const auto lines = helix::statistics_summary_lines(s);
    REQUIRE(lines.size() == 4);
    CHECK(lines.back().value == "37");

    s.swaps_since_incident_record = 154;
    CHECK(helix::statistics_summary_lines(s).back().value.find("154") != std::string::npos);

    s.average_swap_seconds[static_cast<size_t>(SwapPhase::Load)] = 19.0;
    s.average_swap_seconds[static_cast<size_t>(SwapPhase::Total)] = 66.0;
    const auto times = helix::swap_time_lines(s);
    REQUIRE(times.size() == 2);
    CHECK(times.back().value == "66.0 s");
}

TEST_CASE("A counter reads against its limit", "[statistics]") {
    MaintenanceCounter blade;
    blade.count = 4001;
    blade.limit = 4000;
    CHECK(helix::counter_value_text(blade) == "4001 / 4000");
    MaintenanceCounter restarts;
    restarts.count = 9;
    CHECK(helix::counter_value_text(restarts) == "9");

    CHECK(helix::counters_over_text(0).empty());
    CHECK(helix::counters_over_text(2).find('2') != std::string::npos);
}

TEST_CASE("A lane's health names only what was measured", "[statistics]") {
    helix::LaneHealth unmeasured;
    unmeasured.lane = 3;
    const std::string none = helix::lane_health_text(unmeasured);
    CHECK_FALSE(none.empty());

    helix::LaneHealth slipping;
    slipping.quality = 0.912;
    slipping.load_slip_pct = 8.8;
    slipping.load_failures = 2;
    const std::string text = helix::lane_health_text(slipping);
    CHECK(text.find("8.8%") != std::string::npos);
    CHECK(text.find('2') != std::string::npos);
    CHECK(text != none);

    // A system that counts loads and measures nothing else (AFC) shows the count;
    // a lane never loaded reads as unmeasured.
    helix::LaneHealth counted;
    counted.loads = 210;
    CHECK(helix::lane_health_text(counted).find("210") != std::string::npos);
    helix::LaneHealth never_loaded;
    never_loaded.loads = 0;
    CHECK(helix::lane_health_text(never_loaded) == none);
}
