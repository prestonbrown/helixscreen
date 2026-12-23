// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The AMS panel as laid out: lanes, their labels and numbers, a drawn unit, the
// environment pill, the filament path and the bypass spool.

#include "ui_ams_detail.h"
#include "ui_ams_lane_spool.h"
#include "ui_ams_slot.h"
#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"
#include "ui_panel_ams.h"
#include "ui_unit_art.h"

#include "../test_fixtures.h"
#include "../test_helpers/ams_panel_test_access.h"
#include "../test_helpers/ams_tray_panel_harness.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/lvgl_assert_count.h"
#include "../test_helpers/scoped_geometry.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_mock.h"
#include "ams_shared_spool_lanes.h"
#include "ams_state.h"
#include "ams_tray_projection.h"
#include "config.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix/ui/text_metrics.h"
#include "panel_widget_size.h"
#include "settings_manager.h"
#include "src/ui/filament/ui_ams_detail_env_pill.h"
#include "src/ui/filament/ui_ams_detail_labels.h"
#include "src/ui/filament/ui_ams_detail_tray.h"
#include "src/ui/filament/ui_ams_slot_internal.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"
#include "src/ui/filament/unit_art_internal.h"
#include "test_helpers/backend_harness.h"
#include "theme_manager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
namespace tray = helix::ui::tray;

namespace {

class AmsTrayPanelFixture : public helix::test::AmsTrayPanelHarness {
  public:
    // Each case lays its unit out from nothing: the label rows another case kept are not its.
    AmsTrayPanelFixture() {
        helix::ui::ams_tray::s_tray.label_rows = {};
    }
    /// A tool changer has no housing, and flat spools stand in none, so build()
    /// finds no tray for either.
    static constexpr int kAllLanesEmpty = -2;
    void build(const char* env_mode, int gates = 4, bool tool_changer = false, bool ace = false,
               bool openams = false, bool buffer = false, int empty_lane = -1) {
        helix::Config::get_instance()->set<std::string>("/ams/spool_style", flat_ ? "flat" : "3d");
        if (tool_changer) {
            auto tc = std::make_unique<helix::test::ToolChangerHelper>(gates);
            tc->feed_status("ready", 0);
            AmsState::instance().set_backend(std::move(tc));
        } else {
            build_mock(env_mode, gates, ace, openams, buffer, empty_lane);
        }
        build_panel(tool_changer);
    }

    /// A mock hub unit with @p gates lanes, installed on AmsState.
    void build_mock(const char* env_mode, int gates, bool ace, bool openams, bool buffer,
                    int empty_lane) {
        auto mock = std::make_unique<AmsBackendMock>(gates);
        mock->set_unit_model("", helix::PathTopology::HUB);
        mock->set_environment_mode(env_mode);
        // These cases cover the generic box, which a unit with its own drawing does not use.
        mock->rename_unit(0, unit_name_);
        if (ace)
            mock->set_ace_identity();
        if (openams)
            mock->set_openams_identity();
        REQUIRE(mock->start().success());
        if (buffer)
            mock->set_unit_buffer_health(0, BufferHealth{});
        // A bare bay: no filament and nothing known about a spool; kAllLanesEmpty bares them all.
        for (int i = 0; i < gates; ++i) {
            if (empty_lane == i || empty_lane == kAllLanesEmpty)
                mock->force_slot_cleared(i);
        }
        AmsState::instance().set_backend(std::move(mock));
    }

    /// Fill (@p material) or empty (nullptr) lane @p lane as the backend reports it, with no
    /// unit refresh: only the backend's update reaches the panel.
    void set_lane_live(int lane, const char* material) {
        auto* backend = static_cast<AmsBackendMock*>(AmsState::instance().get_backend());
        REQUIRE(backend != nullptr);
        SlotInfo info = backend->get_slot_info(lane);
        const SlotStatus status = material ? SlotStatus::AVAILABLE : SlotStatus::EMPTY;
        info.status = status;
        info.material = material ? material : "";
        if (material)
            info.color_rgb = 0x2E7D32;
        REQUIRE(helix::test::apply_edit(*backend, lane, info).success());
        backend->force_slot_status(lane, status);
        AmsState::instance().sync_from_backend();
        process_lvgl(50);
        lv_obj_update_layout(test_screen());
    }

    /// The material labels standing over the drawn unit, in lane order, shown or not.
    std::vector<lv_obj_t*> over_lane_labels() {
        lv_obj_t* layer = lv_obj_find_by_name(panel_obj_, "labels_layer");
        std::vector<lv_obj_t*> labels;
        for (uint32_t k = 0; layer && k < lv_obj_get_child_count(layer); ++k) {
            lv_obj_t* c = lv_obj_get_child(layer, (int32_t)k);
            const char* name = lv_obj_get_name(c);
            if (name && std::strcmp(name, "material_label") == 0)
                labels.push_back(c);
        }
        return labels;
    }

    /// Screens, and the panel area each gives the AMS panel, from roomy to the smallest.
    static constexpr int kHostSizes = 4;
    static constexpr int32_t kHostSize[kHostSizes][4] = {
        {320, 480, 320, 410}, {800, 480, 800, 400}, {1024, 600, 1024, 500}, {480, 272, 480, 220}};

    /// Puts the panel in a borderless area of kHostSize[@p size] on that screen.
    void host_at(int size) {
        const int32_t* s = kHostSize[size];
        host_sized(s[0], s[1], s[2], s[3]);
    }

