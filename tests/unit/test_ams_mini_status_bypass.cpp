// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @brief The mini-status strip draws the bypass past a divider, by the AMS panel's rule
 *
 * The bypass is on the strip exactly when bypass_node_visible_for() puts it on the
 * AMS panel's path, it follows the always-show setting on a virtual bypass, it takes
 * the loaded-lane outline while engaged, and on a stacked multi-unit strip it stands
 * beside every row rather than in one unit's.
 */

#include "ui_ams_mini_status.h"
#include "ui_bypass_spool_widget.h"
#include "ui_row_text.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/afc_wire.h"
#include "../test_helpers/invalidation_count.h"
#include "../test_helpers/mock_bypass.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_mini_test_helpers.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "lvgl/src/widgets/label/lv_label_private.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "settings_manager.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::AmsBackendMock;
using helix::AmsState;

namespace {

/// Holds the always-show setting at @p value for the test, restoring it after.
struct AlwaysShowSetting {
    bool saved;
    explicit AlwaysShowSetting(bool value) {
        auto& settings = helix::SettingsManager::instance();
        settings.init_subjects();
        saved = settings.get_ams_always_show_bypass_spool();
        settings.set_ams_always_show_bypass_spool(value);
    }
    ~AlwaysShowSetting() {
        helix::SettingsManager::instance().set_ams_always_show_bypass_spool(saved);
    }
};

AmsBackendMock* install_mock(std::unique_ptr<AmsBackendMock> mock) {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    REQUIRE(mock->start().success());
    auto* raw = mock.get();
    ams.set_backend(std::move(mock));
    ams.sync_from_backend();
    return raw;
}

using AfcWire = helix::test::WiredBackend<helix::AmsBackendAfc>;

/// The --test printer's Box Turtle on the production AFC backend, whose bypass is virtual.
AfcWire* install_afc() {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto afc = std::make_unique<AfcWire>();
    auto* raw = afc.get();
    ams.set_backend(std::move(afc));
    helix::test::bring_up_afc(*raw, helix::test::afc_boxturtle());
    ams.sync_from_backend();
    return raw;
}

void teardown_ams() {
    auto& ams = AmsState::instance();
    if (ams.get_external_spool_info().has_value()) {
        ams.clear_external_spool_info();
        for (int i = 0; i < 3; ++i)
            helix::ui::UpdateQueue::instance().drain();
    }
    ams.set_moonraker_api(nullptr);
    ams.clear_backends();
    ams.deinit_subjects();
}

void settle() {
    for (int i = 0; i < 3; ++i)
        helix::ui::UpdateQueue::instance().drain();
}

/// A strip in a box @p width px wide, so layout measures what a grid cell gives it.
lv_obj_t* make_strip(lv_obj_t* screen, int width, int height = 100) {
    lv_obj_t* box = lv_obj_create(screen);
    lv_obj_set_size(box, width, height);
    lv_obj_set_style_pad_all(box, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 0, LV_PART_MAIN);
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(box, height);
    REQUIRE(w != nullptr);
    ui_ams_mini_status_set_width(w, width);
    // Measure against the laid-out cell, as a host's first repaint does.
    lv_obj_update_layout(screen);
    ui_ams_mini_status_refresh(w);
    settle();
    lv_obj_update_layout(screen);
    return w;
}

/// A PLA spool put on the bypass through a mock Moonraker, as assigning one
/// from the AMS panel does. teardown_ams() clears it and detaches the mock.
struct BypassSpool {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    BypassSpool() : api(client, get_printer_state()) {
        AmsState::instance().set_moonraker_api(&api);
        helix::SlotInfo spool;
        spool.color_rgb = 0x2080FF;
        spool.material = "PLA";
        AmsState::instance().set_external_spool_info(spool);
        settle();
        REQUIRE(AmsState::instance().get_external_spool_info().has_value());
    }
};

/// Engage the bypass: empty the toolhead, then switch over.
void engage_bypass(AmsBackendMock* raw) {
    REQUIRE(helix::test::unload_for_bypass(*raw));
    REQUIRE(raw->enable_bypass().success());
    AmsState::instance().sync_from_backend();
    settle();
}

/// AFC reports its bypass engaged: no lane in the toolhead, the bypass selected.
void engage_bypass(AfcWire* afc) {
    afc->fire_status(
        {{"AFC", {{"bypass_state", true}, {"current_load", nullptr}}},
         {"AFC_extruder extruder", {{"lane_loaded", nullptr}}},
         {"AFC_stepper lane1",
          {{"tool_loaded", false}, {"status", "Loaded"}, {"filament_status", "Ready"}}}});
    AmsState::instance().sync_from_backend();
    settle();
}

bool shown(lv_obj_t* obj) {
    return obj != nullptr && !lv_obj_is_hidden(obj);
}

lv_obj_t* bypass_column(lv_obj_t* w) {
    return UITest::find_by_name(w, "ams_bypass_column");
}

lv_obj_t* bar_bg(lv_obj_t* bar) {
    REQUIRE(bar != nullptr);
    lv_obj_t* bg = lv_obj_find_by_name(bar, "bar_bg");
    REQUIRE(bg != nullptr);
    return bg;
}

lv_obj_t* lane_bar(lv_obj_t* w, int lane) {
    lv_obj_t* bar = ams_mini_test::lane_bar_for_slot(w, lane);
    REQUIRE(bar != nullptr);
    return bar;
}

/// The lane bar family's loaded outline is 2px.
bool wears_loaded_outline(lv_obj_t* bar) {
    return lv_obj_get_style_border_width(bar_bg(bar), LV_PART_MAIN) == 2;
}

} // namespace

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "ams_mini bypass: an unused bypass with no spool stays off the strip in both views",
    "[ams][mini_status][mini-bypass]") {
    AlwaysShowSetting setting(true);
    install_mock(std::make_unique<AmsBackendMock>(4));
    REQUIRE(helix::ui::bypass_node_visible_for(AmsState::instance().get_backend()));
    REQUIRE_FALSE(AmsState::instance().get_external_spool_info().has_value());

    lv_obj_t* bars = make_strip(test_screen(), 130);
    REQUIRE(shown(lane_bar(bars, 0)));
    CHECK_FALSE(shown(bypass_column(bars)));
    lv_obj_t* spools = make_strip(test_screen(), 400);
    CHECK_FALSE(shown(UITest::find_by_name(spools, "bypass_cell")));

    // A spool on it gives the strip something to say.
    BypassSpool bypass_spool;
    lv_obj_update_layout(test_screen());
    CHECK(shown(bypass_column(bars)));
    CHECK(shown(UITest::find_by_name(spools, "bypass_cell")));

    // Taking the spool off leaves it unused again.
    AmsState::instance().clear_external_spool_info();
    settle();
    lv_obj_update_layout(test_screen());
    REQUIRE_FALSE(AmsState::instance().get_external_spool_info().has_value());
    CHECK_FALSE(shown(bypass_column(bars)));
    CHECK_FALSE(shown(UITest::find_by_name(spools, "bypass_cell")));

    lv_obj_delete(lv_obj_get_parent(bars));
    lv_obj_delete(lv_obj_get_parent(spools));
    teardown_ams();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_mini bypass: a virtual bypass with a spool follows the always-show setting",
                 "[ams][mini_status][mini-bypass]") {
    AlwaysShowSetting setting(false);
    install_afc();
    BypassSpool bypass_spool;

    lv_obj_t* w = make_strip(test_screen(), 130);
    REQUIRE_FALSE(shown(bypass_column(w)));

    helix::SettingsManager::instance().set_ams_always_show_bypass_spool(true);
    settle();
    CHECK(shown(bypass_column(w)));

    helix::SettingsManager::instance().set_ams_always_show_bypass_spool(false);
    settle();
    CHECK_FALSE(shown(bypass_column(w)));

    lv_obj_delete(lv_obj_get_parent(w));
    teardown_ams();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_mini bypass: engaged bypass takes the loaded outline from the lanes",
                 "[ams][mini_status][mini-bypass]") {
    AlwaysShowSetting setting(false);
    auto* raw = install_afc();

    lv_obj_t* w = make_strip(test_screen(), 130);
    REQUIRE_FALSE(shown(bypass_column(w)));

    engage_bypass(raw);

    // Engaged, a virtual bypass is on the strip whatever the setting says.
    lv_obj_t* col = bypass_column(w);
    REQUIRE(shown(col));
    CHECK(wears_loaded_outline(lv_obj_find_by_name(col, "bypass_bar")));
    for (int lane = 0; lane < 4; ++lane)
        CHECK_FALSE(wears_loaded_outline(lane_bar(w, lane)));

    lv_obj_delete(lv_obj_get_parent(w));
    teardown_ams();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_mini bypass: an engaged bypass with no spool reads External",
                 "[ams][mini_status][mini-bypass]") {
    AlwaysShowSetting setting(false);
    auto* raw = install_mock(std::make_unique<AmsBackendMock>(4));
    REQUIRE_FALSE(AmsState::instance().get_external_spool_info().has_value());

    lv_obj_t* w = make_strip(test_screen(), 400);
    engage_bypass(raw);
    lv_obj_t* material = UITest::find_by_name(w, "bypass_material");
    REQUIRE(material != nullptr);
    CHECK(std::string(lv_label_get_text(material)) == "External");

    lv_obj_delete(lv_obj_get_parent(w));
    teardown_ams();
}

