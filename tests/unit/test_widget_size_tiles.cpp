// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_tiles.cpp
 * @brief Centred-icon tiles resolve their icon face, value font, label
 *        visibility and direction from the per-instance subjects their sizing
 *        helper publishes.
 */

#include "ui_ams_mini_status.h"
#include "ui_humidity_drop.h"
#include "ui_tile_rung.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/bypass_engaged_seed.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/scoped_widget_labels.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "helix/ui/shared_font_style.h"
#include "lvgl.h"
#include "panel_widget.h"
#include "panel_widget_registry.h"
#include "settings_manager.h"
#include "src/ui/panel_widgets/fan_widget.h"
#include "src/ui/panel_widgets/led_widget.h"
#include "src/ui/panel_widgets/tile_layout.h"
#include "src/ui/panel_widgets/tile_sizing.h"
#include "system_settings_manager.h"
#include "theme_manager.h"

#include <memory>

#include "../catch_amalgamated.hpp"

namespace {

/// Every widget whose home tile is a centred icon sized by a TileSizing.
const std::vector<std::string> kCentredIconTiles = {"shutdown",
                                                    "lock",
                                                    "firmware_restart",
                                                    "led_controls",
                                                    "macros",
                                                    "motion",
                                                    "gcode_console",
                                                    "led",
                                                    "network",
                                                    "bypass",
                                                    "notifications",
                                                    "power_device",
                                                    "favorite_macro",
                                                    "humidity",
                                                    "width_sensor",
                                                    "fan",
                                                    "thermistor",
                                                    "filament",
                                                    "temperature",
                                                    "bed_temperature",
                                                    "chamber_temperature"};

} // namespace

TEST_CASE("every widget can draw in a generous box", "[widget_size][tile][1559]") {
    // A fits_at that refused a whole-screen box would make its widget
    // unplaceable, and the clamp would walk to the registry maximum and stop.
    LVGLUITestFixture fixture;
    helix::init_widget_registrations();

    int constructed = 0;
    for (const auto& def : get_all_widget_defs()) {
        if (!def.factory) {
            continue;
        }
        INFO("widget " << def.id);
        auto instance = def.factory(def.id);
        REQUIRE(instance != nullptr);
        CHECK(instance->fits_at(480, 480));
        ++constructed;
    }
    CHECK(constructed > 10);
}

TEST_CASE("two real fan tiles at different sizes draw different glyphs",
          "[widget_size][tile][1559]") {
    // The end-to-end shape: a widget owns a TileSizing, the manager hands its
    // subject names to lv_xml_create, and the component's bind_style_if_eq
    // rungs resolve them. If any link in that chain is broken the two icons
    // come back identical, which is also what a subject registered too late
    // would produce.
    LVGLUITestFixture fixture;
    init_widget_registrations();

    const auto* def = find_widget_def("fan");
    REQUIRE(def != nullptr);
    REQUIRE(def->factory != nullptr);

    auto wide = def->factory("fan:0");
    auto narrow = def->factory("fan:1");
    REQUIRE(wide != nullptr);
    REQUIRE(narrow != nullptr);

    // The names must differ, or both tiles bind one subject and agree by
    // accident rather than by construction.
    REQUIRE(wide->xml_attrs() != nullptr);
    REQUIRE(narrow->xml_attrs() != nullptr);
    REQUIRE(std::string(wide->xml_attrs()[1]) != std::string(narrow->xml_attrs()[1]));

    lv_obj_t* wide_obj = static_cast<lv_obj_t*>(
        lv_xml_create(fixture.test_screen(), "panel_widget_fan", wide->xml_attrs()));
    lv_obj_t* narrow_obj = static_cast<lv_obj_t*>(
        lv_xml_create(fixture.test_screen(), "panel_widget_fan", narrow->xml_attrs()));
    REQUIRE(wide_obj != nullptr);
    REQUIRE(narrow_obj != nullptr);

    wide->notify_size_changed(8, 8, 420, 420);
    narrow->notify_size_changed(1, 1, 52, 52);

    lv_obj_t* wide_icon = lv_obj_find_by_name(wide_obj, "fan_widget_icon");
    lv_obj_t* narrow_icon = lv_obj_find_by_name(narrow_obj, "fan_widget_icon");
    REQUIRE(wide_icon != nullptr);
    REQUIRE(narrow_icon != nullptr);

    const lv_font_t* wide_face = lv_obj_get_style_text_font(wide_icon, LV_PART_MAIN);
    const lv_font_t* narrow_face = lv_obj_get_style_text_font(narrow_icon, LV_PART_MAIN);
    INFO("wide=" << static_cast<const void*>(wide_face)
                 << " narrow=" << static_cast<const void*>(narrow_face));
    CHECK(wide_face != narrow_face);

    // Each tile names its own fan.
    static_cast<FanWidget&>(*wide).select_fan("fan_a");
    static_cast<FanWidget&>(*narrow).select_fan("fan_b");
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(wide_obj, "fan_name"))) == "fan_a");
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(narrow_obj, "fan_name"))) == "fan_b");

    wide->detach();
    narrow->detach();
}