    /// Puts the panel in a borderless @p host_w x @p host_h area of a @p screen_w x
    /// @p screen_h screen.
    void host_sized(int32_t screen_w, int32_t screen_h, int32_t host_w, int32_t host_h) {
        CAPTURE(screen_w, screen_h, host_h);
        geometry_ = std::make_unique<helix::test::ScopedGeometry>(screen_w, screen_h);
        host_ = lv_obj_create(test_screen());
        lv_obj_set_size(host_, host_w, host_h);
        lv_obj_set_style_pad_all(host_, 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(host_, 0, LV_PART_MAIN);
    }

    /// No two shown lane numbers of the first @p lanes overlap.
    void check_badges_apart(int lanes) {
        lv_obj_update_layout(test_screen());
        std::vector<lv_area_t> badges;
        for (int i = 0; i < lanes; ++i) {
            lv_obj_t* badge = ui_ams_slot_get_status_badge(slot(i));
            if (!badge || lv_obj_is_hidden(badge))
                continue;
            lv_area_t a;
            lv_obj_get_coords(badge, &a);
            lv_obj_get_transformed_area(badge, &a, LV_OBJ_POINT_TRANSFORM_FLAG_RECURSIVE);
            badges.push_back(a);
        }
        REQUIRE(badges.size() >= 2);
        for (size_t i = 0; i < badges.size(); ++i)
            for (size_t j = i + 1; j < badges.size(); ++j) {
                const lv_area_t& a = badges[i];
                const lv_area_t& b = badges[j];
                CAPTURE(i, j, a.x1, a.y1, a.x2, a.y2, b.x1, b.y1, b.x2, b.y2);
                CHECK_FALSE((a.x1 <= b.x2 && a.x2 >= b.x1 && a.y1 <= b.y2 && a.y2 >= b.y1));
            }
    }

    /// Each shown label over the drawn unit stands over its own spool, its dotted tick a
    /// straight vertical line from just under it down to the spool top; labels cycle through
    /// at most three rows (two on a compact screen), no two in one row overlap, each keeps at
    /// least three characters before an ellipsis or is left out, and an empty lane shows none.
    void check_labels_over_lanes(const std::vector<lv_obj_t*>& all) {
        namespace at = helix::ui::ams_tray;
        std::vector<lv_obj_t*> labels;
        for (lv_obj_t* l : all)
            if (!lv_obj_is_hidden(l))
                labels.push_back(l);
        const int n = (int)labels.size();
        REQUIRE(at::s_tray.leader_count == n);
        std::vector<lv_area_t> areas((size_t)n);
        std::vector<int32_t> tops;
        std::vector<bool> readable;
        for (int i = 0; i < n; ++i) {
            CAPTURE(i);
            lv_area_t& la = areas[(size_t)i];
            lv_obj_get_coords(labels[(size_t)i], &la);
            const tray::PointF* tick = at::s_tray.leader[i];
            CAPTURE(la.x1, la.x2, la.y2, tick[0].x, tick[0].y, tick[2].x, tick[2].y);
            CHECK(tick[0].x == Catch::Approx(tick[2].x).margin(0.5));
            CHECK(tick[1].x == Catch::Approx(tick[2].x).margin(0.5));
            CHECK(tick[2].y > tick[0].y);
            // Over its own spool: its tick rises into it.
            CHECK((float)(la.x1 - origin_.x) <= tick[2].x);
            CHECK((float)(la.x2 - origin_.x) >= tick[2].x);
            CHECK(std::fabs((float)(la.y2 - origin_.y) - tick[0].y) <= 3.0f);
            if (std::find(tops.begin(), tops.end(), la.y1) == tops.end())
                tops.push_back(la.y1);
            // Three characters and an ellipsis, at the least.
            const char* text = lv_label_get_text(labels[(size_t)i]);
            const lv_font_t* font = lv_obj_get_style_text_font(labels[(size_t)i], LV_PART_MAIN);
            const int32_t whole = helix::ui::text_width(text, font, 0);
            const std::string head = std::string(text).substr(0, 3) + "...";
            readable.push_back(lv_area_get_width(&la) >=
                               std::min(whole, helix::ui::text_width(head.c_str(), font, 0)) - 1);
        }
        const int rows = (int)tops.size();
        // Three rows are the most, two on a compact screen; every label shown keeps a few
        // characters, and one with no room for them at the most rows is left out.
        const int max_rows = helix::widget_size::current_breakpoint() <= UiBreakpoint::Tiny ? 2 : 3;
        CHECK(rows <= max_rows);
        for (int i = 0; i < n; ++i) {
            CAPTURE(i);
            CHECK(readable[(size_t)i]);
        }
        bool dropped = false;
        for (int i = 0; i < (int)all.size() && i < 16; ++i) {
            lv_obj_t* spool = lv_obj_find_by_name(slot(i), "lane_spool");
            dropped |= spool && !helix::ui::ams_lane_spool_empty(spool) &&
                       lv_obj_is_hidden(all[(size_t)i]);
        }
        CHECK((!dropped || rows == max_rows));
        for (int i = 0; !dropped && i + rows < n; ++i) {
            CAPTURE(i, rows);
            CHECK(areas[(size_t)i].y1 == areas[(size_t)(i + rows)].y1);
            CHECK(areas[(size_t)i].x2 < areas[(size_t)(i + rows)].x1);
        }
        // An empty lane shows no label.
        for (int i = 0; i < (int)all.size() && i < 16; ++i) {
            lv_obj_t* spool = lv_obj_find_by_name(slot(i), "lane_spool");
            if (spool && helix::ui::ams_lane_spool_empty(spool))
                CHECK(lv_obj_is_hidden(all[(size_t)i]));
        }
    }

    float top() const {
        return tray::unit_top_y(box_, lid_h_, lid_ != tray::LidMode::None);
    }

    const char* unit_name_ = "Generic Unit";
};

/// @p slot's spool graphic as laid out.
lv_area_t spool_area(lv_obj_t* slot) {
    lv_area_t a{};
    lv_obj_t* spool = lv_obj_find_by_name(slot, "spool_graphic");
    REQUIRE(spool != nullptr);
    lv_obj_get_coords(spool, &a);
    return a;
}
} // namespace

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS tool changer of 9 tools: staggered lanes, a head each, and every tap reaches "
                 "its tool",
                 "[ams][tray][ui_integration][filament-path][stagger_spools]") {
    namespace fp = helix::ui::fpath;
    const auto size = GENERATE(std::make_pair(480, 272), std::make_pair(800, 480));
    CAPTURE(size.first, size.second);
    helix::test::ScopedGeometry screen(size.first, size.second);
    constexpr int kTools = 9;
    build("off", kTools, /*tool_changer=*/true);
    process_lvgl(30);
    lv_obj_update_layout(test_screen());

    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    const auto* data = fp::get_data(canvas);
    REQUIRE(data != nullptr);
    REQUIRE(data->topology == static_cast<int>(PathTopology::PARALLEL));
    const fp::BaseGeometry g = fp::compute_base_geometry(canvas, data);
    const fp::ParallelRows rows = fp::parallel_rows(*data, g);
    // Odd lanes stand behind, higher than the even ones; every lane a pitch after the last
    // with its head under it, spread where the heads are wider than the pitch.
    const int32_t pitch = g.slot_x[1] - g.slot_x[0];
    REQUIRE(pitch > 0);
    CHECK(spool_area(slot(1)).y1 < spool_area(slot(0)).y1);
    int32_t last_head = INT32_MIN;
    for (int i = 0; i < kTools; ++i) {
        CAPTURE(i);
        const lv_area_t a = spool_area(slot(i));
        CHECK(std::abs(g.slot_x[i] - (a.x1 + a.x2) / 2) <= 2);
        if (i > 0)
            CHECK(std::abs(g.slot_x[i] - g.slot_x[i - 1] - pitch) <= 1);
        const int32_t head = fp::parallel_head_x(*data, g, rows, i);
        CHECK(head > last_head);
        last_head = head;
        if (size.first == 800)
            CHECK(std::abs(head - g.slot_x[i]) <= 1);
    }

    // Every spool takes a tap where it is drawn, and a back lane's tube where it passes the
    // front row reaches its own lane.
    const auto reaches = [&](lv_point_t p, int lane) {
        for (lv_obj_t* o = lv_indev_search_obj(test_screen(), &p); o; o = lv_obj_get_parent(o))
            if (o == slot(lane))
                return true;
        return false;
    };
    const lv_area_t front = spool_area(slot(0));
    for (int i = 0; i < kTools; ++i) {
        CAPTURE(i);
        const lv_area_t a = spool_area(slot(i));
        CHECK(reaches({(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2}, i));
        if (i % 2)
            CHECK(reaches({g.slot_x[i], (front.y1 + front.y2) / 2}, i));
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS tool changer of 20 tools: lanes keep a usable size and scroll, heads with "
                 "them",
                 "[ams][tray][ui_integration][filament-path][slow]") {
    namespace fp = helix::ui::fpath;
    helix::test::ScopedGeometry screen(480, 272);
    constexpr int kTools = 20;
    build("off", kTools, /*tool_changer=*/true);
    process_lvgl(60);
    lv_obj_update_layout(test_screen());
    lv_obj_t* row = lv_obj_get_parent(slot_grid_);
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    auto* data = fp::get_data(canvas);
    REQUIRE(data != nullptr);
    for (int i = 0; i < kTools; ++i) {
        CAPTURE(i);
        const lv_area_t a = spool_area(slot(i));
        CHECK(lv_area_get_width(&a) >= helix::ui::kAmsUsableSpoolPx);
    }
    REQUIRE(lv_obj_get_scroll_right(row) > 0);

    // Scrolling the row repaints the path, and the last lane comes into view, head and all.
    REQUIRE_FALSE(data->layers.overlay_dirty);
    lv_obj_scroll_to_x(row, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(test_screen());
    CHECK(data->layers.overlay_dirty);
    REQUIRE(lv_obj_get_scroll_right(row) == 0);
    lv_area_t last, view;
    lv_obj_get_coords(slot(kTools - 1), &last);
    lv_obj_get_coords(row, &view);
    CHECK((last.x1 >= view.x1 && last.x1 < view.x2));
    const fp::BaseGeometry g = fp::compute_base_geometry(canvas, data);
    const fp::ParallelRows rows = fp::parallel_rows(*data, g);
    CHECK(std::abs(fp::parallel_head_x(*data, g, rows, kTools - 1) - g.slot_x[kTools - 1]) <= 1);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS panel in portrait at 272x480: diagram on top, the sidebar below it",
                 "[ams][tray][ui_integration][portrait]") {
    // The app's panel area: the screen less the bottom navigation bar.
    host_sized(272, 480, 272, 410);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "ui_is_portrait")) == 1);
    build("passive", 8);
    lv_obj_update_layout(test_screen());

    lv_obj_t* content = lv_obj_find_by_name(panel_obj_, "overlay_content");
    lv_obj_t* right = lv_obj_find_by_name(panel_obj_, "right_column");
    lv_obj_t* status = lv_obj_find_by_name(panel_obj_, "status_section");
    REQUIRE((content && right && status));
    // The sidebar is a full-width bottom section under the diagram, and nothing scrolls.
    lv_area_t ca, ra;
    lv_obj_get_coords(content, &ca);
    lv_obj_get_coords(right, &ra);
    CHECK(ra.y1 >= ca.y2);
    CHECK(lv_area_get_width(&ra) == lv_obj_get_width(panel_obj_));
    CHECK(lv_obj_get_scroll_bottom(panel_obj_) <= 0);
    CHECK_FALSE(lv_obj_is_hidden(status));
    CHECK(lv_obj_get_height(status) >= theme_manager_get_spacing("touch_target_min"));
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS panel in portrait: an unload's steps show under the diagram",
                 "[ams][tray][ui_integration][portrait][stepper]") {
    host_sized(480, 800, 480, 730);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "ui_is_portrait")) == 1);
    build("passive", 4);

    lv_obj_t* unload = lv_obj_find_by_name(panel_obj_, "btn_unload");
    REQUIRE(unload != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(unload));
    REQUIRE_FALSE(lv_obj_has_state(unload, LV_STATE_DISABLED));
    lv_obj_send_event(unload, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(50);
    lv_obj_update_layout(test_screen());

    lv_obj_t* right = lv_obj_find_by_name(panel_obj_, "right_column");
    lv_obj_t* stepper = lv_obj_find_by_name(panel_obj_, "progress_stepper_container");
    REQUIRE(right != nullptr);
    REQUIRE(stepper != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(stepper));
    REQUIRE(lv_obj_get_child_count(stepper) > 0);
    // The column stands as tall as the steps it holds, not collapsed to nothing.
    lv_obj_t* bar = lv_obj_get_child(stepper, 0);
    CAPTURE(lv_obj_get_height(right), lv_obj_get_height(stepper), lv_obj_get_height(bar));
    CHECK(lv_obj_get_height(bar) > 0);
    CHECK(lv_obj_get_height(stepper) >= lv_obj_get_height(bar));
    CHECK(lv_obj_get_height(right) >= lv_obj_get_height(stepper));
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS panel: the header chip names an endless-spool backup between lanes past "
                 "sixteen",
                 "[ams][slot_ceiling][endless_spool][endless_chip]") {
    constexpr int kLanes = 20;
    build("off", kLanes);
    AmsBackend* backend = AmsState::instance().get_backend();
    REQUIRE(backend != nullptr);
    REQUIRE(backend->get_endless_spool_capabilities().available());
    AmsState::instance().sync_from_backend();
    process_lvgl(10);
    lv_obj_t* chip = lv_obj_find_by_name(panel_obj_, "endless_chip");
    REQUIRE(chip != nullptr);
    // A working Endless Spool with nothing paired has nothing to say.
    CHECK(lv_obj_is_hidden(chip));

    REQUIRE(backend->set_endless_spool_backup(kLanes - 2, kLanes - 1).success());
    AmsState::instance().sync_from_backend();
    process_lvgl(10);
    CHECK_FALSE(lv_obj_is_hidden(chip));
    lv_obj_t* text = lv_obj_find_by_name(chip, "chip_text");
    REQUIRE(text != nullptr);
    CHECK(std::string(lv_label_get_text(text)) ==
          std::to_string(helix::spool_display_number(*backend, kLanes - 2)) + "\xC2\xBB" +
              std::to_string(helix::spool_display_number(*backend, kLanes - 1)));
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS panel: a long Endless Spool chip leaves the title and the gear their room",
                 "[ams][endless_chip][ui_integration]") {
    const bool small = GENERATE(false, true);
    CAPTURE(small);
    helix::test::ScopedGeometry scoped(small ? 480 : 800, small ? 272 : 480);
    constexpr int kLanes = 20;
    build("off", kLanes);
    AmsBackend* backend = AmsState::instance().get_backend();
    REQUIRE(backend != nullptr);
    for (int lane = 0; lane + 1 < kLanes; ++lane) {
        REQUIRE(backend->set_endless_spool_backup(lane, lane + 1).success());
    }
    AmsState::instance().sync_from_backend();
    process_lvgl(20);
    lv_obj_update_layout(lv_screen_active());

    lv_obj_t* header = lv_obj_find_by_name(panel_obj_, "overlay_header");
    lv_obj_t* chip = lv_obj_find_by_name(panel_obj_, "endless_chip");
    lv_obj_t* gear = lv_obj_find_by_name(panel_obj_, "btn_ams_settings");
    lv_obj_t* title = lv_obj_find_by_name(panel_obj_, "system_name_label");
    REQUIRE(header != nullptr);
    REQUIRE(chip != nullptr);
    REQUIRE(gear != nullptr);
    REQUIRE(title != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(chip));
    lv_area_t h, c, g, t;
    lv_obj_get_coords(header, &h);
    lv_obj_get_coords(chip, &c);
    lv_obj_get_coords(gear, &g);
    lv_obj_get_coords(title, &t);
    // The text is longer than the header: unbounded, the chip alone would fill it.
    lv_obj_t* label = lv_obj_find_by_name(chip, "chip_text");
    const char* text = lv_subject_get_string(AmsState::instance().get_endless_chip_text_subject());
    REQUIRE(helix::ui::text_width(text, lv_obj_get_style_text_font(label, LV_PART_MAIN)) >
            lv_area_get_width(&h));
    CHECK(g.x2 <= h.x2);
    CHECK(c.x2 <= g.x1);
    CHECK(lv_area_get_width(&t) >= lv_area_get_width(&h) / 5);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: a lane that fills, is renamed or empties redraws its label at once",
                 "[ams][tray][ui_integration][over-lane][lane-label-live]") {
    const bool art = GENERATE(false, true);
    CAPTURE(art);
    if (art)
        unit_name_ = "BoxTurtle 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/false, /*openams=*/false,
          /*buffer=*/false, /*empty_lane=*/1);
    for (int lane : {0, 2, 3})
        set_lane_live(lane, "PLA");
    // A full layout around the short names: their labels take one row.
    panel_->refresh_slots();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    namespace at = helix::ui::ams_tray;
    std::vector<lv_obj_t*> labels = over_lane_labels();
    REQUIRE(labels.size() == 4);
    REQUIRE(lv_obj_is_hidden(labels[1]));
    const int ticks = at::s_tray.leader_count;
    auto rows = [&] {
        std::vector<int32_t> tops;
        for (lv_obj_t* l : labels) {
            lv_area_t a;
            lv_obj_get_coords(l, &a);
            if (!lv_obj_is_hidden(l) && std::find(tops.begin(), tops.end(), a.y1) == tops.end())
                tops.push_back(a.y1);
        }
        return tops.size();
    };
    REQUIRE(rows() == 1);

    // Lane 1 fills, with no unit refresh, with a name wider than the room between its
    // neighbours: its label shows, in a second row that stays inside the unit row. A drawn
    // unit that fills its column is laid out again a size smaller for the row, so the labels
    // are read afresh.
    set_lane_live(1, "ABS-GF");
    labels = over_lane_labels();
    REQUIRE(labels.size() == 4);
    CHECK_FALSE(lv_obj_is_hidden(labels[1]));
    CHECK(at::s_tray.leader_count == ticks + 1);
    REQUIRE(rows() == 2);
    lv_area_t c;
    lv_obj_get_coords(container_, &c);
    for (int i = 0; i < 4; ++i) {
        lv_area_t a;
        lv_obj_get_coords(labels[(size_t)i], &a);
        CAPTURE(i, a.y1, c.y1);
        CHECK(a.y1 >= c.y1);
    }
    check_labels_over_lanes(labels);

    // Only the material changes: the lane's label follows.
    set_lane_live(1, "PETG-CF");
    labels = over_lane_labels();
    REQUIRE(labels.size() == 4);
    CHECK(std::string(lv_label_get_text(labels[1])) == "PETG-CF");

    // And empty it again.
    set_lane_live(1, nullptr);
    labels = over_lane_labels();
    REQUIRE(labels.size() == 4);
    CHECK(lv_obj_is_hidden(labels[1]));
    CHECK(at::s_tray.leader_count == ticks);
}