using helix::test::invalidations_during;

TEST_CASE_METHOD(LVGLTestFixture,
                 "set_row_label_text: a dotted label given its own text repaints nothing",
                 "[ui_row_text][idle_repaint]") {
    lv_obj_t* row = lv_obj_create(test_screen());
    lv_obj_set_size(row, 200, 40);
    lv_obj_t* label = lv_label_create(row);
    lv_obj_set_name(label, "name");
    lv_obj_set_width(label, 40);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
    lv_label_set_max_lines(label, 1);
    const char* full = "Polymaker PolyTerra PLA Charcoal Black";
    helix::ui::set_row_label_text(row, "name", full);
    lv_refr_now(nullptr);
    REQUIRE(std::string(lv_label_get_text(label)) != full); // LVGL dotted it in place

    CHECK(invalidations_during(row, [&] { helix::ui::set_row_label_text(row, "name", full); }) ==
          0);
    // Same visible start, different name: still set.
    const char* other = "Polymaker PolyTerra PLA Cotton White";
    CHECK(invalidations_during(row, [&] { helix::ui::set_row_label_text(row, "name", other); }) >
          0);
    CHECK(helix::ui::label_text_is(label, other));
    CHECK_FALSE(helix::ui::label_text_is(label, full));

    // A translated label equal to the text is still set, dropping its tag.
    lv_label_set_translation_tag(label, "PETG");
    const std::string shown = lv_label_get_text(label);
    helix::ui::set_row_label_text(row, "name", shown.c_str());
    CHECK(reinterpret_cast<lv_label_t*>(label)->translation_tag == nullptr);
}