TEST_CASE("half a cell at the small tiers depends on whether the tile shows a reading",
          "[widget_size][tile][1559]") {
    LVGLUITestFixture fixture;
    helix::TileSizing icon_only("led:half");
    icon_only.set_content({"", "", "Light", false});
    helix::TileSizing reading("thermistor:half");
    reading.set_content({"110.0°C", "110.0°C", "Sensor", true});

    SECTION("tiny: a 40px track holds a lone glyph but not a reading") {
        helix::test::ScopedBreakpoint bp(UiBreakpoint::Tiny);
        const CellMetrics m{40.0f, 36.0f, 2, 10, 8};
        icon_only.set_cell_metrics(m);
        reading.set_cell_metrics(m);
        CHECK(icon_only.fits(40, 76));
        CHECK_FALSE(reading.fits(40, 76));
    }

    SECTION("micro: a lone glyph takes half a cell, a reading floors at a whole one") {
        helix::test::ScopedBreakpoint bp(UiBreakpoint::Micro);
        const CellMetrics m{34.0f, 30.0f, 2, 12, 8};
        icon_only.set_cell_metrics(m);
        reading.set_cell_metrics(m);
        CHECK(icon_only.fits(34, 30));
        CHECK_FALSE(reading.fits(34, 64));
        CHECK_FALSE(reading.fits(70, 30));
        CHECK(reading.fits(70, 64));
    }
}

namespace {

/// Every descendant drawing in an MDI icon face, in tree order.
///
/// All of them, not just the first: a state-swapped tile keeps one icon per
/// state and only one is visible, so a set where a single icon was missed
/// resizes until the state changes and then stops. The full-page face
/// (full_page_frame's body) is not on the tile's rung ladder, so it is skipped.
void collect_icon_fonts(lv_obj_t* root, std::vector<const lv_font_t*>& out) {
    const char* name = root ? lv_obj_get_name(root) : nullptr;
    if (!root || (name && lv_streq(name, "full_page_body"))) {
        return;
    }
    const uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* child = lv_obj_get_child(root, i);
        const lv_font_t* f = lv_obj_get_style_text_font(child, LV_PART_MAIN);
        const bool glyph =
            lv_obj_check_type(child, &lv_label_class) || helix::ui::is_humidity_drop(child);
        if (glyph && helix::ui::is_icon_font(f)) {
            out.push_back(f);
        }
        collect_icon_fonts(child, out);
    }
}

} // namespace

TEST_CASE("every centred-icon tile RENDERS a different glyph at two sizes",
          "[widget_size][tile][1559]") {
    // The subject changing proves measurement ran; it does not prove the XML
    // binds it. This asserts the resolved FONT on the tile's own tree, which is
    // what a dropped binding, a missed icon in a swapped set, or a subject name
    // that never reached the component all fail.
    LVGLUITestFixture fixture;
    helix::init_widget_registrations();

    std::vector<std::string> unscaled;
    for (const auto& id : kCentredIconTiles) {
        const auto* def = find_widget_def(id);
        INFO("tile " << id);
        REQUIRE(def != nullptr);
        REQUIRE(def->factory != nullptr);
        auto instance = def->factory(id);
        REQUIRE(instance != nullptr);

        lv_obj_t* root = static_cast<lv_obj_t*>(lv_xml_create(
            fixture.test_screen(), instance->get_component_name().c_str(), instance->xml_attrs()));
        if (!root) {
            unscaled.push_back(id + " (component would not build)");
            continue;
        }

        std::vector<const lv_font_t*> small;
        std::vector<const lv_font_t*> large;
        instance->notify_size_changed(1, 1, 48, 48);
        collect_icon_fonts(root, small);
        instance->notify_size_changed(8, 8, 420, 420);
        collect_icon_fonts(root, large);

        if (small.empty() || small.size() != large.size()) {
            unscaled.push_back(id + " (no icon glyph found)");
        } else {
            for (size_t i = 0; i < small.size(); ++i) {
                if (small[i] == large[i]) {
                    unscaled.push_back(id + " (icon " + std::to_string(i) + " of " +
                                       std::to_string(small.size()) + " kept one face)");
                }
            }
        }
        lv_obj_delete(root);
    }

    std::string joined;
    for (const auto& u : unscaled) {
        joined += "\n  " + u;
    }
    INFO("these tiles do not RENDER a different glyph between 48px and 420px:" << joined);
    CHECK(unscaled.empty());
}