TEST_CASE_METHOD(AmsTrayPanelFixture, "AMS unit art: no two lane numbers overlap at any size",
                 "[ams][tray][ui_integration][unit-art][lane-badges][lane-label-live]") {
    // Box Turtle, ACE, OpenAMS's AMS 2 Pro, and a Box Turtle with every lane empty.
    const int unit = GENERATE(0, 1, 2, 3);
    const int size = GENERATE(range(0, kHostSizes));
    CAPTURE(unit);
    host_at(size);
    unit_name_ = unit == 1 ? "ACE 1" : unit == 2 ? "AMS2" : "BoxTurtle 1";
    // Otherwise one lane is empty: it shows no label.
    build("passive", 4, /*tool_changer=*/false, /*ace=*/unit == 1, /*openams=*/unit == 2,
          /*buffer=*/unit == 2, /*empty_lane=*/unit == 3 ? kAllLanesEmpty : 1);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    if (unit == 3) {
        // With no labels over it the fit must still keep the drawing's top on screen.
        lv_obj_t* column = lv_obj_find_by_name(panel_obj_, "left_column");
        REQUIRE(column != nullptr);
        lv_area_t col, art, drawn;
        lv_obj_get_coords(column, &col);
        lv_obj_get_coords(drawing, &art);
        REQUIRE(helix::ui::unit_art_drawn_area(drawing, drawn));
        CHECK(art.y1 + drawn.y1 >= col.y1 - 2);
        return;
    }
    check_badges_apart(4);
    lv_obj_t* empty = ui_ams_slot_get_material_label(slot(1));
    REQUIRE(empty != nullptr);
    CHECK(lv_obj_is_hidden(empty));
    // Labels, where the drawing shows any, follow the same rules as everywhere.
    std::vector<lv_obj_t*> labels = over_lane_labels();
    check_labels_over_lanes(labels);
    if (unit == 0) {
        // One unit is all numbers or all dots, on one row along the unit's edge.
        int dots = 0;
        int32_t cy[4] = {};
        for (int i = 0; i < 4; ++i) {
            CAPTURE(i);
            lv_obj_t* badge = ui_ams_slot_get_status_badge(slot(i));
            REQUIRE(badge != nullptr);
            lv_obj_t* number = lv_obj_find_by_name(badge, "slot_badge_label");
            REQUIRE(number != nullptr);
            lv_area_t a;
            lv_obj_get_coords(badge, &a);
            const int32_t full_w = lv_area_get_width(&a);
            lv_obj_get_transformed_area(badge, &a, LV_OBJ_POINT_TRANSFORM_FLAG_RECURSIVE);
            cy[i] = (a.y1 + a.y2) / 2;
            if (lv_obj_get_style_opa(number, LV_PART_MAIN) == LV_OPA_TRANSP) {
                ++dots;
                CHECK(lv_area_get_width(&a) <= 10);
            } else {
                CHECK(lv_area_get_width(&a) * 10 >= full_w * 7 - 10);
            }
        }
        CHECK((dots == 0 || dots == 4));
        for (int i = 1; i < 3; ++i) {
            CAPTURE(i, cy[i - 1], cy[i], cy[i + 1]);
            CHECK(std::abs(cy[i + 1] - 2 * cy[i] + cy[i - 1]) <= 2);
        }
    }

    // A lane that empties while shown: its number stands as a full layout of the unit puts it.
    set_lane_live(0, nullptr);
    check_badges_apart(4);
    lv_area_t live[4], rebuilt[4];
    for (int i = 0; i < 4; ++i)
        lv_obj_get_coords(ui_ams_slot_get_status_badge(slot(i)), &live[i]);
    panel_->refresh_slots();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    for (int i = 0; i < 4; ++i) {
        lv_obj_get_coords(ui_ams_slot_get_status_badge(slot(i)), &rebuilt[i]);
        CAPTURE(i, live[i].x1, live[i].y1, live[i].x2, rebuilt[i].x1, rebuilt[i].y1, rebuilt[i].x2);
        CHECK(std::abs(live[i].x1 - rebuilt[i].x1) <= 1);
        CHECK(std::abs(live[i].x2 - rebuilt[i].x2) <= 1);
        CHECK(std::abs(live[i].y1 - rebuilt[i].y1) <= 1);
    }
}

