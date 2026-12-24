// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_manage_row_controls.cpp
 * @brief The Filament panel's tool chooser and Manage button, and the head
 * count alone decides which one shows.
 *
 * A printer with several heads gets a row of heads in the Operations card,
 * the panel's only tool chooser; lanes a hub feeds into one head are a filament
 * system, not a tool choice, so a single-head printer gets no chooser at all
 * and keeps Manage, which opens the AMS panel (#1350).
 */

#include "ui_ams_mini_status.h"
#include "ui_filament_motion_glyph.h"
#include "ui_overlay_temp_graph.h"
#include "ui_panel_filament.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/scoped_int_subject.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "helix/ui/text_metrics.h"
#include "printer_discovery.h"
#include "target_tool.h"
#include "theme_manager.h"
#include "tool_heads_model.h"
#include "tool_state.h"

#include <algorithm>
#include <cstdlib>
#include <lvgl.h>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using TA = helix::ui::FilamentPanelTestAccess;

namespace {

/// Builds the real FilamentPanel over the real filament_panel.xml so the
/// visibility assertions read the same widgets production shows.
struct ManageRowHarness {
    LVGLUITestFixture& fx;
    std::unique_ptr<FilamentPanel> panel;
    lv_obj_t* root = nullptr;

    /// @param extruder_heaters Klipper extruder objects the printer reports.
    ///        Two or more with no [tool N] object is a plain multi-extruder
    ///        machine, which ToolState turns into one tool per heater.
    /// @param ams_type Value of the ams_type subject; 0 means no backend.
    ManageRowHarness(LVGLUITestFixture& f, const std::vector<std::string>& extruder_heaters,
                     AmsType ams_type)
        : fx(f) {
        ToolState::instance().init_subjects(true);
        AmsState::instance().init_subjects(true);
        AmsState::instance().clear_backends();

        nlohmann::json objects = nlohmann::json::array();
        for (const auto& h : extruder_heaters) {
            objects.push_back(h);
        }
        objects.push_back("heater_bed");
        objects.push_back("fan");
        objects.push_back("gcode_move");

        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        ToolState::instance().init_tools(hw);
        // A changer's first status frame: T0 is on the carriage.
        ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});

        lv_subject_set_int(AmsState::instance().get_ams_type_subject(), static_cast<int>(ams_type));

        panel = std::make_unique<FilamentPanel>(fx.state(), fx.api());
        panel->init_subjects();

        root = static_cast<lv_obj_t*>(lv_xml_create(fx.test_screen(), "filament_panel", nullptr));
        REQUIRE(root != nullptr);
        panel->setup(root, fx.test_screen());
        fx.process_lvgl(30);
    }

    ~ManageRowHarness() {
        panel.reset();
        AmsState::instance().clear_backends();
        // The tools, mount report and ams_type set above are process-wide.
        AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
    }

    [[nodiscard]] bool hidden(const char* name) const {
        lv_obj_t* obj = lv_obj_find_by_name(root, name);
        REQUIRE(obj != nullptr);
        return lv_obj_is_hidden(obj);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament card: one tool and no AMS shows the external spool and its text",
                 "[filament][ui][tool][external_spool]") {
    AmsState::instance().clear_external_spool_info();
    ManageRowHarness h(*this, {"extruder"}, AmsType::NONE);

    CHECK(h.hidden("ams_manage_row"));
    CHECK(h.hidden("spool_card_header_row"));
    REQUIRE_FALSE(h.hidden("external_spool_row"));
    // No spool: the translated placeholders stand in for the spool's lines.
    CHECK_FALSE(h.hidden("external_spool_none_label"));
    CHECK(h.hidden("external_spool_material_label"));

    SlotInfo spool;
    spool.brand = "Prusament";
    spool.material = "PETG";
    spool.color_name = "Galaxy Black";
    spool.color_rgb = 0x202020;
    spool.spoolman_id = 129;
    spool.remaining_weight_g = 640;
    spool.total_weight_g = 1000;
    // The record lives in the mock Moonraker's database; the write's answer
    // queues the read that notifies the panel.
    MockPrinter printer;
    AmsState::instance().set_moonraker_api(&printer.api);
    AmsState::instance().set_external_spool_info(spool);
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    h.fx.process_lvgl(30);

    CHECK(h.hidden("external_spool_none_label"));
    REQUIRE_FALSE(h.hidden("external_spool_material_label"));
    lv_obj_t* material = lv_obj_find_by_name(h.root, "external_spool_material_label");
    lv_obj_t* detail = lv_obj_find_by_name(h.root, "external_spool_color_label");
    CHECK(std::string(lv_label_get_text(material)) == "Prusament PETG #129");
    CHECK(std::string(lv_label_get_text(detail)) == "Galaxy Black · 640 g · 64%");
    AmsState::instance().clear_external_spool_info();
    helix::ui::UpdateQueue::instance().drain();
    AmsState::instance().set_moonraker_api(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Portrait small screen turns the graph card into a spacer with a strip button",
                 "[filament][ui][portrait]") {
    // 320x480 is portrait: the refresh re-derives the breakpoint tokens from
    // the display, and the subject picks the XML branch (the fixture's
    // LayoutManager stays on its landscape default, so refresh_orientation
    // alone would not flip it).
    lv_display_t* disp = lv_display_get_default();
    ScopedResolution res(disp, 320, 480);
    theme_manager_refresh_layout_constants(disp);
    helix::test::ScopedIntSubject portrait("ui_is_portrait", 1);
    // The fixture registers fewer custom widgets than the app; the strip's
    // AMS mini status needs its registration or the element silently
    // creates nothing.
    ui_ams_mini_status_init();
    ManageRowHarness h(*this, {"extruder"}, AmsType::AFC);
    // The fixture's screen was created at the default geometry; size the
    // panel itself so the column's real remainder drives the fit decision.
    // 400 mirrors what a 320x480 device leaves the panel after its chrome —
    // at the full 480 the column has room and the graph legitimately shows.
    lv_obj_set_size(h.root, 320, 400);
    lv_obj_update_layout(h.root);

    lv_obj_t* card = lv_obj_find_by_name(h.root, "temp_graph_card");
    lv_obj_t* container = lv_obj_find_by_name(h.root, "temp_graph_container");
    lv_obj_t* btn = lv_obj_find_by_name(h.root, "btn_temp_graph");
    REQUIRE(card != nullptr);
    REQUIRE(container != nullptr);
    REQUIRE(btn != nullptr);

    // Too little room for the graph: the card stays in the flow as a spacer that holds the
    // strip in place, and the strip button replaces the tappable card.
    lv_subject_t* spacer = lv_xml_get_subject(nullptr, "filament_graph_spacer");
    REQUIRE(spacer != nullptr);
    CHECK(lv_subject_get_int(spacer) == 1);
    CHECK(lv_obj_is_hidden(container));
    CHECK_FALSE(lv_obj_is_hidden(card));
    CHECK_FALSE(lv_obj_is_clickable(card));
    CHECK_FALSE(lv_obj_is_hidden(btn));

    // The button opens the same overlay the graph card opens. The XML
    // callback routes through the global panel singleton (like every static
    // callback in this file), and the harness panel is a local instance — so
    // observe the call at the overlay: open() resyncs its mode subject to
    // GraphOnly, and nothing else in this test touches it.
    // The overlay is a process-wide singleton: dropping it at the end withdraws
    // the temp_graph_mode subject this case makes it publish.
    struct DropGlobalOverlay {
        ~DropGlobalOverlay() {
            helix::detail::lazy_global_slot<TempGraphOverlay>().reset();
            helix::ui::UpdateQueue::instance().drain();
        }
    } drop_overlay;
    get_global_temp_graph_overlay().ensure_subjects();
    lv_subject_t* mode = lv_xml_get_subject(nullptr, "temp_graph_mode");
    REQUIRE(mode != nullptr);
    lv_subject_set_int(mode, 3);
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    h.fx.process_lvgl(30);
    CHECK(lv_subject_get_int(mode) == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Orientation flip rewires the panel's widget pointers into the rebuilt tree",
                 "[filament][ui][portrait]") {
    // Landscape first. The subject is global and a prior case may have left
    // it at 1, so set it before the tree is built.
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    lv_subject_set_int(portrait, 0);
    ui_ams_mini_status_init();
    ManageRowHarness h(*this, {"extruder"}, AmsType::AFC);

    lv_obj_t* landscape_card = TA::temp_graph_card(*h.panel);
    REQUIRE(landscape_card != nullptr);
    REQUIRE(lv_obj_find_by_name(h.root, "portrait_column") == nullptr);

    // Flip to portrait: the <if> rebuilds synchronously inside set_int and the
    // immediate observer re-runs bind_widgets() before set_int returns — the
    // condemned branch is already detached here, so anything the panel queues
    // next dereferences live widgets. Asserting BEFORE the pump is what pins
    // the immediate dispatch; a deferred rebind would still be holding the
    // detached landscape pointers at this point.
    lv_subject_set_int(portrait, 1);
    {
        lv_obj_t* card_now = lv_obj_find_by_name(h.root, "temp_graph_card");
        REQUIRE(card_now != nullptr);
        CHECK(TA::temp_graph_card(*h.panel) == card_now);
    }
    // The pump lets the condemned branch's async deletion finish.
    h.fx.process_lvgl(30);

    lv_obj_t* column = lv_obj_find_by_name(h.root, "portrait_column");
    REQUIRE(column != nullptr);
    lv_obj_t* card = lv_obj_find_by_name(h.root, "temp_graph_card");
    lv_obj_t* btn = lv_obj_find_by_name(h.root, "btn_temp_graph");
    REQUIRE(card != nullptr);
    REQUIRE(btn != nullptr);
    // The members must point into the NEW tree — not just be non-null, or a
    // rebind that never ran would still pass on the condemned branch's
    // addresses while the panel draws from freed widgets.
    CHECK(TA::temp_graph_card(*h.panel) == card);
    CHECK(TA::btn_temp_graph(*h.panel) == btn);
    CHECK(TA::temp_graph_card(*h.panel) != landscape_card);

    // Flip back: same rewiring into the rebuilt landscape tree, and the
    // spacer subject is 0 again — a portrait spacer state must not survive
    // into a fresh tree.
    lv_subject_set_int(portrait, 0);
    h.fx.process_lvgl(30);

    lv_obj_t* card2 = lv_obj_find_by_name(h.root, "temp_graph_card");
    lv_obj_t* btn2 = lv_obj_find_by_name(h.root, "btn_temp_graph");
    REQUIRE(card2 != nullptr);
    REQUIRE(btn2 != nullptr);
    CHECK(TA::temp_graph_card(*h.panel) == card2);
    CHECK(TA::btn_temp_graph(*h.panel) == btn2);
    CHECK(lv_obj_is_hidden(btn2)); // the strip button is portrait only
    lv_subject_t* spacer = lv_xml_get_subject(nullptr, "filament_graph_spacer");
    REQUIRE(spacer != nullptr);
    CHECK(lv_subject_get_int(spacer) == 0);
    REQUIRE(lv_obj_find_by_name(h.root, "portrait_column") == nullptr);
}

namespace {

/// Every descendant of @p root whose name is in @p names, hidden or not.
void collect_named(lv_obj_t* root, const std::vector<std::string>& names,
                   std::vector<lv_obj_t*>& out) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); ++i) {
        lv_obj_t* child = lv_obj_get_child(root, static_cast<int32_t>(i));
        const char* name = lv_obj_get_name(child);
        if (name && std::find(names.begin(), names.end(), name) != names.end()) {
            out.push_back(child);
        }
        collect_named(child, names, out);
    }
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel nozzle heat controls dim while heat is blocked",
                 "[filament][ui][indx][heat]") {
    const int portrait_mode = GENERATE(0, 1);
    CAPTURE(portrait_mode);
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    lv_subject_set_int(portrait, portrait_mode);
    ui_ams_mini_status_init();
    ManageRowHarness h(*this, {"extruder"}, AmsType::NONE);
    lv_subject_t* blocked = AmsState::instance().get_nozzle_heat_blocked_subject();

    const std::vector<std::string> names = {"preset_pla", "preset_petg", "preset_abs", "preset_tpu",
                                            "preset_spool"};
    std::vector<lv_obj_t*> controls;
    collect_named(h.root, names, controls);
    // Five presets, whichever layout this orientation built, and the nozzle row's reading.
    REQUIRE(controls.size() >= names.size());
    lv_obj_t* nozzle_row = lv_obj_find_by_name(h.root, "btn_nozzle_temp");
    REQUIRE(nozzle_row != nullptr);
    lv_obj_t* reading = lv_obj_find_by_name(nozzle_row, "heater_row_reading");
    REQUIRE(reading != nullptr);
    controls.push_back(reading);

    lv_subject_set_int(blocked, 1);
    h.fx.process_lvgl(30);
    for (lv_obj_t* obj : controls) {
        CAPTURE(lv_obj_get_name(obj));
        CHECK(lv_obj_get_style_opa(obj, LV_PART_MAIN) < LV_OPA_COVER);
    }
    lv_subject_set_int(blocked, 0);
    h.fx.process_lvgl(30);
    for (lv_obj_t* obj : controls) {
        CAPTURE(lv_obj_get_name(obj));
        CHECK(lv_obj_get_style_opa(obj, LV_PART_MAIN) == LV_OPA_COVER);
    }
    lv_subject_set_int(portrait, 0);
}