TEST_CASE("a badged tile scales its disc with its glyph", "[widget_size][tile][badge]") {
    // A glyph that grows inside a disc that does not spills out of it, so the
    // disc must move with the rung and TileSizing must measure its edge.
    LVGLUITestFixture fixture;
    helix::init_widget_registrations();
    for (const char* id : {"power_device", "favorite_macro"}) {
        INFO("tile " << id);
        const auto* def = find_widget_def(id);
        REQUIRE(def != nullptr);
        auto instance = def->factory(id);
        REQUIRE(instance != nullptr);
        lv_obj_t* root = static_cast<lv_obj_t*>(lv_xml_create(
            fixture.test_screen(), instance->get_component_name().c_str(), instance->xml_attrs()));
        REQUIRE(root != nullptr);
        lv_obj_t* disc = lv_obj_find_by_name(
            root, std::string(id) == "power_device" ? "power_badge" : "fav_macro_badge");
        REQUIRE(disc != nullptr);

        instance->notify_size_changed(2, 2, 60, 60);
        lv_obj_update_layout(root);
        const int small = lv_obj_get_width(disc);
        instance->notify_size_changed(8, 8, 420, 420);
        lv_obj_update_layout(root);
        const int large = lv_obj_get_width(disc);
        INFO("disc " << small << "px at 60x60, " << large << "px at 420x420");
        CHECK(large > small);
        CHECK(lv_obj_get_height(disc) == large);
        lv_obj_delete(root);
    }
}

TEST_CASE("a hidden label costs a tile no glyph, and toggling it re-measures",
          "[widget_size][tile][labels]") {
    // The label is drawn only while show_widget_labels is on, so a tile that
    // reserved room for it with the setting off would draw a smaller glyph
    // than its box holds, and one that measured without it would spill once
    // the setting came back on.
    LVGLUITestFixture fixture;
    helix::SettingsManager::instance().init_subjects();
    lv_subject_t* shown = helix::SettingsManager::instance().subject_show_widget_labels();
    const int original = lv_subject_get_int(shown);
    auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };
    auto rung = [] {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "labeltest_tile_icon"));
    };

    helix::TileSizing sizing("labeltest", helix::TileSizing::Content{"", "", "Motion", false});

    // Find a height where the label costs a rung. Its existence is the claim;
    // the exact height is this tier's arithmetic.
    int costly_h = -1;
    int off_rung = -1;
    int on_rung = -1;
    for (int h = 30; h <= 200 && costly_h < 0; h += 2) {
        lv_subject_set_int(shown, 0);
        drain();
        sizing.measure_and_publish(200, h);
        const int off = rung();
        lv_subject_set_int(shown, 1);
        drain();
        sizing.measure_and_publish(200, h);
        const int on = rung();
        if (off > on) {
            costly_h = h;
            off_rung = off;
            on_rung = on;
        }
    }
    INFO("no height between 30 and 200px where the label costs the glyph a rung");
    REQUIRE(costly_h > 0);

    // Measured once, then only the setting moves: the tile re-measures itself.
    lv_subject_set_int(shown, 0);
    drain();
    sizing.measure_and_publish(200, costly_h);
    CHECK(rung() == off_rung);
    lv_subject_set_int(shown, 1);
    drain();
    CHECK(rung() == on_rung);
    lv_subject_set_int(shown, 0);
    drain();
    CHECK(rung() == off_rung);

    lv_subject_set_int(shown, original);
    drain();
}