namespace {
/// A backend whose own feeders have no housing (a Snapmaker's), carrying a unit a shell knows.
class TraylessBackend : public AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    helix::BackendTraits traits() const override {
        helix::BackendTraits t = AmsBackendMock::traits();
        t.has_physical_tray = false;
        return t;
    }
};
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "AMS unit view: a unit a shell knows has its tray on any backend",
                 "[ams][tray][unit-art]") {
    auto mock = std::make_unique<TraylessBackend>(4);
    mock->set_ace_identity();
    REQUIRE(mock->start().success());
    REQUIRE_FALSE(mock->has_physical_tray());
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();
    const auto info = AmsState::instance().system_info();
    REQUIRE(info);
    REQUIRE(helix::ui::tray::unit_shell_for(*info, 0) != nullptr);
    CHECK(helix::ui::ams_detail_layout::unit_has_physical_tray(0));
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: a unit laid out with no tray leaves no drawing behind",
                 "[ams][tray][ui_integration][unit-art]") {
    // A view that draws no tray (flat spools, or a feeder unit with no housing) after one that
    // stood a drawing over its spools shows its own spools, with no drawing behind them.
    build("off", 4, /*tool_changer=*/false, /*ace=*/true);
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    helix::Config::get_instance()->set<std::string>("/ams/spool_style", "flat");
    AmsDetailWidgets w = ams_detail_find_widgets(lv_obj_find_by_name(panel_obj_, "unit_detail"));
    helix::ui::WidgetRef slots[kAmsDetailMaxSlots];
    for (int i = 0; i < 4; ++i)
        slots[i].reset(slot(i));
    ams_detail_update_tray(w, slots, 4, -1);
    lv_obj_update_layout(test_screen());
    drawing = lv_obj_find_by_name(container_, "unit_view_art");
    CHECK((drawing == nullptr || lv_obj_is_hidden(drawing)));
    // Every panel rebuild runs the update again: its draw callbacks must not pile up.
    const uint32_t on_grid = lv_obj_get_event_count(w.slot_grid);
    const uint32_t on_tray = lv_obj_get_event_count(w.slot_tray);
    REQUIRE(on_grid > 0);
    REQUIRE(on_tray > 0);
    ams_detail_update_tray(w, slots, 4, -1);
    CHECK(lv_obj_get_event_count(w.slot_grid) == on_grid);
    CHECK(lv_obj_get_event_count(w.slot_tray) == on_tray);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_obj_t* spool = lv_obj_find_by_name(slot(i), "lane_spool");
        REQUIRE(spool != nullptr);
        CHECK(lv_obj_get_style_opa(spool, LV_PART_MAIN) == LV_OPA_COVER);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture, "AMS unit art: a press ends with the slots it was on",
                 "[ams][tray][ui_integration][unit-art][lane-picker]") {
    namespace at = helix::ui::ams_tray;
    host_at(0);
    unit_name_ = "BoxTurtle 1";
    build("passive", 4);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    // A Box Turtle has its drawing at every host size.
    REQUIRE(drawing);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    lv_obj_send_event(slot(1), LV_EVENT_PRESSED, nullptr);
    REQUIRE(at::s_tray.pressed_lane == 1);
    // A new lane count rebuilds the slots under the finger: no release reaches the old ones.
    lv_obj_t* old = slot(1);
    lv_subject_set_int(AmsState::instance().get_slot_count_subject(), 5);
    process_lvgl(20);
    CHECK(old != slot(1));
    CHECK(at::s_tray.pressed_lane == -1);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: lanes narrower than a finger are picked from a list",
                 "[ams][tray][ui_integration][unit-art][lane-picker]") {
    const int unit = GENERATE(0, 2); // Box Turtle, OpenAMS's AMS 2 Pro
    const int size = GENERATE(range(0, kHostSizes));
    CAPTURE(unit);
    host_at(size);
    unit_name_ = unit == 0 ? "BoxTurtle 1" : "AMS2";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/false, /*openams=*/unit == 2,
          /*buffer=*/unit == 2);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    // Each lane's number stands centered over its outlet: their spacing is the lanes' pitch.
    int32_t pitch = INT32_MAX;
    for (int i = 1; i < 4; ++i) {
        lv_area_t a, b;
        lv_obj_get_coords(ui_ams_slot_get_status_badge(slot(i - 1)), &a);
        lv_obj_get_coords(ui_ams_slot_get_status_badge(slot(i)), &b);
        pitch = std::min<int32_t>(pitch, std::abs((b.x1 + b.x2) - (a.x1 + a.x2)) / 2);
    }
    CAPTURE(pitch);
    const bool narrow = lv_obj_is_clickable(drawing);
    if (std::abs(pitch - 28) > 1)
        CHECK(narrow == (pitch < 28));
    for (int i = 0; i < 4; ++i)
        CHECK(lv_obj_is_clickable(slot(i)) == !narrow);
    if (!narrow)
        return;
    // A second backend numbers its lanes from 0 too; the picker lists only this unit's.
    auto other = std::make_unique<AmsBackendMock>(4);
    other->set_operation_delay(0);
    other->start();
    helix::AmsState::instance().add_backend(std::move(other));
    lv_obj_send_event(drawing, LV_EVENT_CLICKED, nullptr);
    process_lvgl(20);
    lv_obj_t* card = lv_obj_find_by_name(lv_screen_active(), "filament_picker_card");
    REQUIRE(card != nullptr);
    lv_obj_t* rows = lv_obj_find_by_name(card, "filament_picker_rows");
    REQUIRE(rows != nullptr);
    CHECK(lv_obj_get_child_count(rows) == 4);
    lv_obj_delete(lv_obj_get_parent(card));
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: the path below gets the height its stack needs, the head on screen",
                 "[ams][tray][ui_integration][unit-art][art-fit][slow]") {
    // Screens, and the panel area each gives the AMS panel: short enough that the drawing,
    // at the size its width gives it, leaves its path too little room.
    const int size = GENERATE(range(0, kHostSizes));
    const bool smallest = size == kHostSizes - 1;
    host_at(size);
    // OpenAMS's AMS 2 Pro: a tall drawing over a hub with an FPS buffer.
    unit_name_ = "AMS2";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/false, /*openams=*/true,
          /*buffer=*/true);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE((drawing != nullptr && !lv_obj_is_hidden(drawing)));
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    lv_area_t cc, head, screen;
    lv_obj_get_coords(canvas, &cc);
    lv_obj_get_coords(host_ ? host_ : test_screen(), &screen);
    REQUIRE(ui_filament_path_canvas_get_toolhead_box(canvas, &head));
    const int32_t need = ui_filament_path_canvas_required_height(canvas);
    CAPTURE(cc.y1, cc.y2, need, head.y1, head.y2, screen.y2);
    // The head is on screen, and the unit shrinks until the canvas holds the full-size stack.
    // At 480x272 even a unit at half its size leaves too little, and the head gives up the rest.
    CHECK(head.y2 <= screen.y2);
    CHECK(head.y2 <= cc.y2);
    // A path a pixel or two past the foot still shows whole (the fit's slack).
    if (!smallest)
        CHECK(lv_area_get_height(&cc) >= need - 2);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art in portrait at 320x480: the hub stands clear of the lane numbers",
                 "[ams][tray][ui_integration][portrait][unit-art]") {
    host_at(0);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE((drawing != nullptr && !lv_obj_is_hidden(drawing)));
    auto* cd = helix::ui::fpath::get_data(lv_obj_find_by_name(panel_obj_, "path_canvas"));
    REQUIRE((cd != nullptr && cd->hits.hub_valid));
    const lv_area_t& hub = cd->hits.hub;
    int checked = 0;
    for (int i = 0; i < 4; ++i) {
        lv_obj_t* badge = ui_ams_slot_get_status_badge(slot(i));
        if (!badge || lv_obj_is_hidden(badge))
            continue;
        lv_area_t ba;
        lv_obj_get_coords(badge, &ba);
        CAPTURE(i, ba.x1, ba.y1, ba.x2, ba.y2, hub.x1, hub.y1, hub.x2, hub.y2);
        CHECK(ba.y2 < hub.y1);
        ++checked;
    }
    CHECK(checked > 0);
}

// [slow]: builds the whole unit panel at several sizes.
TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: the path fills the height below the unit, the head near its bottom",
                 "[ams][tray][ui_integration][full-height][slow]") {
    const bool art = GENERATE(false, true);
    const int geometry = GENERATE(0, 1, 2);
    const int32_t sizes[3][2] = {{800, 480}, {480, 272}, {1024, 600}};
    CAPTURE(art, sizes[geometry][0], sizes[geometry][1]);
    helix::test::ScopedGeometry scoped(sizes[geometry][0], sizes[geometry][1]);
    if (art)
        unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/art);
    lv_obj_update_layout(test_screen());
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    lv_obj_t* path = lv_obj_find_by_name(panel_obj_, "path_container");
    REQUIRE((canvas != nullptr && path != nullptr));
    lv_area_t cc, pc, head;
    lv_obj_get_coords(canvas, &cc);
    lv_obj_get_coords(path, &pc);
    REQUIRE(ui_filament_path_canvas_get_toolhead_box(canvas, &head));
    CAPTURE(cc.y1, cc.y2, pc.y1, pc.y2, head.y1, head.y2);
    // The canvas ends at its column's foot, however far it reaches up into the unit: its
    // container, tucked up under the unit, stands that tuck short of it.
    lv_obj_t* column = lv_obj_get_parent(path);
    lv_area_t col;
    lv_obj_get_coords(column, &col);
    const int32_t foot = col.y2 - lv_obj_get_style_pad_bottom(column, LV_PART_MAIN);
    CAPTURE(foot);
    CHECK(std::abs(cc.y2 - (art ? foot : pc.y2)) <= 1);
    // The head stands near the canvas's bottom.
    CHECK(head.y2 <= cc.y2);
    CHECK(cc.y2 - head.y2 <= lv_area_get_height(&cc) / 10);
}

namespace {

/// Writes what AmsState publishes for an Endless Spool state the mock backend cannot reach.
void publish_endless(helix::printer::EndlessSpoolStatusKind kind, const char* sentence) {
    const auto chip = helix::printer::endless_spool_chip(
        kind, {}, 4, [](int slot) { return std::to_string(slot + 1); });
    AmsState& ams = AmsState::instance();
    lv_subject_set_int(ams.get_endless_state_subject(), static_cast<int>(kind));
    lv_subject_set_string(ams.get_endless_text_subject(), sentence);
    lv_subject_set_string(ams.get_endless_chip_text_subject(), chip.text.c_str());
    lv_subject_set_int(ams.get_endless_chip_tone_subject(), static_cast<int>(chip.tone));
    lv_subject_set_int(ams.get_endless_chip_shown_subject(), chip.shown ? 1 : 0);
}

} // namespace

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: each label stands over its own spool on a short vertical tick",
                 "[ams][tray][ui_integration][stagger][over-lane]") {
    // The ACE's art is baked at its four lanes only; the tray shell takes any count.
    const auto [art, lanes] =
        GENERATE(std::pair{false, 4}, std::pair{false, 8}, std::pair{true, 4});
    const bool small = GENERATE(false, true);
    CAPTURE(art, lanes, small);
    helix::test::ScopedGeometry geometry(small ? 480 : 800, small ? 272 : 480);
    if (art)
        unit_name_ = "ACE 1";
    build("passive", lanes, /*tool_changer=*/false, /*ace=*/art);
    if (art) {
        lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
        REQUIRE(drawing != nullptr);
        REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    }
    lv_obj_update_layout(test_screen());
    REQUIRE(lv_obj_find_by_name(panel_obj_, "labels_layer") != nullptr);
    std::vector<lv_obj_t*> labels = over_lane_labels();
    REQUIRE((int)labels.size() == lanes);
    check_labels_over_lanes(labels);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit with baked art: a tap anywhere down a lane opens that lane's slot",
                 "[ams][tray][ui_integration][unit-art][hit_band]") {
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    lv_obj_t* art = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(art != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(art));
    lv_area_t aa;
    lv_obj_get_coords(art, &aa);
    auto owner = [&](lv_point_t p) {
        for (lv_obj_t* o = lv_indev_search_obj(test_screen(), &p); o; o = lv_obj_get_parent(o)) {
            for (int i = 0; i < 4; ++i) {
                if (o == slot(i))
                    return i;
            }
        }
        return -1;
    };
    for (int i = 0; i < 4; ++i) {
        lv_area_t spool;
        lv_point_t outlet;
        REQUIRE(helix::ui::unit_art_lane_place(art, i, spool, outlet));
        // The lanes lean with the drawing: each outlet stands left of its spool's middle.
        const lv_point_t mid{aa.x1 + (spool.x1 + spool.x2) / 2, aa.y1 + (spool.y1 + spool.y2) / 2};
        const lv_point_t out{aa.x1 + outlet.x, aa.y1 + outlet.y};
        const lv_point_t below{out.x, out.y + 8};
        const lv_point_t upper{mid.x, mid.y - (spool.y2 - spool.y1) / 3};
        for (lv_point_t p : {upper, mid, out, below}) {
            CAPTURE(i, p.x, p.y);
            CHECK(owner(p) == i);
        }
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit with baked art: the art stands in for the tray, lanes leave its foot",
                 "[ams][tray][ui_integration][unit-art][slow]") {
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    lv_obj_t* art = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(art != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(art));
    lv_area_t aa;
    lv_obj_get_coords(art, &aa);
    auto* path = helix::ui::fpath::get_data(lv_obj_find_by_name(panel_obj_, "path_canvas"));
    REQUIRE(path != nullptr);
    lv_area_t pc;
    lv_obj_get_coords(lv_obj_find_by_name(panel_obj_, "path_canvas"), &pc);
    lv_obj_t* badges = lv_obj_find_by_name(panel_obj_, "badge_layer");
    REQUIRE(badges != nullptr);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_area_t spool;
        lv_point_t outlet;
        REQUIRE(helix::ui::unit_art_lane_place(art, i, spool, outlet));
        // The slot's own spool is not drawn; its tap target stands over the art's spool.
        lv_obj_t* lane_spool = lv_obj_find_by_name(slot(i), "lane_spool");
        REQUIRE(lane_spool != nullptr);
        CHECK(lv_obj_get_style_opa(lane_spool, LV_PART_MAIN) == LV_OPA_TRANSP);
        lv_area_t sa;
        lv_obj_get_coords(slot(i), &sa);
        const int32_t spool_mid = aa.x1 + (spool.x1 + spool.x2) / 2;
        CHECK((sa.x1 <= spool_mid && spool_mid <= sa.x2));
        // The path's lane runs straight down from the lane's outlet.
        CHECK(std::abs(pc.x1 + helix::ui::fpath::get_slot_x(path, i, pc.x1) - (aa.x1 + outlet.x)) <=
              1);
        // The lane's tube starts on the unit's bottom edge, slanted as drawn, where it crosses
        // the lane's column; its band stands on a line parallel to the edge, its number level
        // with the band and right of the column.
        lv_point_t ea, eb;
        REQUIRE(helix::ui::unit_art_bottom_edge(art, ea, eb));
        const float column = (float)(aa.x1 + outlet.x);
        const float edge_y = (float)(aa.y1 + ea.y) + (float)(eb.y - ea.y) *
                                                         (column - (float)(aa.x1 + ea.x)) /
                                                         (float)(eb.x - ea.x);
        int32_t start = 0, band = 0;
        lv_obj_t* canvas_obj = lv_obj_find_by_name(panel_obj_, "path_canvas");
        REQUIRE(ui_filament_path_canvas_get_lane_rows(canvas_obj, i, &start, &band));
        CAPTURE(start, band, edge_y);
        CHECK(std::fabs((float)start - edge_y) <= 1.0f);
        CHECK(band > start);
        lv_area_t ba;
        lv_obj_get_coords(ui_ams_slot_get_status_badge(slot(i)), &ba);
        // The number stands on the unit's face just right of the lane's sensor block, level with
        // it and clear of it, its outlet's stem left in view, and short of the next lane's block.
        lv_area_t mark;
        REQUIRE(helix::ui::unit_art_lane_mark(art, i, mark));
        lv_area_move(&mark, aa.x1, aa.y1);
        lv_area_t drawn = ba;
        lv_obj_get_transformed_area(ui_ams_slot_get_status_badge(slot(i)), &drawn,
                                    LV_OBJ_POINT_TRANSFORM_FLAG_RECURSIVE);
        CHECK(drawn.x1 > mark.x2);
        CHECK(drawn.x1 > aa.x1 + outlet.x);
        if (i + 1 < 4) {
            lv_area_t next;
            REQUIRE(helix::ui::unit_art_lane_mark(art, i + 1, next));
            CHECK(drawn.x2 < aa.x1 + next.x1);
        }
        CHECK((float)ba.y2 <= edge_y);
        // The lane's number sits centered in its circle.
        lv_obj_t* number =
            lv_obj_find_by_name(ui_ams_slot_get_status_badge(slot(i)), "slot_badge_label");
        REQUIRE(number != nullptr);
        lv_area_t na;
        lv_obj_get_coords(number, &na);
        CHECK(std::abs((na.x1 + na.x2) - (ba.x1 + ba.x2)) <= 2);
        CHECK(std::abs((na.y1 + na.y2) - (ba.y1 + ba.y2)) <= 2);
    }
    // No tube is drawn over the unit: the layer in front of the spools paints nothing.
    lv_obj_t* front = lv_obj_find_by_name(panel_obj_, "slot_tray");
    REQUIRE(front != nullptr);
    lv_draw_buf_t* snap = lv_snapshot_take(front, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    int painted = 0;
    for (uint32_t y = 0; y < snap->header.h; ++y) {
        const auto* row = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(snap, 0, y));
        for (uint32_t x = 0; x < snap->header.w; ++x)
            painted += row[x * 4 + 3] > 0;
    }
    lv_draw_buf_destroy(snap);
    CHECK(painted == 0);
    // The drawing's foot stands on the unit row's bottom edge.
    lv_area_t drawn, cc;
    REQUIRE(helix::ui::unit_art_drawn_area(art, drawn));
    lv_obj_get_coords(container_, &cc);
    CHECK(aa.y1 + drawn.y2 == cc.y2);
}

TEST_CASE_METHOD(
    AmsTrayPanelFixture,
    "AMS unit with baked art: the environment pill stays clear of the lanes' tool tags",
    "[ams][tray][ui_integration][unit-art][slow]") {
    // The panel's width on a small screen, narrowing until the labels crowd the pill.
    const int width = GENERATE(range(260, 361, 10));
    CAPTURE(width);
    host_sized(480, 320, width, 250);
    unit_name_ = "ACE 1";
    build_mock("passive", 4, /*ace=*/true, /*openams=*/false, /*buffer=*/false, -1);
    static_cast<AmsBackendMock*>(AmsState::instance().get_backend())
        ->apply_remap_overrides("0:3,1:0,2:2,3:1");
    build_panel(/*tool_changer=*/false);
    lv_obj_update_layout(test_screen());

    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    REQUIRE(pill != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(pill));
    lv_area_t pa;
    lv_obj_get_coords(pill, &pa);
    int tags = 0;
    for (int i = 0; i < 4; ++i) {
        lv_obj_t* tag = ui_ams_slot_get_tool_badge(slot(i));
        if (!tag || lv_obj_is_hidden(tag))
            continue;
        ++tags;
        lv_area_t ta;
        lv_obj_get_coords(tag, &ta);
        CAPTURE(i, ta.x1, ta.y1, ta.x2, ta.y2, pa.x1, pa.y1, pa.x2, pa.y2);
        CHECK_FALSE((ta.x1 <= pa.x2 && ta.x2 >= pa.x1 && ta.y1 <= pa.y2 && ta.y2 >= pa.y1));
    }
    CHECK(tags > 0);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit view: the environment pill holds its place as the bypass comes and goes",
                 "[ams][tray][ui_integration][bypass][no-jump][slow]") {
    const bool flat = GENERATE(true, false);
    const int size = GENERATE(range(0, kHostSizes));
    CAPTURE(flat, size);
    flat_ = flat;
    host_at(size);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    auto* backend = static_cast<AmsBackendMock*>(AmsState::instance().get_backend());
    REQUIRE(backend != nullptr);
    // AFC's bypass: drawn only while engaged.
    backend->set_bypass_is_virtual_for_testing(true);
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    REQUIRE(pill != nullptr);
    // Labels across the unit's whole width leave the pill no room over it: it stands at the
    // drawing's foot, where the bypass spool stands near it.
    for (int i = 0; i < 4; ++i)
        set_lane_live(i, "Polymaker PolyTerra Matte PLA Cotton White");
    const auto settle = [&] {
        AmsState::instance().sync_from_backend();
        panel_->refresh_slots();
        for (int i = 0; i < 6; ++i) {
            process_lvgl(30);
            lv_obj_update_layout(test_screen());
        }
        REQUIRE_FALSE(lv_obj_is_hidden(pill));
        lv_area_t a;
        lv_obj_get_coords(pill, &a);
        return a;
    };
    const lv_area_t off = settle();
    REQUIRE(backend->enable_bypass().success());
    const lv_area_t on = settle();
    REQUIRE(backend->disable_bypass().success());
    const lv_area_t off_again = settle();
    CAPTURE(off.x1, off.y1, on.x1, on.y1, off_again.x1, off_again.y1);
    CHECK((on.x1 == off.x1 && on.y1 == off.y1 && on.x2 == off.x2 && on.y2 == off.y2));
    CHECK((off_again.x1 == off.x1 && off_again.y1 == off.y1));
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS panel: in portrait the unit sizes down so the panel never scrolls",
                 "[ams][tray][ui_integration][no-jump]") {
    host_at(0); // 320x480, portrait
    const bool ace = GENERATE(true, false);
    CAPTURE(ace);
    unit_name_ = ace ? "ACE 1" : "BoxTurtle 1";
    build("passive", 4, /*tool_changer=*/false, ace);
    for (int i = 0; i < 6; ++i) {
        process_lvgl(30);
        lv_obj_update_layout(test_screen());
    }
    lv_obj_t* left = lv_obj_find_by_name(panel_obj_, "left_column");
    lv_obj_t* buttons = lv_obj_find_by_name(panel_obj_, "action_buttons_container");
    REQUIRE((left && buttons));
    // Nothing to scroll, in the panel or in the diagram's column.
    CHECK(lv_obj_get_scroll_bottom(panel_obj_) <= 0);
    CHECK(lv_obj_get_scroll_bottom(left) <= 0);
    // The actions stand whole on screen, under the diagram.
    lv_area_t panel, b, l;
    lv_obj_get_coords(panel_obj_, &panel);
    lv_obj_get_coords(buttons, &b);
    lv_obj_get_coords(left, &l);
    CAPTURE(panel.y2, b.y1, b.y2, l.y2);
    CHECK(b.y2 <= panel.y2);
    CHECK(b.y1 >= l.y2);
}

TEST_CASE("The room kept over a unit for its labels holds every row it has needed, per unit and "
          "screen",
          "[ams][tray][no-jump]") {
    using helix::ui::ams_detail_layout::LabelRowMemory;
    using helix::ui::ams_detail_layout::reserved_labels_top;
    LabelRowMemory memory;
    {
        helix::test::ScopedGeometry wide(800, 480);
        const int32_t gap = theme_manager_get_spacing("space_xxs");
        // Two rows of 20 px kept with no label shown, where lanes alternate.
        const int32_t two = reserved_labels_top(memory, 0, 4, 200, 0, 20);
        CHECK(two == 200 - 2 * 20 - gap + 1);
        // A third row, or a taller one, once needed, is kept as the labels go again.
        const int32_t three = reserved_labels_top(memory, 0, 4, 200, 3, 20);
        CHECK(three == 200 - 3 * 20 - 2 * gap + 1);
        CHECK(reserved_labels_top(memory, 0, 4, 200, 1, 20) == three);
        CHECK(reserved_labels_top(memory, 0, 4, 200, 0, 24) == 200 - 3 * 24 - 2 * gap + 1);
        CHECK(reserved_labels_top(memory, 0, 4, 200, 2, 20) == 200 - 3 * 24 - 2 * gap + 1);
        // Another unit starts over.
        CHECK(reserved_labels_top(memory, 1, 4, 200, 0, 20) == two);
        // One lane alone alternates nothing: one row.
        CHECK(reserved_labels_top(memory, 1, 1, 200, 0, 20) == 200 - 20 + 1);
        reserved_labels_top(memory, 0, 4, 200, 2, 22);
    }
    // Another screen starts over: its own two rows of 15 px, not the 800's.
    helix::test::ScopedGeometry small(480, 272);
    const int32_t compact = reserved_labels_top(memory, 0, 4, 200, 1, 15);
    CHECK(compact == 200 - 2 * 15 - theme_manager_get_spacing("space_xxs") + 1);
}