namespace {

/// Point #tile_icon_xxl_size at @p px for one scope, restoring it after.
class ScopedXxlSize {
  public:
    explicit ScopedXxlSize(int px) {
        const char* v = lv_xml_get_const_silent(nullptr, "tile_icon_xxl_size");
        REQUIRE(v != nullptr);
        saved_ = v;
        lv_xml_set_const(nullptr, "tile_icon_xxl_size", std::to_string(px).c_str());
    }
    ~ScopedXxlSize() {
        lv_xml_set_const(nullptr, "tile_icon_xxl_size", saved_.c_str());
    }

  private:
    std::string saved_;
};

} // namespace

// A build whose largest linked face is below the tier's xxl size draws that face scaled up,
// never past the platform's cap. A scaled glyph re-renders its whole layer on every animation
// frame, so a glyph that pulses draws the largest real face at 1x.
TEST_CASE("the xxl rung scales the largest linked face, except for an animated glyph",
          "[widget_size][tile][xxl]") {
    using helix::ui::tile_drawn_rung;
    using helix::ui::tile_xxl_scale;
    const int xxl = helix::kTileRungs - 1;
    struct Scale {
        int target, face, cap, want;
    };
    const Scale scales[] = {
        {128, 128, 2 * LV_SCALE_NONE, LV_SCALE_NONE},
        {160, 128, 2 * LV_SCALE_NONE, 160 * LV_SCALE_NONE / 128},
        {400, 128, 2 * LV_SCALE_NONE, 2 * LV_SCALE_NONE},
        {160, 128, LV_SCALE_NONE, LV_SCALE_NONE}, // the ESP32 image
        {128, 64, LV_SCALE_NONE, LV_SCALE_NONE},
    };
    for (const Scale& row : scales) {
        CAPTURE(row.target, row.face, row.cap);
        CHECK(tile_xxl_scale(row.target, row.face, row.cap) == row.want);
    }
    // An xxl glyph no larger than the xl face draws at the xl rung.
    CHECK(tile_drawn_rung(xxl, 64, 64) == xxl - 1);
    CHECK(tile_drawn_rung(xxl, 64, 48) == xxl - 1);
    CHECK(tile_drawn_rung(xxl, 64, 96) == xxl);
    CHECK(tile_drawn_rung(xxl, 64, 128) == xxl);
    for (int r = 0; r < xxl; ++r) {
        CHECK(tile_drawn_rung(r, 64, 64) == r);
    }

    LVGLUITestFixture fixture;
    const lv_font_t* largest = lv_xml_get_font_silent(nullptr, "mdi_icons_128");
    REQUIRE(largest != nullptr);
    ScopedXxlSize size(160);
    const auto still = helix::ui::tile_rung_face(helix::ui::TileLadder::Icon, 5);
    CHECK(still.font == largest);
    CHECK(still.scale == 160 * LV_SCALE_NONE / 128);
    const auto animated =
        helix::ui::tile_rung_face(helix::ui::TileLadder::Icon, 5, helix::ui::kTileAnimatedMaxScale);
    CHECK(animated.scale == LV_SCALE_NONE);
    CHECK(animated.font == still.font);

    // The binding draws it: the transform carries the scale, and the layout box the parent
    // spaces is the scaled size.
    helix::Subject rung;
    rung.init_int(0);
    lv_obj_t* icon = lv_label_create(fixture.test_screen());
    lv_label_set_text(icon, "\xF3\xB0\x90\xA5");
    helix::ui::bind_tile_rung(icon, &rung, helix::ui::TileLadder::Icon);
    lv_obj_update_layout(fixture.test_screen());
    CHECK(lv_obj_get_style_transform_scale_x(icon, LV_PART_MAIN) == LV_SCALE_NONE);
    lv_subject_set_int(&rung, 5);
    lv_obj_update_layout(fixture.test_screen());
    CHECK(lv_obj_get_style_transform_scale_x(icon, LV_PART_MAIN) == 160 * LV_SCALE_NONE / 128);
    CHECK(lv_obj_get_height(icon) >= lv_font_get_line_height(largest) * 160 / 128 - 1);
    lv_obj_delete(icon);

    // The heater tile measures and draws the animated way.
    helix::init_widget_registrations();
    const auto* def = find_widget_def("bed_temperature");
    REQUIRE(def != nullptr);
    auto instance = def->factory("bed_temperature");
    REQUIRE(instance != nullptr);
    lv_obj_t* root = static_cast<lv_obj_t*>(lv_xml_create(
        fixture.test_screen(), instance->get_component_name().c_str(), instance->xml_attrs()));
    REQUIRE(root != nullptr);
    lv_obj_t* glyph = lv_obj_find_by_name(root, "bed_icon_glyph");
    REQUIRE(glyph != nullptr);
    instance->notify_size_changed(8, 8, 420, 420);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "bed_temperature_tile_icon")) == 5);
    CHECK(lv_obj_get_style_transform_scale_x(glyph, LV_PART_MAIN) == LV_SCALE_NONE);
    lv_obj_delete(root);
}