namespace {
/// Where the unit view's fixed parts stand: the drawn unit, the spools' row, the path's box and
/// its canvas.
struct UnitViewBoxes {
    lv_area_t art{}, grid{}, container{}, canvas{};
    // The sidebar beside it: the bypass row and the action buttons (hidden during an
    // operation, when nothing is recorded for them).
    static constexpr int kSidebarParts = 4;
    lv_area_t sidebar[kSidebarParts]{};
    bool sidebar_shown = false;
};

bool same_area(const lv_area_t& a, const lv_area_t& b) {
    return a.x1 == b.x1 && a.y1 == b.y1 && a.x2 == b.x2 && a.y2 == b.y2;
}
} // namespace

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit with baked art: the unit view holds still as lanes fill, load and the "
                 "bypass comes and goes",
                 "[ams][tray][ui_integration][unit-art][no-jump][slow]") {
    // Landscape screens: a portrait column scrolls in its viewport as the sidebar under it
    // grows. One without a buffer, one with.
    const auto [size, buffer] = GENERATE(std::pair{1, false}, std::pair{3, true});
    CAPTURE(size, buffer);
    host_at(size);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true, false, buffer, kAllLanesEmpty);
    auto* backend = static_cast<AmsBackendMock*>(AmsState::instance().get_backend());
    REQUIRE(backend != nullptr);
    // AFC's bypass: drawn only while engaged.
    backend->set_bypass_is_virtual_for_testing(true);
    AmsState::instance().sync_from_backend();
    panel_->refresh_slots();
    lv_obj_t* art = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(art != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(art));
    lv_obj_t* box = lv_obj_find_by_name(panel_obj_, "path_container");
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(box != nullptr);
    REQUIRE(canvas != nullptr);
    lv_obj_t* left_column = lv_obj_find_by_name(panel_obj_, "left_column");
    REQUIRE(left_column != nullptr);
    lv_area_t column;
    lv_obj_get_coords(left_column, &column);
    const auto settle = [&] {
        for (int i = 0; i < 6; ++i) {
            process_lvgl(30);
            lv_obj_update_layout(test_screen());
        }
    };
    const auto boxes = [&] {
        settle();
        UnitViewBoxes b;
        lv_area_t drawn;
        REQUIRE(helix::ui::unit_art_drawn_area(art, drawn));
        lv_area_t a;
        lv_obj_get_coords(art, &a);
        b.art = {a.x1 + drawn.x1, a.y1 + drawn.y1, a.x1 + drawn.x2, a.y1 + drawn.y2};
        lv_obj_get_coords(slot_grid_, &b.grid);
        lv_obj_get_coords(box, &b.container);
        lv_obj_get_coords(canvas, &b.canvas);
        static constexpr const char* kParts[UnitViewBoxes::kSidebarParts] = {
            "bypass_row", "btn_load", "btn_unload", "btn_reset"};
        lv_obj_t* buttons = lv_obj_find_by_name(panel_obj_, "action_buttons_container");
        b.sidebar_shown = buttons && !lv_obj_is_hidden(buttons);
        for (int i = 0; b.sidebar_shown && i < UnitViewBoxes::kSidebarParts; ++i) {
            lv_obj_t* part = lv_obj_find_by_name(panel_obj_, kParts[i]);
            REQUIRE(part != nullptr);
            // Bypass engaged, Load's direct twin stands in its place.
            if (lv_obj_is_hidden(part) && std::strcmp(kParts[i], "btn_load") == 0)
                part = lv_obj_find_by_name(panel_obj_, "btn_load_bypass");
            REQUIRE(part != nullptr);
            lv_obj_get_coords(part, &b.sidebar[i]);
        }
        return b;
    };
    const auto check_same = [&](const char* step, const UnitViewBoxes& was,
                                const UnitViewBoxes& now) {
        CAPTURE(step, was.art.y1, now.art.y1, was.art.y2, now.art.y2, was.grid.y1, now.grid.y1,
                was.grid.y2, now.grid.y2, was.container.y1, now.container.y1, was.container.y2,
                now.container.y2, was.canvas.y1, now.canvas.y1, was.canvas.y2, now.canvas.y2);
        CHECK(same_area(was.art, now.art));
        CHECK(same_area(was.grid, now.grid));
        CHECK(same_area(was.container, now.container));
        CHECK(same_area(was.canvas, now.canvas));
        // The path, its head included, stands inside what shows of its column.
        CHECK(now.canvas.y2 <= column.y2);
        for (int i = 0; was.sidebar_shown && now.sidebar_shown && i < UnitViewBoxes::kSidebarParts;
             ++i) {
            CAPTURE(i, was.sidebar[i].y1, now.sidebar[i].y1);
            CHECK(same_area(was.sidebar[i], now.sidebar[i]));
        }
    };

    const UnitViewBoxes empty = boxes();
    REQUIRE(empty.sidebar_shown);
    const auto* path = helix::ui::fpath::get_data(canvas);
    REQUIRE(path != nullptr);
    REQUIRE_FALSE(path->show_bypass);
    // The bypass comes and goes.
    REQUIRE(backend->enable_bypass().success());
    AmsState::instance().sync_from_backend();
    panel_->refresh_slots();
    const UnitViewBoxes bypassed = boxes();
    REQUIRE(path->show_bypass);
    check_same("bypass on", empty, bypassed);
    REQUIRE(backend->disable_bypass().success());
    AmsState::instance().sync_from_backend();
    panel_->refresh_slots();
    check_same("bypass off", empty, boxes());
    // Whatever Endless Spool says, chip or no chip.
    using helix::printer::EndlessSpoolStatusKind;
    lv_obj_t* chip = lv_obj_find_by_name(panel_obj_, "endless_chip");
    REQUIRE(chip != nullptr);
    REQUIRE(lv_obj_is_hidden(chip));
    const auto check_chip = [&](const char* step) {
        CAPTURE(step);
        const UnitViewBoxes now = boxes();
        CHECK_FALSE(lv_obj_is_hidden(chip));
        check_same(step, empty, now);
    };
    REQUIRE(backend->set_endless_spool_backup(0, 1).success());
    AmsState::instance().sync_from_backend();
    panel_->refresh_slots();
    check_chip("backup");
    REQUIRE(backend->set_endless_spool_backup(0, -1).success());
    publish_endless(EndlessSpoolStatusKind::OnWithoutBackup,
                    "Endless Spool is on, loaded spool has no backup");
    check_chip("no backup");
    publish_endless(EndlessSpoolStatusKind::Off,
                    "Will not switch spools on runout\nThe printer's firmware chooses where to "
                    "switch on runout");
    check_chip("off");
    // A reason a filament action is unavailable shows under the buttons, and goes again.
    lv_subject_t* reason = lv_xml_get_subject(nullptr, "ams_sidebar_action_reason");
    lv_subject_t* reason_shown = lv_xml_get_subject(nullptr, "ams_sidebar_action_reason_shown");
    REQUIRE(reason != nullptr);
    REQUIRE(reason_shown != nullptr);
    lv_subject_set_string(reason, "Assign a slot first");
    lv_subject_set_int(reason_shown, 1);
    check_same("reason shown", empty, boxes());
    lv_subject_set_int(reason_shown, 0);
    check_same("reason gone", empty, boxes());
    // A spool goes into lane 0: its prep sensor reads it, nothing known about it yet.
    SlotInfo info = backend->get_slot_info(0);
    info.status = SlotStatus::AVAILABLE;
    info.material = "";
    info.color_rgb = 0x2E7D32;
    REQUIRE(helix::test::apply_edit(*backend, 0, info).success());
    backend->force_slot_status(0, SlotStatus::AVAILABLE);
    AmsState::instance().sync_from_backend();
    check_same("staged", empty, boxes());
    // It loads: in flight, then loaded.
    backend->hold_operations(true);
    REQUIRE(backend->load_filament(0).success());
    AmsState::instance().sync_from_backend();
    check_same("loading", empty, boxes());
    backend->hold_operations(false);
    backend->wait_for_operation_thread();
    AmsState::instance().sync_from_backend();
    check_same("loaded", empty, boxes());
}

TEST_CASE_METHOD(
    AmsTrayPanelFixture,
    "AMS unit with baked art: an empty lane's badge carries its plus, a missing bay dims",
    "[ams][tray][ui_integration][unit-art]") {
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    // Each badge carries its lane's "+" exactly when the lane shows as empty.
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_obj_t* spool = lv_obj_find_by_name(slot(i), "lane_spool");
        lv_obj_t* plus = lv_obj_find_by_name(ui_ams_slot_get_status_badge(slot(i)), "badge_plus");
        REQUIRE(plus != nullptr);
        CHECK(lv_obj_is_hidden(plus) == !helix::ui::ams_lane_spool_empty(spool));
    }
    // The badge shows what it is told: the "+" after the number, the dot on its corner.
    lv_obj_t* badge = ui_ams_slot_get_status_badge(slot(2));
    ui_ams_slot_set_badge_marks(slot(2), true, true, SlotError::Severity::ERROR);
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(badge, "badge_plus")));
    lv_obj_t* dot = lv_obj_find_by_name(badge, "badge_error_dot");
    REQUIRE(dot != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(dot));
    lv_obj_update_layout(badge);
    lv_area_t da, ba;
    lv_obj_get_coords(dot, &da);
    lv_obj_get_coords(badge, &ba);
    CHECK(da.x2 > ba.x2);
    CHECK(da.y1 < ba.y1);
    ui_ams_slot_set_badge_marks(slot(2), false, false, SlotError::Severity::INFO);
    CHECK(lv_obj_is_hidden(dot));
    // A bay that is not on the bus takes the disabled state, and the art dims its spool.
    lv_obj_t* art = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(art != nullptr);
    lv_obj_add_state(slot(1), LV_STATE_DISABLED);
    helix::ui::WidgetRef slots[4];
    for (int i = 0; i < 4; ++i)
        slots[i].reset(slot(i));
    AmsSystemInfo info = *AmsState::instance().system_info();
    info.units[0].absent = true;
    helix::ui::ams_detail_sync_slot_states(slots, 4, info);
    CHECK(helix::ui::unit_art_lane_mark(art, 1).dim);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: on a compact screen, the unit reserves the label rows its short "
                 "labels take",
                 "[ams][tray][ui_integration][over-lane][short-label][slow]") {
    // Four "Silk PLA" lanes at 480x272 stand in one row of "PLA": the row laid out for them
    // reserves that one row, not the two the whole names would take. The row settles: the
    // environment pill floats over it, so where the pill stands never moves the unit.
    helix::test::LvglAssertCount asserts;
    helix::test::ScopedGeometry geometry(480, 272);
    build("passive", 4);
    for (int i = 0; i < 4; ++i)
        set_lane_live(i, "Silk PLA");
    AmsDetailWidgets w = ams_detail_find_widgets(lv_obj_find_by_name(panel_obj_, "unit_detail"));
    helix::ui::WidgetRef slots[kAmsDetailMaxSlots];
    int count = (int)lv_obj_get_child_count(slot_grid_);
    for (int i = 0; i < count; ++i)
        slots[i].reset(slot(i));
    ams_detail_destroy_slots(w, slots, count);
    const AmsDetailSlotResult made =
        ams_detail_create_slots(w, slots, kAmsDetailMaxSlots, -1, nullptr, nullptr);
    REQUIRE(made.slot_count == 4);
    CHECK(made.layout.label_rows == 1);

    // Wherever the pill stands, lifted clear of the bypass or not, the unit and the canvas
    // under it keep their places.
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(pill != nullptr);
    REQUIRE(canvas != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(pill));
    auto& plan = helix::ui::ams_tray::s_tray.env_pill;
    REQUIRE(plan.valid);
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    lv_area_t unit_before, unit_after, before, after;
    lv_obj_get_coords(w.root, &unit_before);
    lv_obj_get_coords(canvas, &before);
    plan.y += 60;
    helix::ui::ams_detail_layout::update_env_pill();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    lv_obj_get_coords(w.root, &unit_after);
    lv_obj_get_coords(canvas, &after);
    CHECK(unit_after.y2 == unit_before.y2);
    CHECK(after.y1 == before.y1);
    CHECK(asserts.count() == 0);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: on a compact screen, labels too crowded for whole names read the "
                 "base material, or what tells the lanes apart",
                 "[ams][tray][ui_integration][over-lane][short-label]") {
    // At 480x272 twelve "Silk PLA" lanes fit no row; four take two rows whole and one row as
    // "PLA", which the unit's height wants more; two collide centered over their lanes, so
    // they too read "PLA" in one row. 800x480 keeps whole names. A filled grade keeps its
    // filler. "PLA", "Silk PLA" and "PLA+" all reduce to "PLA", so a mix of them reads what
    // sets each apart.
    struct Case {
        int32_t w, h;
        std::vector<const char*> names;
        const char* short_text; // nullptr: whole, or cut to its room
    };
    const std::vector<const char*> mix{"PLA", "Silk PLA", "PLA+", "Silk PLA"};
    const Case c =
        GENERATE_COPY(Case{480, 272, std::vector<const char*>(12, "Silk PLA"), "PLA"},
                      Case{480, 272, std::vector<const char*>(4, "Silk PLA"), "PLA"},
                      Case{480, 272, std::vector<const char*>(2, "Silk PLA"), "PLA"},
                      Case{800, 480, std::vector<const char*>(12, "Silk PLA"), nullptr},
                      Case{480, 272, std::vector<const char*>(4, "Silk PLA-CF"), "PLA-CF"},
                      Case{480, 272, mix, ""});
    const int lanes = (int)c.names.size();
    CAPTURE(c.w, c.h, lanes, c.names[0]);
    helix::test::ScopedGeometry geometry(c.w, c.h);
    build("passive", lanes);
    for (int i = 0; i < lanes; ++i)
        set_lane_live(i, c.names[(size_t)i]);
    panel_->refresh_slots();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());

    const std::vector<lv_obj_t*> labels = over_lane_labels();
    REQUIRE((int)labels.size() == lanes);
    int shown = 0;
    int32_t row_y = -1;
    std::vector<std::string> texts;
    for (int i = 0; i < lanes; ++i) {
        CAPTURE(i);
        // The lane card's text stays the whole name.
        CHECK(ui_ams_slot_get_material_text(slot(i), false) == c.names[(size_t)i]);
        texts.push_back(lv_label_get_text(labels[(size_t)i]));
        if (lv_obj_is_hidden(labels[(size_t)i]))
            continue;
        ++shown;
        const std::string& text = texts.back();
        CAPTURE(text);
        if (!c.short_text)
            CHECK(text.rfind("Si", 0) == 0);
        else if (*c.short_text)
            CHECK(text == c.short_text);
        if (lanes <= 4) {
            // One row: every label stands at the same height.
            lv_area_t a;
            lv_obj_get_coords(labels[(size_t)i], &a);
            if (row_y < 0)
                row_y = a.y1;
            CHECK(a.y1 == row_y);
        }
    }
    CHECK(shown > 0);
    if (c.short_text && !*c.short_text) {
        CAPTURE(texts[0], texts[1], texts[2], texts[3]);
        REQUIRE(texts[1] != "Silk PLA");
        CHECK(texts[0] != texts[1]);
        CHECK(texts[0] != texts[2]);
        CHECK(texts[1] != texts[2]);
        CHECK(texts[1] == texts[3]);
    }
}

TEST_CASE("The environment pill rises clear of what stands below it, and only then",
          "[ams][tray]") {
    using helix::ui::ams_detail_layout::env_pill_lift;
    const lv_area_t pill{200, 100, 240, 140};
    constexpr int32_t kTop = 0;
    // A spool box under the pill's right half, its top 10 px above the pill's bottom.
    CHECK(env_pill_lift(pill, {220, 130, 270, 180}, 4, kTop) == 14);
    // Already a gap clear above it, beside it, or wholly above the pill: nothing to do.
    CHECK(env_pill_lift(pill, {220, 145, 270, 190}, 4, kTop) == 0);
    CHECK(env_pill_lift(pill, {245, 120, 290, 170}, 4, kTop) == 0);
    CHECK(env_pill_lift(pill, {200, 40, 240, 95}, 4, kTop) == 0);
    // One ending just above the pill, within the gap, stays above it: the pill never jumps it.
    CHECK(env_pill_lift(pill, {200, 60, 240, 97}, 4, kTop) == 0);
    // Within the gap beside it still counts as under it.
    CHECK(env_pill_lift(pill, {243, 138, 290, 170}, 4, kTop) == 6);
    // It rises no higher than the view's top.
    CHECK(env_pill_lift(pill, {220, 110, 270, 180}, 4, 95) == 5);
}

TEST_CASE("The environment pill stands in the labels' row right-justified, whole, or not at all",
          "[ams][tray]") {
    using helix::ui::ams_detail_layout::env_pill_over_unit;
    using helix::ui::ams_detail_layout::EnvPillRoom;
    // The last label's text and its leader down to the spool, ending at x = 130.
    lv_area_t keep[3] = {{100, 10, 130, 25}, {114, 27, 116, 80}, {0, 0, -1, -1}};
    EnvPillRoom room{{0, 0, 300, 200}, 4, keep, 2};
    const auto at = [](int32_t top) { return [top](int32_t, int32_t) { return top; }; };
    lv_area_t out{};
    // Its right edge a gap inside the view's, its foot a gap above the unit's highest point.
    int32_t asked_x1 = -1, asked_x2 = -1;
    REQUIRE(env_pill_over_unit(
        40, 30, room,
        [&](int32_t x1, int32_t x2) {
            asked_x1 = x1;
            asked_x2 = x2;
            return 90;
        },
        out));
    CHECK((out.x1 == 257 && out.x2 == 296 && out.y1 == 56 && out.y2 == 85));
    CHECK((asked_x1 == 0 && asked_x2 == 300));
    // Labels coming or going leave it where it is.
    room.keep_out_n = 0;
    lv_area_t alone{};
    REQUIRE(env_pill_over_unit(40, 30, room, at(90), alone));
    CHECK((alone.x1 == out.x1 && alone.y1 == out.y1));
    room.keep_out_n = 2;
    // Too tall for the room above the unit, it comes down from the view's top onto the unit,
    // by half its height at most.
    REQUIRE(env_pill_over_unit(40, 30, room, at(30), out));
    CHECK((out.y1 == 0 && out.y2 == 29));
    lv_area_t before = out;
    CHECK_FALSE(env_pill_over_unit(40, 30, room, at(10), out));
    // A view too narrow, a keep-out in its way, or nothing drawn: no room there.
    room.view.x2 = 40;
    CHECK_FALSE(env_pill_over_unit(40, 30, room, at(90), out));
    room.view.x2 = 300;
    keep[2] = {250, 60, 260, 70};
    room.keep_out_n = 3;
    CHECK_FALSE(env_pill_over_unit(40, 30, room, at(90), out));
    keep[2] = {150, 60, 252, 70};
    CHECK(env_pill_over_unit(40, 30, room, at(90), out));
    room.keep_out_n = 2;
    before = out;
    CHECK_FALSE(env_pill_over_unit(40, 30, room, at(INT32_MAX), out));
    CHECK((out.x1 == before.x1 && out.y1 == before.y1));
}