TEST_CASE("an unconfigured power tile reserves no state line", "[widget_size][tile][badge]") {
    // With no device there is no ON/OFF/LOCKED to draw, so the line is hidden
    // and not measured: the badge and name centre instead of sitting above an
    // empty gap, and the badge may take the room.
    LVGLUITestFixture fixture;
    helix::init_widget_registrations();
    const auto* def = find_widget_def("power_device");
    REQUIRE(def != nullptr);
    auto instance = def->factory("power_device:7");
    REQUIRE(instance != nullptr);
    instance->set_config(nlohmann::json::object());
    lv_obj_t* root = static_cast<lv_obj_t*>(lv_xml_create(
        fixture.test_screen(), instance->get_component_name().c_str(), instance->xml_attrs()));
    REQUIRE(root != nullptr);
    lv_obj_t* status = lv_obj_find_by_name(root, "power_device_status");
    REQUIRE(status != nullptr);
    lv_subject_t* rung = lv_xml_get_subject(nullptr, "power_device:7_tile_icon");
    REQUIRE(rung != nullptr);

    instance->notify_size_changed(2, 2, 110, 90);
    CHECK(lv_obj_is_hidden(status));
    const int unconfigured = lv_subject_get_int(rung);

    instance->set_config(nlohmann::json{{"device", "printer_psu"}});
    CHECK_FALSE(lv_obj_is_hidden(status));
    const int configured = lv_subject_get_int(rung);
    INFO("rung " << unconfigured << " unconfigured, " << configured << " with a state line");
    CHECK(unconfigured > configured);
    lv_obj_delete(root);
}

TEST_CASE("the alerts badge scales with the bell and hangs from its shoulder",
          "[widget_size][tile][badge]") {
    // A fixed badge floats off a large bell and swamps a small one.
    LVGLUITestFixture fixture;
    helix::init_widget_registrations();
    const auto* def = find_widget_def("notifications");
    REQUIRE(def != nullptr);
    auto instance = def->factory("notifications");
    REQUIRE(instance != nullptr);
    lv_obj_t* root = static_cast<lv_obj_t*>(lv_xml_create(
        fixture.test_screen(), instance->get_component_name().c_str(), instance->xml_attrs()));
    REQUIRE(root != nullptr);
    lv_obj_t* badge = lv_obj_find_by_name(root, "notification_badge");
    lv_obj_t* bell = lv_obj_find_by_name(root, "status_notification_icon");
    REQUIRE(badge != nullptr);
    REQUIRE(bell != nullptr);
    auto check_at = [&](int px) {
        lv_obj_set_size(root, px, px);
        instance->notify_size_changed(2, 2, px, px);
        lv_obj_update_layout(root);
        // Hung from the glyph box's top-right corner, not the tile's.
        lv_area_t b, g;
        lv_obj_get_coords(badge, &b);
        lv_obj_get_coords(bell, &g);
        CHECK(b.x2 <= g.x2 + 1);
        CHECK(b.y1 >= g.y1 - 1);
        CHECK(b.x1 > g.x1);
        return lv_obj_get_width(badge);
    };
    const int small = check_at(60);
    const int large = check_at(420);
    INFO("badge " << small << "px at 60, " << large << "px at 420");
    CHECK(large > small);
    lv_obj_delete(root);
}

TEST_CASE("a bypass tile re-decides its box as bypass engages, and its spool row fits",
          "[widget_size][tile][1805]") {
    LVGLUITestFixture fixture;
    helix::init_widget_registrations();
    helix::test::BypassEngagedSeed seed;
    // The row is drawn only under a drawn caption.
    helix::test::ScopedWidgetLabelsShown labels;
    lv_subject_t* engaged = helix::AmsState::instance().get_bypass_active_subject();
    lv_subject_set_int(engaged, 0);

    const auto* def = find_widget_def("bypass");
    REQUIRE(def != nullptr);
    RegistryWidgetHarness h(fixture.test_screen(), *def);
    REQUIRE(h.created());
    lv_obj_t* row = h.child("bypass_active_row");
    REQUIRE(row != nullptr);
    auto verdict = [&] {
        return "rung " +
               std::to_string(lv_subject_get_int(lv_xml_get_subject(nullptr, "bypass_tile_icon"))) +
               " label " +
               std::to_string(
                   lv_subject_get_int(lv_xml_get_subject(nullptr, "bypass_tile_label"))) +
               " row " + (lv_obj_is_hidden(row) ? "hidden" : "drawn");
    };

    int differing = 0;
    int row_drawn = 0;
    for (int edge = 40; edge <= 240; edge += 2) {
        INFO("bypass at " << edge << "px");
        lv_subject_set_int(engaged, 0);
        h.resize(1, 1, edge, edge);
        const std::string off = verdict();

        // Engaged with no resize: the tile decides as a fresh resize engaged would.
        lv_subject_set_int(engaged, 1);
        lv_obj_update_layout(h.root());
        const std::string flipped_on = verdict();
        h.resize(1, 1, edge, edge);
        const std::string on = verdict();
        CHECK(flipped_on == on);
        differing += on != off ? 1 : 0;
        row_drawn += lv_obj_is_hidden(row) ? 0 : 1;
        require_no_overflow(h.root(), {}, "bypass at " + std::to_string(edge) + "px");

        // Disengaged again with no resize: back to the disengaged verdict.
        lv_subject_set_int(engaged, 0);
        lv_obj_update_layout(h.root());
        CHECK(verdict() == off);
    }
    // The row is drawn somewhere, and some box decides differently with it, so the fit and
    // the flips are both measured.
    CHECK(row_drawn > 0);
    CHECK(differing > 0);
}

// The notifications tile's count badge follows the rung its bell glyph draws at

TEST_CASE("an ams tile's caption never squeezes the spool view below its least height",
          "[widget_size][tile][ams_caption][icon_min_h]") {
    LVGLUITestFixture fixture;
    helix::init_widget_registrations();
    helix::test::ScopedWidgetLabelsShown labels;
    auto owned = std::make_unique<AmsBackendMock>(4);
    AmsBackendMock* backend = owned.get();
    backend->set_operation_delay(0);
    REQUIRE(backend->start());
    AmsState::instance().set_backend(std::move(owned));
    AmsState::instance().sync_from_backend();
    struct BackendGone {
        AmsBackendMock* backend;
        ~BackendGone() {
            backend->wait_for_operation_thread();
            AmsState::instance().set_backend(nullptr);
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
    } gone{backend};

    const auto* ams_def = find_widget_def("ams");
    REQUIRE(ams_def != nullptr);
    RegistryWidgetHarness ams(fixture.test_screen(), *ams_def);
    REQUIRE(ams.created());
    lv_obj_t* spool_view = lv_obj_find_by_name(ams.root(), "ams_mini_status_widget");
    REQUIRE(spool_view != nullptr);
    lv_subject_t* label = lv_xml_get_subject(nullptr, "ams_tile_label");
    lv_subject_t* min_h = lv_xml_get_subject(nullptr, "ams_tile_icon_min_h");
    REQUIRE(label != nullptr);
    REQUIRE(min_h != nullptr);

    int yielded = 0;
    // A wide tile draws the spool view; the height sweeps through boxes where
    // the caption would leave it too little.
    constexpr int kWidth = 360;
    for (int edge = 60; edge <= 200; edge += 5) {
        CAPTURE(edge);
        ams.resize(2, 1, kWidth, edge);
        // The grid tells the spool view its width, as it does on the home panel.
        ui_ams_mini_status_set_width(spool_view, kWidth);
        for (int i = 0; i < 3; ++i) {
            helix::ui::UpdateQueue::instance().drain_until_empty();
            lv_obj_update_layout(fixture.test_screen());
        }
        const int need = lv_subject_get_int(min_h);
        const bool captioned = lv_subject_get_int(label) == static_cast<int>(TileLabelRung::Label);
        CAPTURE(need, captioned);
        if (need <= 0 || need > lv_obj_get_content_height(ams.root()))
            continue;
        if (captioned) {
            CHECK(lv_obj_get_height(spool_view) >= need);
        } else {
            ++yielded;
        }
    }
    CHECK(yielded > 0);
}