TEST_CASE_METHOD(XMLTestFixture, "The bypass spool's drawn area is its box and its shown label",
                 "[ams][tray]") {
    lv_obj_t* parent = lv_obj_create(test_screen());
    lv_obj_set_size(parent, 480, 272);
    lv_obj_set_style_pad_all(parent, 0, LV_PART_MAIN);
    helix::ui::BypassSpoolWidgets w = helix::ui::bypass_spool_create(parent, nullptr, nullptr);
    REQUIRE(w.valid());
    helix::ui::bypass_spool_set_position(w, 300, 200);
    lv_area_t area, box;
    REQUIRE(helix::ui::bypass_spool_area(parent, helix::ui::BypassSpoolArea::Drawn, &area));
    lv_obj_get_coords(w.box, &box);
    CHECK((area.x1 == box.x1 && area.y1 == box.y1 && area.x2 == box.x2 && area.y2 == box.y2));
    // A material name wider than the box widens the area to the label's own width.
    helix::ui::bypass_spool_set_material(w, "A material name far wider than the spool box");
    helix::ui::bypass_spool_set_position(w, 300, 200);
    lv_area_t label;
    REQUIRE(helix::ui::bypass_spool_area(parent, helix::ui::BypassSpoolArea::Drawn, &area));
    lv_obj_get_coords(w.material_label, &label);
    CHECK(area.y1 == label.y1);
    CHECK(area.x1 == std::min(box.x1, label.x1));
    CHECK(area.x2 == std::max(box.x2, label.x2));
    CHECK(lv_area_get_width(&label) > lv_area_get_width(&box));
    // Hidden, it covers nothing.
    helix::ui::bypass_spool_set_visible(w, false);
    CHECK_FALSE(helix::ui::bypass_spool_area(parent, helix::ui::BypassSpoolArea::Drawn, &area));
    helix::ui::bypass_spool_destroy(w);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: the bypass spool beside a drawn unit takes its spools' size where "
                 "there is room, and stands clear of it",
                 "[ams][tray][ui_integration][unit-art][bypass]") {
    const int size = GENERATE(range(0, kHostSizes));
    host_at(size);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    REQUIRE(AmsState::instance().get_backend()->enable_bypass().success());
    AmsState::instance().sync_from_backend();
    process_lvgl(50);
    panel_->refresh_slots();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    lv_obj_t* box = lv_obj_find_by_name(panel_obj_, "bypass_spool_box");
    REQUIRE(box != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(box));
    lv_obj_t* lane_spool = lv_obj_find_by_name(slot(0), "spool_graphic");
    REQUIRE(lane_spool != nullptr);
    const int32_t lane = lv_obj_get_width(lane_spool);
    lv_area_t b, art, canvas;
    lv_obj_get_coords(box, &b);
    lv_obj_get_coords(drawing, &art);
    lv_obj_get_coords(lv_obj_find_by_name(panel_obj_, "path_canvas"), &canvas);
    const int32_t card = lv_area_get_width(&b);
    CAPTURE(size, lane, card, b.x1, b.y1, b.x2, b.y2, art.x1, art.y1, art.x2, art.y2);
    // Never smaller than everywhere else, never larger than the unit's own spools where those
    // draw larger than that.
    CHECK(card >= helix::ui::bypass_spool_box_size());
    CHECK(card <=
          std::max(helix::ui::bypass_spool_box_size(), helix::ui::bypass_spool_box_size(lane)));
    CHECK(lv_area_get_height(&b) == card);
    CHECK(b.x2 <= canvas.x2);
    // Where it grew, nothing of the unit stands beside it: from its material label down, every
    // row of the drawing ends left of the card.
    if (card > helix::ui::bypass_spool_box_size()) {
        std::vector<int32_t> edge;
        REQUIRE(helix::ui::unit_art_row_right_edges(drawing, edge));
        const int32_t from = std::max(b.y1 - helix::ui::bypass_spool_label_room(), art.y1);
        const int32_t to = std::min(b.y2, art.y1 + (int32_t)edge.size() - 1);
        for (int32_t y = from; y <= to; ++y) {
            const int32_t x = edge[static_cast<size_t>(y - art.y1)];
            if (x >= 0) {
                CAPTURE(y, art.x1 + x);
                CHECK(art.x1 + x < b.x1);
            }
        }
    }
    // It stands clear of the hub, the toolhead and the environment pill, with its "Bypass"
    // label under it inside the path.
    lv_obj_t* path = lv_obj_find_by_name(panel_obj_, "path_canvas");
    const auto overlaps = [](const lv_area_t& a, const lv_area_t& o) {
        return a.x1 <= o.x2 && o.x1 <= a.x2 && a.y1 <= o.y2 && o.y1 <= a.y2;
    };
    lv_area_t hub, head, label;
    if (ui_filament_path_canvas_get_hub_box(path, &hub))
        CHECK_FALSE(overlaps(hub, b));
    if (ui_filament_path_canvas_get_toolhead_box(path, &head))
        CHECK_FALSE(overlaps(head, b));
    if (lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
        pill && !lv_obj_is_hidden(pill)) {
        lv_area_t pa;
        lv_obj_get_coords(pill, &pa);
        CAPTURE(pa.x1, pa.y1, pa.x2, pa.y2);
        CHECK_FALSE(overlaps(pa, b));
    }
    lv_obj_t* bypass_label = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(lv_obj_get_parent(box)); ++i) {
        lv_obj_t* child = lv_obj_get_child(lv_obj_get_parent(box), (int32_t)i);
        if (lv_obj_check_type(child, &lv_label_class) &&
            std::strcmp(lv_label_get_text(child), "Bypass") == 0)
            bypass_label = child;
    }
    REQUIRE(bypass_label != nullptr);
    lv_obj_get_coords(bypass_label, &label);
    CAPTURE(label.y1, label.y2, canvas.y2);
    CHECK(label.y1 > b.y2);
    CHECK(label.y2 <= canvas.y2);
    // With room beside or below the unit (the 800x400 and 1024x500 hosts), it grows.
    if (size == 1 || size == 2)
        CHECK(card > helix::ui::bypass_spool_box_size());
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: the bypass spool stands clear of a drawn unit at every size",
                 "[ams][tray][ui_integration][unit-art][bypass]") {
    const auto dims = GENERATE(std::array<int32_t, 4>{800, 480, 800, 400},
                               std::array<int32_t, 4>{480, 320, 480, 270},
                               std::array<int32_t, 4>{480, 272, 480, 220});
    // "Bypass" alone, or a material name over it: the labels' stack is 16 or 36 px.
    const bool named = GENERATE(false, true);
    host_sized(dims[0], dims[1], dims[2], dims[3]);
    // An AD5X IFS: its drawing fills the column's width at the small sizes.
    auto ifs = std::make_unique<helix::test::StartedBackend<helix::AmsBackendAd5xIfs>>();
    ifs->fire_status(nlohmann::json{{"ifs",
                                     {{"connected", true},
                                      {"error", nullptr},
                                      {"channel_count", 4},
                                      {"state", 5},
                                      {"activity", "ready"},
                                      {"activity_channel", 0},
                                      {"active_channel", 0},
                                      {"loaded_channels", {1, 2, 3, 4}},
                                      {"moving_channels", nlohmann::json::array()},
                                      {"pending_insert_channels", nlohmann::json::array()},
                                      {"params", nlohmann::json::object()}}}});
    auto& settings = helix::SettingsManager::instance();
    const bool forced = settings.get_ams_force_bypass_controls();
    settings.set_ams_force_bypass_controls(true);
    AmsState::instance().set_backend(std::move(ifs));
    AmsState::instance().sync_from_backend();
    build_panel(/*tool_changer=*/false);
    // What the panel defers runs off the update queue.
    for (int i = 0; i < 4; ++i) {
        process_lvgl(30);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_update_layout(test_screen());
    }
    if (named) {
        helix::SlotInfo spool;
        spool.material = "PETG";
        spool.color_rgb = 0x2E7D32;
        AmsState::instance().set_external_spool_info(spool);
        helix::AmsPanelTestAccess::sync_bypass(*panel_);
        for (int i = 0; i < 2; ++i) {
            process_lvgl(30);
            helix::ui::UpdateQueue::instance().drain();
            lv_obj_update_layout(test_screen());
        }
    }
    settings.set_ams_force_bypass_controls(forced);
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    auto& w = helix::AmsPanelTestAccess::bypass(*panel_);
    REQUIRE(w.valid());
    REQUIRE_FALSE(lv_obj_is_hidden(w.box));
    lv_area_t art;
    lv_obj_get_coords(drawing, &art);
    std::vector<int32_t> edge;
    REQUIRE(helix::ui::unit_art_row_right_edges(drawing, edge));
    lv_obj_t* path = helix::AmsPanelTestAccess::path_canvas(*panel_);
    int32_t merge_x = 0, merge_y = 0;
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(path, &merge_x, &merge_y));
    const int32_t tube = helix::ui::filament_path_tube_width(path);
    lv_area_t box;
    lv_obj_get_coords(w.box, &box);
    // The card and each label it shows: every row of the drawing beside it ends left of it, and
    // a label stands off the tube's row wherever the tube runs under or over it.
    std::vector<lv_obj_t*> parts{w.box, w.bypass_label};
    if (named) {
        REQUIRE_FALSE(lv_obj_is_hidden(w.material_label));
        parts.push_back(w.material_label);
    }
    for (lv_obj_t* part : parts) {
        lv_area_t a;
        lv_obj_get_coords(part, &a);
        const int32_t from = std::max(a.y1, art.y1);
        const int32_t to = std::min(a.y2, art.y1 + (int32_t)edge.size() - 1);
        int32_t reach = INT32_MIN;
        for (int32_t y = from; y <= to; ++y) {
            const int32_t x = edge[static_cast<size_t>(y - art.y1)];
            if (x >= 0)
                reach = std::max(reach, art.x1 + x);
        }
        CAPTURE(dims[0], dims[1], named, a.x1, a.y1, a.x2, a.y2, reach, merge_y, box.x1);
        CHECK(reach < a.x1);
        if (part != w.box && a.x2 >= std::min(merge_x, box.x1) && a.x1 <= box.x1)
            CHECK((a.y1 > merge_y + tube / 2 || a.y2 < merge_y - tube / 2));
    }
    AmsState::instance().clear_external_spool_info();
}

TEST_CASE_METHOD(
    AmsTrayPanelFixture,
    "AMS unit art: a bypass that appears with the panel open stands on its merge line, and "
    "stays there",
    "[ams][tray][ui_integration][unit-art][bypass]") {
    const int size = GENERATE(range(0, kHostSizes));
    host_at(size);
    unit_name_ = "ACE 1";
    // The panel opens on a firmware that reports no bypass.
    build_mock("passive", 4, /*ace=*/true, /*openams=*/false, /*buffer=*/false, -1);
    auto* mock = static_cast<AmsBackendMock*>(AmsState::instance().get_backend());
    mock->set_supports_bypass_for_testing(false);
    AmsState::instance().sync_from_backend();
    build_panel(/*tool_changer=*/false);
    const auto settle = [&] {
        AmsState::instance().sync_from_backend();
        for (int i = 0; i < 3; ++i) {
            process_lvgl(30);
            lv_obj_update_layout(test_screen());
        }
    };
    settle();
    auto& w = helix::AmsPanelTestAccess::bypass(*panel_);
    REQUIRE(w.valid());
    REQUIRE(lv_obj_is_hidden(w.box));

    // The firmware starts reporting one while the path still lays out no bypass, as it does
    // when the panel's bypass observers run first.
    mock->set_supports_bypass_for_testing(true);
    AmsState::instance().sync_from_backend();
    lv_obj_t* path = helix::AmsPanelTestAccess::path_canvas(*panel_);
    ui_filament_path_canvas_set_show_bypass(path, false);
    ui_filament_path_canvas_set_bypass_room(path, false);
    helix::AmsPanelTestAccess::bypass_changed(*panel_);
    REQUIRE_FALSE(lv_obj_is_hidden(w.box));
    // The path draws the bypass and the spool has a merge line to stand on.
    int32_t merge_x = 0, merge_y = 0;
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(path, &merge_x, &merge_y));
    lv_obj_update_layout(test_screen());
    lv_area_t appeared;
    lv_obj_get_coords(w.box, &appeared);
    const auto* d = helix::ui::fpath::get_data(path);
    const int32_t cx = d->bypass_spool_cx, spool = d->bypass_spool_size;
    const bool side = d->bypass_side_entry;
    // Placed again with nothing changed, it stands where it appeared.
    for (int i = 0; i < 3; ++i) {
        helix::AmsPanelTestAccess::place_bypass(*panel_);
        process_lvgl(10);
        lv_obj_update_layout(test_screen());
        lv_area_t placed;
        lv_obj_get_coords(w.box, &placed);
        CAPTURE(size, i, appeared.x1, appeared.y1, placed.x1, placed.y1);
        CHECK((placed.x1 == appeared.x1 && placed.y1 == appeared.y1 && placed.x2 == appeared.x2 &&
               placed.y2 == appeared.y2));
        CHECK((d->bypass_spool_cx == cx && d->bypass_spool_size == spool &&
               d->bypass_side_entry == side));
    }
}
