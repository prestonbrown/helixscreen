// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The AMS panel's dry-box unit as laid out: spools stand in the box, labels sit
// above its lid (or back wall), the readout is a pill on the box's end, and under
// per-lane lids each lane shows its own humidity behind a droplet.

#include "ui_ams_detail.h"
#include "ui_ams_lane_spool.h"
#include "ui_ams_sidebar.h"
#include "ui_ams_slot.h"
#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"
#include "ui_humidity_drop.h"
#include "ui_panel_ams.h"
#include "ui_spool_canvas.h"
#include "ui_unit_art.h"

#include "../test_fixtures.h"
#include "../test_helpers/ams_panel_test_access.h"
#include "../test_helpers/ams_tray_panel_harness.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/log_capture.h"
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
#include "filament_tube_stroker.h"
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

    /// Give every lane a brand, as a Spoolman vendor would (the mock's lanes
    /// carry none), and lay the tray out again around the name lines.
    void name_every_lane(int lanes, const char* brand) {
        for (int i = 0; i < lanes; ++i)
            lv_subject_set_string(AmsState::instance().get_slot_name_subject(i), brand);
        panel_->refresh_slots();
        process_lvgl(20);
        lv_obj_update_layout(test_screen());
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

    /// The environment pill stands against the box's right end, as tall as the
    /// box, inside the unit's row, and covers no spool, badge or label.
    void check_env_chip_clear(int gates) {
        lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
        REQUIRE(pill != nullptr);
        REQUIRE_FALSE(lv_obj_is_hidden(pill));
        lv_obj_update_layout(test_screen());
        lv_area_t pa;
        lv_obj_get_coords(pill, &pa);
        CAPTURE(pa.x1, pa.y1, pa.x2, pa.y2);
        CHECK(std::fabs((float)(pa.x1 - origin_.x) - tray::pill_left_x(box_)) <= 1);
        CHECK(std::fabs((float)(pa.y1 - origin_.y) - top()) <= 1);
        CHECK(std::fabs((float)(pa.y2 - origin_.y) - box_.fb) <= 1);
        lv_area_t row;
        lv_obj_get_coords(lv_obj_get_parent(container_), &row);
        CHECK(pa.x2 <= row.x2);
        std::vector<lv_obj_t*> obstacles;
        for (const char* layer_name : {"badge_layer", "labels_layer"}) {
            lv_obj_t* layer = lv_obj_find_by_name(panel_obj_, layer_name);
            for (uint32_t i = 0; layer && i < lv_obj_get_child_count(layer); ++i)
                obstacles.push_back(lv_obj_get_child(layer, (int32_t)i));
        }
        for (int i = 0; i < gates; ++i)
            for (const char* n : {"material_label", "name_label", "tool_badge"})
                if (lv_obj_t* o = lv_obj_find_by_name(slot(i), n))
                    obstacles.push_back(o);
        int checked = 0;
        for (lv_obj_t* o : obstacles) {
            if (lv_obj_is_hidden(o))
                continue;
            lv_area_t oa;
            lv_obj_get_coords(o, &oa);
            CAPTURE(oa.x1, oa.y1, oa.x2, oa.y2);
            CHECK_FALSE((oa.x1 <= pa.x2 && oa.x2 >= pa.x1 && oa.y1 <= pa.y2 && oa.y2 >= pa.y1));
            ++checked;
        }
        REQUIRE(checked >= 2 * gates);
        // The spools stand inside the box, and the pill outside its right end.
        const tray::TrayFaces f = tray::tray_faces(box_);
        float box_right = -1e9f;
        for (const auto* face : {f.back_wall, f.floor, f.front, f.right_side})
            for (int k = 0; k < 4; ++k)
                box_right = std::max(box_right, face[k].x);
        CHECK((float)(pa.x1 - origin_.x) >= box_right - 1);
    }

    /// Every lane's number badge lies on the box front.
    void check_badges_on_front(int gates) {
        lv_obj_t* badges = lv_obj_find_by_name(panel_obj_, "badge_layer");
        REQUIRE(badges != nullptr);
        REQUIRE(lv_obj_get_child_count(badges) == (uint32_t)gates);
        for (int i = 0; i < gates; ++i) {
            CAPTURE(i);
            lv_area_t ba;
            lv_obj_get_coords(lv_obj_get_child(badges, i), &ba);
            CHECK((float)(ba.y1 - origin_.y) >= box_.ft - 1);
            CHECK((float)(ba.y2 - origin_.y) <= box_.fb + 1);
        }
        // The path canvas finds these same badges, to draw them over the lanes leaving below.
        auto* path = helix::ui::fpath::get_data(lv_obj_find_by_name(panel_obj_, "path_canvas"));
        REQUIRE(path != nullptr);
        lv_obj_t* found[helix::ui::fpath::FilamentPathData::kMaxSlots] = {};
        REQUIRE(helix::ui::fpath::lane_badges(*path, found) == gates);
        for (int i = 0; i < gates; ++i)
            CHECK(lv_obj_get_parent(found[i]) == badges);
    }

    const char* unit_name_ = "Generic Unit";
};

} // namespace

TEST_CASE_METHOD(AmsTrayPanelFixture, "AMS unit with a reading: spools in the box under one lid",
                 "[ams][tray][ui_integration]") {
    build("passive");
    REQUIRE(lid_ == tray::LidMode::Unit);
    const int32_t space_md = theme_manager_get_spacing("space_md");
    const float skew = tray::kDepthSkew * box_.depth;

    float first_x = 0, last_x = 0, size = 0;
    int32_t lowest_label = INT32_MIN;
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_obj_t* spool = lv_obj_find_by_name(slot(i), "spool_graphic");
        REQUIRE(spool != nullptr);
        lv_area_t a;
        lv_obj_get_coords(spool, &a);
        const float cx = (a.x1 + a.x2 + 1) / 2.0f - origin_.x;
        const float cy = (a.y1 + a.y2 + 1) / 2.0f - origin_.y;
        const float ry = tray::kSpoolFlangeRadius * lv_area_get_width(&a);
        const tray::PointF want = tray::spool_center(box_, cx - skew / 2, ry);
        CHECK(std::fabs(cx - want.x) <= 1);
        CHECK(std::fabs(cy - want.y) <= 1);
        if (i == 0)
            first_x = cx - skew / 2;
        last_x = cx - skew / 2;
        size = (float)lv_area_get_width(&a);

        // The label stands above the lid, the lowest row space_md over it.
        lv_obj_t* label = ui_ams_slot_get_material_label(slot(i));
        REQUIRE(label != nullptr);
        lv_area_t la;
        lv_obj_get_coords(label, &la);
        CHECK((float)(la.y2 - origin_.y) <= top() - space_md + 1);
        lowest_label = std::max<int32_t>(lowest_label, la.y2);
    }
    CHECK(std::fabs((float)(lowest_label - origin_.y) - (top() - space_md)) <= 1);
    // The spools stand at the real units' pitch, and the box ends clear the outer flanges.
    CHECK(std::fabs((last_x - first_x) / 3 - tray::spool_pitch(size)) <= 1);
    CHECK(box_.fl == Catch::Approx(first_x - tray::end_cap_width(nullptr, size)).margin(0.01));
    CHECK(box_.fr == Catch::Approx(last_x + tray::end_cap_width(nullptr, size)).margin(0.01));

    // The readout is a pill against the box's right end.
    check_env_chip_clear(4);
    check_badges_on_front(4);
    // In landscape the strip stays at the top of the sidebar.
    lv_obj_t* strip = lv_obj_find_by_name(panel_obj_, "current_loaded_card");
    REQUIRE(strip != nullptr);
    CHECK(lv_obj_get_parent(strip) == lv_obj_find_by_name(panel_obj_, "ams_operation_sidebar"));
    // The pill takes its width from the box's row.
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    lv_obj_t* unit = lv_obj_get_parent(container_);
    CHECK(lv_obj_get_width(container_) < lv_obj_get_width(unit) - lv_obj_get_width(pill) + 1);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit with no climate data: no lid, labels over the wall and the spools",
                 "[ams][tray][ui_integration]") {
    build("off");
    REQUIRE(lid_ == tray::LidMode::None);
    const int32_t space_md = theme_manager_get_spacing("space_md");
    const float wall_top = box_.ft - box_.back_extra - box_.rise;
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_obj_t* label = ui_ams_slot_get_material_label(slot(i));
        lv_obj_t* spool = lv_obj_find_by_name(slot(i), "spool_graphic");
        REQUIRE(label != nullptr);
        REQUIRE(spool != nullptr);
        lv_area_t la, sa;
        lv_obj_get_coords(label, &la);
        lv_obj_get_coords(spool, &sa);
        const float spool_top = (sa.y1 + sa.y2 + 1) / 2.0f - origin_.y -
                                tray::kSpoolFlangeRadius * lv_area_get_width(&sa);
        CHECK((float)(la.y2 - origin_.y) <= wall_top - space_md + 1);
        CHECK((float)(la.y2 - origin_.y) <= spool_top - space_md + 1);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS tray: a dark-mode switch repaints the box in the new colors",
                 "[ams][tray][theme][ui_integration]") {
    build("off");
    REQUIRE(lid_ == tray::LidMode::None);
    REQUIRE_FALSE(helix::ui::reduced_effects());

    // A point on the back wall just under its top edge, between the last spool's front
    // flange and the wall's right end.
    const tray::TrayFaces f = tray::tray_faces(box_);
    lv_obj_t* last = lv_obj_find_by_name(slot(3), "spool_graphic");
    REQUIRE(last != nullptr);
    lv_area_t la;
    lv_obj_get_coords(last, &la);
    const float size = (float)lv_area_get_width(&la);
    const float spool_right = (la.x1 + la.x2 + 1) / 2.0f - origin_.x +
                              size * tray::kSpoolWidth / 2 +
                              tray::kDepthSkew * tray::kSpoolFlangeRadius * size;
    const int x = (int)std::lround((spool_right + f.back_wall[1].x) / 2);
    const int y = (int)std::lround(f.back_wall[1].y) + 2;

    auto back_pixel = [&]() {
        lv_draw_buf_t* snap = lv_snapshot_take(container_, LV_COLOR_FORMAT_ARGB8888);
        REQUIRE(snap != nullptr);
        const uint8_t* px = snap->data + y * snap->header.stride + x * 4;
        const lv_color_t c = lv_color_make(px[2], px[1], px[0]);
        lv_draw_buf_destroy(snap);
        return c;
    };
    auto back_token = [](bool dark) {
        const char* hex = lv_xml_get_const(lv_xml_component_get_scope("ams_unit_detail"),
                                           dark ? "tray_back_dark" : "tray_back_light");
        REQUIRE(hex != nullptr);
        return theme_manager_parse_hex_color(hex);
    };
    auto near = [](lv_color_t a, lv_color_t b) {
        return std::abs(a.red - b.red) <= 2 && std::abs(a.green - b.green) <= 2 &&
               std::abs(a.blue - b.blue) <= 2;
    };

    const bool dark = theme_manager_is_dark_mode();
    REQUIRE_FALSE(near(back_token(dark), back_token(!dark)));
    const lv_color_t seen = back_pixel(), want = back_token(dark);
    CAPTURE(x, y, (int)seen.red, (int)seen.green, (int)seen.blue, (int)want.red, (int)want.green,
            (int)want.blue);
    REQUIRE(near(seen, want));

    theme_manager_toggle_dark_mode();
    process_lvgl(20);
    CHECK(near(back_pixel(), back_token(!dark)));

    theme_manager_toggle_dark_mode();
    process_lvgl(20);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit detail: the unit is centered and its tubes drop from the spools",
                 "[ams][tray][ui_integration]") {
    const char* mode = GENERATE("passive", "off");
    CAPTURE(mode);
    build(mode);

    // The unit: the box's faces, plus the pill standing against its end.
    const tray::TrayFaces f = tray::tray_faces(box_);
    float lo = 1e9f, hi = -1e9f;
    for (const auto* face : {f.back_wall, f.floor, f.left_wall, f.front, f.right_side}) {
        for (int k = 0; k < 4; k++) {
            lo = std::min(lo, face[k].x);
            hi = std::max(hi, face[k].x);
        }
    }
    int32_t left = origin_.x + (int32_t)std::lround(lo);
    int32_t right = origin_.x + (int32_t)std::lround(hi);
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    REQUIRE(pill != nullptr);
    if (!lv_obj_is_hidden(pill)) {
        lv_area_t pa;
        lv_obj_get_coords(pill, &pa);
        right = std::max(right, (int32_t)pa.x2);
    }
    lv_obj_t* row = lv_obj_get_parent(container_);
    lv_area_t rc;
    lv_obj_get_coords(row, &rc);
    INFO("unit " << left << ".." << right << " in row " << rc.x1 << ".." << rc.x2);
    CHECK(std::abs((left - rc.x1) - (rc.x2 - right)) <= 4);

    // The path canvas reads the laid-out spools, so each lane sits under its spool.
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    const auto* data = helix::ui::fpath::get_data(canvas);
    REQUIRE(data != nullptr);
    lv_area_t cc;
    lv_obj_get_coords(canvas, &cc);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_obj_t* spool = lv_obj_find_by_name(slot(i), "spool_graphic");
        REQUIRE(spool != nullptr);
        lv_area_t a;
        lv_obj_get_coords(spool, &a);
        const int32_t lane_x = cc.x1 + helix::ui::fpath::get_slot_x(data, i, cc.x1);
        CHECK(std::abs(lane_x - (a.x1 + a.x2) / 2) <= 2);
    }
}

namespace {
/// @p slot's spool graphic as laid out.
lv_area_t spool_area(lv_obj_t* slot) {
    lv_area_t a{};
    lv_obj_t* spool = lv_obj_find_by_name(slot, "spool_graphic");
    REQUIRE(spool != nullptr);
    lv_obj_get_coords(spool, &a);
    return a;
}

/// How far @p p stands outside @p a.
float distance_to_area(helix::ui::pathgeo::PathPoint p, const lv_area_t& a) {
    const float dx = std::max({(float)a.x1 - p.x, 0.0f, p.x - (float)(a.x2 + 1)});
    const float dy = std::max({(float)a.y1 - p.y, 0.0f, p.y - (float)(a.y2 + 1)});
    return std::hypot(dx, dy);
}

/// Points a pixel apart along @p route.
std::vector<helix::ui::pathgeo::PathPoint> route_points(const helix::ui::fpath::Route& route) {
    namespace pg = helix::ui::pathgeo;
    std::vector<pg::PathPoint> pts;
    const float len = pg::path_length(route.path);
    for (float d = 0; d <= len; d += 1.0f)
        pts.push_back(pg::path_point_at(route.path, d));
    return pts;
}
} // namespace

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS tool changer of 64 tools: lanes keep a usable pitch and scroll, heads under "
                 "them",
                 "[ams][tray][ui_integration][filament-path][slow]") {
    const auto size = GENERATE(std::make_pair(480, 272), std::make_pair(800, 480));
    CAPTURE(size.first, size.second);
    helix::test::ScopedGeometry screen(size.first, size.second);
    constexpr int kTools = 64;
    build("off", kTools, /*tool_changer=*/true);
    process_lvgl(60);
    lv_obj_update_layout(test_screen());

    lv_obj_t* grid = lv_obj_find_by_name(panel_obj_, "slot_grid");
    REQUIRE(grid != nullptr);
    REQUIRE((int)lv_obj_get_child_count(grid) == kTools);
    lv_obj_t* row = lv_obj_get_parent(grid);
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    auto* data = helix::ui::fpath::get_data(canvas);
    REQUIRE(data != nullptr);
    REQUIRE(data->topology == static_cast<int>(PathTopology::PARALLEL));

    // No spool shrinks below a usable one to fit: in two staggered rows each stands whole,
    // clear of the next in its row.
    for (int i = 0; i < kTools; ++i) {
        CAPTURE(i);
        const lv_area_t a = spool_area(slot(i));
        CHECK(lv_area_get_width(&a) >= helix::ui::kAmsUsableSpoolPx);
        if (i >= 2)
            CHECK(a.x1 > spool_area(slot(i - 2)).x2);
    }
    // So the row runs past its container, and scrolls sideways.
    REQUIRE(lv_obj_get_scroll_right(row) > 0);

    // Each lane's head stands under it, at either end of the row.
    const auto worst_head_offset = [&] {
        const helix::ui::fpath::BaseGeometry g =
            helix::ui::fpath::compute_base_geometry(canvas, data);
        const helix::ui::fpath::ParallelRows rows = helix::ui::fpath::parallel_rows(*data, g);
        int32_t worst = 0;
        for (int i = 0; i < kTools; ++i)
            worst = std::max(worst, std::abs(helix::ui::fpath::parallel_head_x(*data, g, rows, i) -
                                             g.slot_x[i]));
        return worst;
    };
    CHECK(worst_head_offset() <= 1);
    {
        // Neighbouring heads stand clear of each other.
        const helix::ui::fpath::BaseGeometry g =
            helix::ui::fpath::compute_base_geometry(canvas, data);
        const helix::ui::fpath::ParallelRows rows = helix::ui::fpath::parallel_rows(*data, g);
        const helix::ui::GlyphBounds b =
            helix::ui::toolhead_glyph_bounds(0, rows.toolhead_y, rows.tool_scale);
        for (int i = 1; i < kTools; ++i)
            CHECK(helix::ui::fpath::parallel_head_x(*data, g, rows, i) -
                      helix::ui::fpath::parallel_head_x(*data, g, rows, i - 1) >
                  b.right - b.left);
    }

    // Scrolling the row repaints the path, and the last lane comes into view, head and all.
    REQUIRE_FALSE(data->layers.overlay_dirty);
    lv_obj_scroll_to_x(row, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(test_screen());
    CHECK(data->layers.overlay_dirty);
    REQUIRE(lv_obj_get_scroll_right(row) == 0);
    lv_area_t last, view;
    lv_obj_get_coords(slot(kTools - 1), &last);
    lv_obj_get_coords(row, &view);
    CHECK(last.x1 >= view.x1);
    CHECK(last.x1 < view.x2);
    CHECK(worst_head_offset() <= 1);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS tool changer: one row while it holds every spool at full size, two "
                 "staggered rows past that",
                 "[ams][tray][ui_integration][stagger_spools]") {
    const auto size = GENERATE(std::make_pair(480, 272), std::make_pair(800, 480));
    const int tools = GENERATE(4, 5);
    CAPTURE(size.first, size.second, tools);
    helix::test::ScopedGeometry screen(size.first, size.second);
    build("off", tools, /*tool_changer=*/true);
    process_lvgl(30);
    lv_obj_update_layout(test_screen());

    int32_t front_y = spool_area(slot(0)).y1, back_y = spool_area(slot(1)).y1;
    if (tools <= 4) {
        // Four fit at full size: every spool level with the first.
        for (int i = 0; i < tools; ++i)
            CHECK(spool_area(slot(i)).y1 == front_y);
    } else {
        // Odd lanes stand behind, higher than the even lanes in front.
        CHECK(back_y < front_y);
        for (int i = 0; i < tools; ++i)
            CHECK(spool_area(slot(i)).y1 == (i % 2 ? back_y : front_y));
    }
    // Every spool on screen, no smaller than a usable one: nothing scrolls.
    lv_obj_t* row = lv_obj_get_parent(slot_grid_);
    CHECK(lv_obj_get_scroll_left(row) == 0);
    CHECK(lv_obj_get_scroll_right(row) == 0);
    for (int i = 0; i < tools; ++i) {
        const lv_area_t a = spool_area(slot(i));
        CHECK(lv_area_get_width(&a) >= helix::ui::kAmsUsableSpoolPx);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS tool changer of 7 or 9 tools: staggered lanes, each tube down to its own "
                 "head, clear of the front spools",
                 "[ams][tray][ui_integration][filament-path][stagger_spools][route_spacing]") {
    namespace fp = helix::ui::fpath;
    namespace pg = helix::ui::pathgeo;
    const auto size = GENERATE(std::make_pair(480, 272), std::make_pair(800, 480));
    const int tools = GENERATE(7, 9);
    CAPTURE(size.first, size.second, tools);
    helix::test::ScopedGeometry screen(size.first, size.second);
    build("off", tools, /*tool_changer=*/true);
    process_lvgl(30);
    lv_obj_update_layout(test_screen());

    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    const auto* data = fp::get_data(canvas);
    REQUIRE(data != nullptr);
    REQUIRE(data->topology == static_cast<int>(PathTopology::PARALLEL));
    const fp::BaseGeometry g = fp::compute_base_geometry(canvas, data);
    const fp::ParallelRows rows = fp::parallel_rows(*data, g);

    // The lanes stand a pitch apart in tool order, each back lane midway between the front
    // lanes either side, and the path reads each lane under its own spool.
    const int32_t pitch = g.slot_x[1] - g.slot_x[0];
    REQUIRE(pitch > 0);
    for (int i = 0; i < tools; ++i) {
        CAPTURE(i);
        const lv_area_t a = spool_area(slot(i));
        CHECK(std::abs(g.slot_x[i] - (a.x1 + a.x2) / 2) <= 2);
        if (i > 0)
            CHECK(std::abs(g.slot_x[i] - g.slot_x[i - 1] - pitch) <= 1);
    }

    // One head under each lane, in tool order; where the heads' least size is wider than the
    // lanes' pitch they spread, still in order.
    int32_t head_x[fp::FilamentPathData::kMaxSlots] = {};
    for (int i = 0; i < tools; ++i) {
        head_x[i] = fp::parallel_head_x(*data, g, rows, i);
        if (i > 0)
            CHECK(head_x[i] > head_x[i - 1]);
        if (size.first == 800)
            CHECK(std::abs(head_x[i] - g.slot_x[i]) <= 1);
    }

    static fp::PathPlan plan;
    fp::plan_parallel(*data, g, plan);
    REQUIRE(plan.dropped == 0);
    REQUIRE(plan.route_count == tools);
    std::vector<std::vector<pg::PathPoint>> pts(tools);
    for (int i = 0; i < tools; ++i)
        pts[i] = route_points(plan.routes[i]);

    // Each tube leaves its own spool from under its flange, the back row's too, and ends at its
    // head.
    for (int i = 0; i < tools; ++i) {
        CAPTURE(i);
        REQUIRE_FALSE(pts[i].empty());
        const lv_area_t a = spool_area(slot(i));
        const float flange_bottom =
            (a.y1 + a.y2 + 1) / 2.0f + tray::kSpoolFlangeRadius * lv_area_get_width(&a);
        const float tube_top = pts[i].front().y - (data->theme.tube_gauge + 1) / 2.0f;
        CAPTURE(flange_bottom, tube_top);
        CHECK(std::fabs(tube_top - flange_bottom) <= 1.5f);
        CHECK(std::fabs(pts[i].back().x - (float)head_x[i]) <= 1.0f);
    }

    // No back lane's tube comes within a haloed tube's half width and a box gap of a front
    // spool, its number or its label; neighbouring tubes stay a haloed tube apart.
    const float tube_half = helix::ui::haloed_tube_width(data->theme.tube_gauge) / 2.0f;
    const float box_gap = (float)LV_MAX(4, data->theme.tube_gauge) / 2.0f;
    for (int i = 1; i < tools; i += 2) {
        for (int f = 0; f < tools; f += 2) {
            lv_area_t parts[3] = {spool_area(slot(f))};
            int n = 1;
            if (lv_obj_t* badge = ui_ams_slot_get_status_badge(slot(f)))
                lv_obj_get_coords(badge, &parts[n++]);
            lv_obj_t* label = ui_ams_slot_get_material_label(slot(f));
            if (label && lv_obj_is_visible(label))
                lv_obj_get_coords(label, &parts[n++]);
            for (int k = 0; k < n; ++k) {
                float nearest = 1e9f;
                for (const pg::PathPoint& q : pts[i])
                    nearest = std::min(nearest, distance_to_area(q, parts[k]));
                CAPTURE(i, f, k, parts[k].x1, parts[k].y1, parts[k].x2, parts[k].y2, nearest);
                CHECK(nearest >= tube_half + box_gap);
            }
        }
    }
    const float min_gap = (float)helix::ui::haloed_tube_width(data->theme.tube_gauge);
    for (int i = 1; i < tools; ++i) {
        float nearest = 1e9f;
        for (const pg::PathPoint& p : pts[i - 1])
            for (const pg::PathPoint& q : pts[i])
                nearest = std::min(nearest, std::hypot(p.x - q.x, p.y - q.y));
        CAPTURE(i, nearest);
        CHECK(nearest >= min_gap);
    }

    // Every spool takes a tap where it is drawn, and a back lane's tube where it passes the
    // front row reaches its own lane, as a tube tap below the row does.
    const auto reaches = [&](lv_point_t p, int lane) {
        for (lv_obj_t* o = lv_indev_search_obj(test_screen(), &p); o; o = lv_obj_get_parent(o))
            if (o == slot(lane))
                return true;
        return false;
    };
    const lv_area_t front = spool_area(slot(0));
    for (int i = 0; i < tools; ++i) {
        CAPTURE(i);
        const lv_area_t a = spool_area(slot(i));
        CHECK(reaches({(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2}, i));
        if (i % 2)
            CHECK(reaches({g.slot_x[i], (front.y1 + front.y2) / 2}, i));
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS tool changer at the most tools two rows hold without scrolling: every head "
                 "and tool tag stands clear of the next",
                 "[ams][tray][ui_integration][filament-path][stagger_spools][slow]") {
    namespace fp = helix::ui::fpath;
    // The largest count each screen staggers without scrolling.
    const auto rig = GENERATE(std::make_tuple(480, 272, 9), std::make_tuple(800, 480, 10));
    const int tools = std::get<2>(rig);
    CAPTURE(std::get<0>(rig), std::get<1>(rig), tools);
    helix::test::ScopedGeometry screen(std::get<0>(rig), std::get<1>(rig));
    build("off", tools, /*tool_changer=*/true);
    process_lvgl(30);
    lv_obj_update_layout(test_screen());
    const int32_t width = lv_obj_get_content_width(container_);
    const AmsSlotLayout fits = helix::ui::ams_detail_slot_layout(width, tools);
    REQUIRE(fits.spool_rows == 2);
    REQUIRE(fits.content_width == 0);
    REQUIRE(helix::ui::ams_detail_slot_layout(width, tools + 1).content_width > 0);

    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    const auto* data = fp::get_data(canvas);
    REQUIRE(data != nullptr);
    const fp::BaseGeometry g = fp::compute_base_geometry(canvas, data);
    const fp::ParallelRows rows = fp::parallel_rows(*data, g);
    const int32_t nozzle_dx = fp::path_toolhead_inlet(rows.toolhead_y, rows.tool_scale).dx;
    // Each head clear of the last, and each tool tag a gap clear of the last tag, so their
    // numbers read apart.
    const int32_t gap = theme_manager_get_spacing("space_xs");
    int32_t head_right = INT32_MIN, tag_right = INT32_MIN;
    for (int i = 0; i < tools; ++i) {
        CAPTURE(i);
        const int32_t x = fp::parallel_head_x(*data, g, rows, i);
        const helix::ui::GlyphBounds b =
            helix::ui::toolhead_glyph_bounds(x + nozzle_dx, rows.toolhead_y, rows.tool_scale);
        CAPTURE(x, b.left, b.right, head_right);
        CHECK(b.left > head_right);
        head_right = b.right;
        if (data->theme.tool_tag_w > 0) {
            const lv_area_t tag = helix::ui::toolhead_badge_rect(
                b, data->theme.tool_tag_w, data->theme.tool_tag_h, data->theme.tool_tag_inset);
            CAPTURE(tag.x1, tag.x2, tag_right, gap);
            CHECK(tag.x1 > tag_right + gap - 1);
            tag_right = tag.x2;
        }
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture, "AMS tool changer: each tube hangs from just below its spool",
                 "[ams][tray][ui_integration][filament-path]") {
    const auto size = GENERATE(std::make_pair(480, 320), std::make_pair(800, 480));
    CAPTURE(size.first, size.second);
    helix::test::ScopedGeometry screen(size.first, size.second);
    build("off", 4, /*tool_changer=*/true);

    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    auto* data = helix::ui::fpath::get_data(canvas);
    REQUIRE(data != nullptr);
    REQUIRE(data->topology == static_cast<int>(PathTopology::PARALLEL));
    const helix::ui::fpath::ParallelRows rows = helix::ui::fpath::parallel_rows(
        *data, helix::ui::fpath::compute_base_geometry(canvas, data));
    const int32_t tube_top = rows.entry_y - (data->theme.tube_gauge + 1) / 2;
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_obj_t* spool = lv_obj_find_by_name(slot(i), "spool_graphic");
        REQUIRE(spool != nullptr);
        lv_area_t a;
        lv_obj_get_coords(spool, &a);
        const float flange_bottom =
            (a.y1 + a.y2 + 1) / 2.0f + tray::kSpoolFlangeRadius * lv_area_get_width(&a);
        CAPTURE(a.y1, a.y2, flange_bottom, tube_top);
        // The tube's cap stands on the flange: clear of the spool, with no gap.
        CHECK((float)tube_top >= flange_bottom - 1);
        CHECK((float)tube_top <= flange_bottom + 1);
        // With no unit around them the spools still grow to the view's scale where it is
        // larger than the theme's spool.
        const int32_t theme = theme_manager_get_spacing("ams_slot_spool_size");
        if (size.first == 800)
            CHECK(lv_area_get_width(&a) > theme);
        else
            CHECK(lv_area_get_width(&a) >= theme);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS flat spool style: no box, the tubes hang from the spools",
                 "[ams][tray][ui_integration][filament-path]") {
    const auto size = GENERATE(std::make_pair(480, 272), std::make_pair(800, 480));
    CAPTURE(size.first, size.second);
    helix::test::ScopedGeometry screen(size.first, size.second);
    flat_ = true;
    build("off");

    lv_obj_t* front = lv_obj_find_by_name(panel_obj_, "slot_tray");
    REQUIRE(front != nullptr);
    CHECK(lv_obj_is_hidden(front));

    // The row stays compact rather than spreading across the width.
    const int32_t pitch = theme_manager_get_spacing("ams_slot_spool_size") +
                          helix::ui::kAmsLaneSpoolBadgeMarginPx +
                          theme_manager_get_spacing("space_xs");
    CHECK(helix::ui::ams_detail_slot_layout(4000, 4).slot_width == pitch);

    // The lanes leave from under the spools' lower flanges.
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    auto* data = helix::ui::fpath::get_data(canvas);
    REQUIRE(data != nullptr);
    lv_area_t g, a;
    lv_obj_get_coords(slot_grid_, &g);
    lv_obj_get_coords(lv_obj_find_by_name(slot(0), "spool_graphic"), &a);
    const float flange_bottom =
        (a.y1 + a.y2 + 1) / 2.0f + tray::kSpoolFlangeRadius * lv_area_get_width(&a);
    CAPTURE(g.y1, a.y1, a.y2, flange_bottom, data->lane_entry_offset);
    REQUIRE(data->lane_entry_offset != INT32_MIN);
    CHECK(std::fabs((float)(g.y1 + data->lane_entry_offset) - flange_bottom) <= 1);
}

TEST_CASE_METHOD(
    AmsTrayPanelFixture,
    "AMS tray: a drawn unit's readout tucks low over its end, clear of the last number",
    "[ams][tray][ui_integration]") {
    // Five lanes: the ACE's own drawing, which has no five-lane art.
    build("dryer", 5, /*tool_changer=*/false, /*ace=*/true);
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    REQUIRE(pill != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(pill));
    lv_obj_update_layout(test_screen());
    lv_area_t pill_area, box_area;
    lv_obj_get_coords(pill, &pill_area);
    lv_obj_get_coords(container_, &box_area);
    const int32_t tuck = theme_manager_get_spacing("space_sm");
    lv_obj_t* badges = lv_obj_find_by_name(panel_obj_, "badge_layer");
    REQUIRE((badges != nullptr && lv_obj_get_child_count(badges) > 0));
    lv_area_t last;
    lv_obj_get_coords(lv_obj_get_child(badges, -1), &last);
    CHECK(pill_area.x1 > last.x2);
    CHECK(pill_area.x1 >= box_area.x1 + (int32_t)std::lround(tray::pill_left_x(box_)) - tuck);
    CHECK(pill_area.y2 == box_area.y1 + (int32_t)std::lround(box_.fb) + tuck);
}

TEST_CASE_METHOD(AmsTrayPanelFixture, "AMS flat spool style: the readout stands beside the spools",
                 "[ams][tray][ui_integration]") {
    const auto size = GENERATE(std::make_pair(480, 272), std::make_pair(800, 480));
    const int gates = GENERATE(1, 4);
    CAPTURE(size.first, size.second, gates);
    helix::test::ScopedGeometry screen(size.first, size.second);
    flat_ = true;
    build("passive", gates);

    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    REQUIRE(pill != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(pill));
    lv_obj_update_layout(test_screen());
    lv_area_t pa;
    lv_obj_get_coords(pill, &pa);
    CAPTURE(pa.x1, pa.y1, pa.x2, pa.y2);
    lv_area_t row;
    lv_obj_get_coords(lv_obj_get_parent(container_), &row);
    CHECK(pa.x2 <= row.x2);

    // As tall as the spools, level with them, just past the last lane's spool
    // and its badge as the badge layer shows it.
    int32_t spool_top = INT32_MAX, spool_bottom = INT32_MIN, lanes_right = INT32_MIN;
    for (int i = 0; i < gates; ++i) {
        lv_area_t a;
        lv_obj_get_coords(lv_obj_find_by_name(slot(i), "spool_graphic"), &a);
        spool_top = std::min(spool_top, a.y1);
        spool_bottom = std::max(spool_bottom, a.y2);
        lanes_right = std::max(lanes_right, a.x2);
        lv_obj_get_coords(ui_ams_slot_get_status_badge(slot(i)), &a);
        lanes_right = std::max(lanes_right, a.x2);
    }
    lv_area_t c;
    lv_obj_get_coords(container_, &c);
    lanes_right = std::min(lanes_right, c.x2);
    CAPTURE(spool_top, spool_bottom, lanes_right);
    CHECK(std::abs(pa.y1 - spool_top) <= 1);
    CHECK(std::abs(pa.y2 - spool_bottom) <= 1);
    CHECK(pa.x1 > lanes_right);
    CHECK(pa.x1 - lanes_right <= theme_manager_get_spacing("space_md"));
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS tool changer: every lane's number badge stays inside its row",
                 "[ams][tray][ui_integration]") {
    // Without a tray the badges keep the spool container's corner, which is
    // wider than a narrow slot.
    const auto size = GENERATE(std::make_pair(480, 320), std::make_pair(800, 480));
    CAPTURE(size.first, size.second);
    helix::test::ScopedGeometry screen(size.first, size.second);
    build("passive", 4, /*tool_changer=*/true);

    lv_obj_t* badges = lv_obj_find_by_name(panel_obj_, "badge_layer");
    REQUIRE(badges != nullptr);
    REQUIRE(lv_obj_get_child_count(badges) == 4);
    lv_obj_update_layout(test_screen());
    lv_area_t layer;
    lv_obj_get_coords(badges, &layer);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_area_t b;
        lv_obj_get_coords(lv_obj_get_child(badges, i), &b);
        CAPTURE(b.x1, b.x2, layer.x1, layer.x2);
        // The layer clips its children: a badge past its edge is cut off.
        CHECK(b.x1 >= layer.x1);
        CHECK(b.x2 <= layer.x2);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: a badge moved onto a layer with no width keeps its corner",
                 "[ams][tray][ui_integration]") {
    build("passive", 4, /*tool_changer=*/true);
    lv_obj_t* wide = lv_obj_create(test_screen());
    lv_obj_set_size(wide, 400, 100);
    lv_obj_t* empty = lv_obj_create(test_screen());
    lv_obj_set_size(empty, 0, 0);
    lv_obj_update_layout(test_screen());

    lv_obj_t* badge = ui_ams_slot_get_status_badge(slot(0));
    REQUIRE(badge != nullptr);
    ui_ams_slot_move_badge_to_layer(slot(0), wide, 100);
    const int32_t corner_x = lv_obj_get_style_x(badge, LV_PART_MAIN);
    REQUIRE(corner_x > 0);
    ui_ams_slot_move_badge_to_layer(slot(0), empty, 100);
    CHECK(lv_obj_get_style_x(badge, LV_PART_MAIN) == corner_x);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: a label over a drawn unit reads its material alone",
                 "[ams][tray][ui_integration][slot_name]") {
    build("passive");
    name_every_lane(4, "eSUN");
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_obj_t* name = lv_obj_find_by_name(slot(i), "name_label");
        lv_obj_t* material = ui_ams_slot_get_material_label(slot(i));
        REQUIRE(name != nullptr);
        REQUIRE(material != nullptr);
        CHECK(lv_obj_is_hidden(name));
        const char* text = lv_label_get_text(material);
        REQUIRE(text != nullptr);
        CHECK(std::strstr(text, "eSUN") == nullptr);
        CHECK(std::strlen(text) > 0);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "EMU: a lid per box, spools lifted off its base, a number by each lane",
                 "[ams][tray][ui_integration][unit-art]") {
    unit_name_ = "EMU EMU_1";
    build("passive", 2); // a reading for the whole unit, which would put one lid over the row
    CHECK(lid_ == tray::LidMode::PerLane);
    lv_obj_t* badges = lv_obj_find_by_name(panel_obj_, "badge_layer");
    REQUIRE(badges != nullptr);
    // Over the baked art each number stands centered over its own lane; over the drawn box,
    // right of it.
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    const bool on_art = drawing && !lv_obj_is_hidden(drawing);
    for (int i = 0; i < 2; ++i) {
        CAPTURE(i);
        lv_area_t sa, ba;
        lv_obj_get_coords(lv_obj_find_by_name(slot(i), "lane_spool"), &sa);
        lv_obj_get_coords(lv_obj_get_child(badges, i), &ba);
        const float flange_bottom =
            (sa.y1 + sa.y2) / 2.0f + tray::kSpoolFlangeRadius * lv_area_get_width(&sa) - origin_.y;
        CHECK(box_.fb - flange_bottom > tray::kSpoolFloorGap + 3);
        if (on_art)
            CHECK(std::abs((ba.x1 + ba.x2) - (sa.x1 + sa.x2)) <= 2);
        else
            CHECK(ba.x1 + ba.x2 > sa.x1 + sa.x2);
    }
    lv_area_t g;
    lv_obj_get_coords(slot_grid_, &g);
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    // The drawn box's lanes leave its foot; over the EMU's baked art they leave its edge.
    lv_obj_t* art = lv_obj_find_by_name(container_, "unit_view_art");
    if (!art || lv_obj_is_hidden(art))
        CHECK(std::abs(helix::ui::fpath::get_data(canvas)->lane_entry_offset -
                       (origin_.y + (int32_t)std::lround(box_.fb) - g.y1)) <= 1);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: the path follows the slots rebuilt in its grid before it is told",
                 "[ams][tray][ui_integration]") {
    build("passive");
    auto* path = helix::ui::fpath::get_data(lv_obj_find_by_name(panel_obj_, "path_canvas"));
    REQUIRE(path != nullptr);
    AmsDetailWidgets w = ams_detail_find_widgets(lv_obj_find_by_name(panel_obj_, "unit_detail"));
    helix::ui::WidgetRef slots[kAmsDetailMaxSlots];
    int count = (int)lv_obj_get_child_count(slot_grid_);
    for (int i = 0; i < count; ++i)
        slots[i].reset(slot(i));
    ams_detail_destroy_slots(w, slots, count);
    REQUIRE(
        ams_detail_create_slots(w, slots, kAmsDetailMaxSlots, -1, nullptr, nullptr).slot_count ==
        4);
    // The new row stands where the old one did; shift it so a stale read shows.
    lv_obj_set_style_translate_x(slot_grid_, 7, LV_PART_MAIN);
    lv_obj_update_layout(test_screen());
    for (int i = 0; i < 4; ++i) {
        lv_area_t sa;
        lv_obj_get_coords(ui_ams_slot_get_spool_container(slot(i)), &sa);
        CHECK(helix::ui::fpath::get_slot_x(path, i, 0) == (sa.x1 + sa.x2) / 2);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture, "AMS unit: a named slot's badge sits on the box front",
                 "[ams][tray][ui_integration][slot_name]") {
    build("passive");
    name_every_lane(4, "eSUN");
    check_badges_on_front(4);
}

TEST_CASE_METHOD(
    AmsTrayPanelFixture,
    "AMS unit at 5, 7 and 8 lanes: the pill stands on the box end and badges stay on the box",
    "[ams][tray][ui_integration][env_chip]") {
    for (int gates : {5, 7, 8}) {
        CAPTURE(gates);
        build("passive", gates);
        REQUIRE(lid_ == tray::LidMode::Unit);
        check_env_chip_clear(gates);
        check_badges_on_front(gates);
        panel_->on_deactivate(DeactivateReason::NavigateAway);
        panel_->clear_panel_reference();
        lv_obj_delete(panel_obj_);
        panel_obj_ = nullptr;
        panel_.reset();
        process_lvgl(10);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit at 480x272 with 8 lanes: labels in at most two rows, the whole toolhead",
                 "[ams][tray][ui_integration][stagger]") {
    helix::test::ScopedGeometry micro(480, 272);
    build("passive", 8);
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(canvas != nullptr);
    lv_obj_update_layout(test_screen());

    // Labels stand in one row or alternate between two, each centered over its own spool
    // with a short straight tick down to it, and no two in a row overlap.
    REQUIRE(lv_obj_find_by_name(panel_obj_, "labels_layer") != nullptr);
    std::vector<lv_obj_t*> labels = over_lane_labels();
    REQUIRE(labels.size() == 8);
    check_labels_over_lanes(labels);

    // The nozzle is drawn inside the canvas, not cut off by its bottom.
    lv_area_t toolhead, cc;
    REQUIRE(ui_filament_path_canvas_get_toolhead_box(canvas, &toolhead));
    lv_obj_get_coords(canvas, &cc);
    CAPTURE(toolhead.y1, toolhead.y2, cc.y1, cc.y2);
    CHECK(toolhead.y2 <= cc.y2);
    CHECK(toolhead.y1 >= cc.y1);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS panel in portrait at 272x480: diagram on top, the sidebar below it",
                 "[ams][tray][ui_integration][portrait]") {
    helix::test::ScopedGeometry portrait(272, 480);
    lv_subject_t* is_portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(is_portrait != nullptr);
    REQUIRE(lv_subject_get_int(is_portrait) == 1);
    // The app's panel area: the screen less the bottom navigation bar.
    host_ = lv_obj_create(test_screen());
    lv_obj_set_size(host_, 272, 410);
    lv_obj_set_style_pad_all(host_, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(host_, 0, LV_PART_MAIN);
    build("passive", 8);
    lv_obj_update_layout(test_screen());

    lv_obj_t* content = lv_obj_find_by_name(panel_obj_, "overlay_content");
    lv_obj_t* right = lv_obj_find_by_name(panel_obj_, "right_column");
    lv_obj_t* sidebar = lv_obj_find_by_name(panel_obj_, "ams_operation_sidebar");
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(content != nullptr);
    REQUIRE(right != nullptr);
    REQUIRE(sidebar != nullptr);
    REQUIRE(canvas != nullptr);

    // The sidebar is a full-width bottom section under the diagram.
    lv_area_t ca, ra;
    lv_obj_get_coords(content, &ca);
    lv_obj_get_coords(right, &ra);
    CHECK(ra.y1 >= ca.y2);
    CHECK(lv_area_get_width(&ra) == lv_obj_get_width(panel_obj_));
    // The tube run fills the height the sidebar leaves, the unit sized down to fit, and the
    // toolhead is drawn whole inside it; the sidebar stands at its own height below the
    // diagram, and nothing scrolls.
    lv_obj_t* path = lv_obj_find_by_name(panel_obj_, "path_container");
    REQUIRE(path != nullptr);
    CHECK(lv_obj_get_style_flex_grow(path, LV_PART_MAIN) == 1);
    CHECK(lv_obj_get_style_flex_grow(right, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_height(right) > 0);
    CHECK(lv_obj_get_scroll_bottom(panel_obj_) <= 0);
    lv_area_t toolhead, cc;
    REQUIRE(ui_filament_path_canvas_get_toolhead_box(canvas, &toolhead));
    lv_obj_get_coords(canvas, &cc);
    CHECK(toolhead.y2 <= cc.y2);
    // The loaded strip stands above the diagram with the status line at the end of its row:
    // no row of its own, so that height goes to the diagram.
    lv_obj_t* strip = lv_obj_find_by_name(panel_obj_, "current_loaded_card");
    lv_obj_t* status = lv_obj_find_by_name(panel_obj_, "status_section");
    lv_obj_t* slot_parent = lv_obj_find_by_name(panel_obj_, "portrait_summary_slot");
    REQUIRE(strip != nullptr);
    REQUIRE(status != nullptr);
    REQUIRE(slot_parent != nullptr);
    CHECK(lv_obj_get_parent(strip) == slot_parent);
    CHECK(lv_obj_get_parent(status) == strip);
    lv_area_t sa, sta, ua, slot_area;
    lv_obj_get_coords(strip, &sa);
    lv_obj_get_coords(status, &sta);
    lv_obj_get_coords(slot_parent, &slot_area);
    lv_obj_get_coords(lv_obj_find_by_name(panel_obj_, "ams_unit_card"), &ua);
    CHECK((sta.y1 >= sa.y1 && sta.y2 <= sa.y2 && sta.x1 > sa.x1));
    CHECK(sa.y2 < ua.y1);
    // The summary is the strip's one row.
    CHECK(lv_obj_get_content_height(slot_parent) == lv_area_get_height(&sa));
    // The status and the toggle keep their touch size.
    CHECK(lv_area_get_height(&sta) >= theme_manager_get_spacing("touch_target_min"));
    // The narrow strip stands as two lines at the status line's height: the lane and its
    // filament across the first, whole; the weight and the meters on the second, side by side.
    lv_obj_t* details = lv_obj_find_by_name(panel_obj_, "loaded_details");
    lv_obj_t* position = lv_obj_find_by_name(panel_obj_, "loaded_position");
    lv_obj_t* material = lv_obj_find_by_name(panel_obj_, "loaded_material");
    lv_obj_t* weight2 = lv_obj_find_by_name(panel_obj_, "loaded_weight_line2");
    REQUIRE((details && position && material && weight2));
    lv_area_t da;
    lv_obj_get_coords(details, &da);
    for (lv_obj_t* line1 : {position, material}) {
        const char* text = lv_label_get_text(line1);
        const int32_t need =
            helix::ui::text_width(text, lv_obj_get_style_text_font(line1, LV_PART_MAIN),
                                  lv_obj_get_style_text_letter_space(line1, LV_PART_MAIN));
        CAPTURE(text, need, lv_obj_get_width(line1));
        CHECK(lv_obj_get_width(line1) >= need);
    }
    std::vector<lv_area_t> line2;
    for (const char* part : {"loaded_weight_line2", "clog_meter", "buffer_mini"}) {
        lv_obj_t* m = lv_obj_find_by_name(panel_obj_, part);
        REQUIRE(m != nullptr);
        if (lv_obj_is_hidden(m))
            continue;
        lv_area_t ma;
        lv_obj_get_coords(m, &ma);
        CAPTURE(part, ma.x1, ma.x2, ma.y1, da.y2);
        CHECK(ma.y1 >= da.y2);
        for (const lv_area_t& before : line2)
            CHECK(ma.x1 > before.x2);
        line2.push_back(ma);
    }
    REQUIRE(line2.size() >= 2);
    // Both lines stand inside the strip, no taller than the status line beside them.
    CHECK(lv_obj_get_content_height(strip) == lv_obj_get_height(status));
    // The hub stands clear of every lane's number.
    {
        auto* cd = helix::ui::fpath::get_data(canvas);
        REQUIRE((cd != nullptr && cd->hits.hub_valid));
        for (int i = 0; i < 8; ++i) {
            lv_obj_t* badge = ui_ams_slot_get_status_badge(slot(i));
            if (!badge || lv_obj_is_hidden(badge))
                continue;
            lv_area_t ba;
            lv_obj_get_coords(badge, &ba);
            const lv_area_t& hub = cd->hits.hub;
            CAPTURE(i, ba.x1, ba.y1, ba.x2, ba.y2, hub.x1, hub.y1, hub.x2, hub.y2);
            CHECK_FALSE((ba.x1 <= hub.x2 && ba.x2 >= hub.x1 && ba.y1 <= hub.y2 && ba.y2 >= hub.y1));
        }
    }
    // Lane badges stay apart at eight lanes.
    lv_obj_t* badges = lv_obj_find_by_name(panel_obj_, "badge_layer");
    REQUIRE(badges != nullptr);
    REQUIRE(lv_obj_get_child_count(badges) == 8);
    for (int i = 0; i + 1 < 8; ++i) {
        CAPTURE(i);
        lv_area_t a, b;
        lv_obj_get_coords(lv_obj_get_child(badges, i), &a);
        lv_obj_get_coords(lv_obj_get_child(badges, i + 1), &b);
        CHECK(a.x2 < b.x1);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS panel in portrait at 480x800: the weight follows the position",
                 "[ams][tray][ui_integration][portrait]") {
    helix::test::ScopedGeometry portrait(480, 800);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "ui_breakpoint")) >= 3);
    host_ = lv_obj_create(test_screen());
    lv_obj_set_size(host_, 480, 730);
    lv_obj_set_style_pad_all(host_, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(host_, 0, LV_PART_MAIN);
    build("passive", 8);
    lv_obj_update_layout(test_screen());

    lv_obj_t* details = lv_obj_find_by_name(panel_obj_, "loaded_details");
    lv_obj_t* position = lv_obj_find_by_name(panel_obj_, "loaded_position");
    lv_obj_t* weight = lv_obj_find_by_name(panel_obj_, "loaded_weight");
    REQUIRE(details != nullptr);
    REQUIRE(position != nullptr);
    REQUIRE(weight != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(weight));
    lv_area_t da, pa, wa;
    lv_obj_get_coords(details, &da);
    lv_obj_get_coords(position, &pa);
    lv_obj_get_coords(weight, &wa);
    CAPTURE(da.x1, da.x2, pa.x1, pa.x2, wa.x1, wa.x2);
    // The text column is wide, so the weight sits right after the position
    // rather than at the column's far end beside the meters.
    REQUIRE(lv_area_get_width(&da) > 3 * (lv_area_get_width(&pa) + lv_area_get_width(&wa)) / 2);
    CHECK(wa.x1 > pa.x2);
    CHECK(wa.x1 - pa.x2 <= 16);
    CHECK(wa.x2 < da.x2 - lv_area_get_width(&wa));
    CHECK(wa.y1 < pa.y2);
    CHECK(wa.y2 > pa.y1);
}

TEST_CASE_METHOD(AmsTrayPanelFixture, "AMS unit: names never move a drawn unit's spools",
                 "[ams][tray][ui_integration][slot_name]") {
    build("passive");
    auto clear_name = [](int i) {
        lv_subject_t* s = AmsState::instance().get_slot_name_subject(i);
        REQUIRE(s != nullptr);
        lv_subject_set_string(s, "");
    };
    auto spool_tops = [&]() {
        lv_obj_update_layout(test_screen());
        std::vector<int32_t> tops;
        for (int i = 0; i < 4; ++i) {
            lv_obj_t* spool = lv_obj_find_by_name(slot(i), "spool_container");
            REQUIRE(spool != nullptr);
            lv_area_t a;
            lv_obj_get_coords(spool, &a);
            tops.push_back(a.y1);
        }
        return tops;
    };
    auto name_lines_shown = [&]() {
        int shown = 0;
        for (int i = 0; i < 4; ++i)
            if (!lv_obj_is_hidden(lv_obj_find_by_name(slot(i), "name_label")))
                ++shown;
        return shown;
    };
    // Over a drawn unit a label reads its material alone, so names take no line and
    // move no spool, however many lanes have one.
    name_every_lane(4, "eSUN");
    const std::vector<int32_t> all_named = spool_tops();
    CHECK(name_lines_shown() == 0);
    for (int i = 1; i < 4; ++i)
        CHECK(all_named[i] == all_named[0]);

    for (int i : {0, 2, 3})
        clear_name(i);
    process_lvgl(20);
    CHECK(spool_tops() == all_named);

    clear_name(1);
    process_lvgl(20);
    CHECK(spool_tops() == all_named);
    CHECK(name_lines_shown() == 0);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS panel in portrait: an unload's steps show under the diagram",
                 "[ams][tray][ui_integration][portrait][stepper]") {
    const int sizes[][2] = {{480, 800}, {400, 640}};
    const int size = GENERATE(0, 1);
    CAPTURE(sizes[size][0], sizes[size][1]);
    helix::test::ScopedGeometry portrait(sizes[size][0], sizes[size][1]);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "ui_is_portrait")) == 1);
    host_ = lv_obj_create(test_screen());
    lv_obj_set_size(host_, sizes[size][0], sizes[size][1] - 70);
    lv_obj_set_style_pad_all(host_, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(host_, 0, LV_PART_MAIN);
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
                 "AMS panel: a chain longer than the chip holds is published once",
                 "[ams][endless_spool][endless_chip]") {
    constexpr int kLanes = 20;
    build("off", kLanes);
    AmsBackend* backend = AmsState::instance().get_backend();
    REQUIRE(backend != nullptr);
    for (int lane = 0; lane + 1 < kLanes; ++lane) {
        REQUIRE(backend->set_endless_spool_backup(lane, lane + 1).success());
    }
    AmsState::instance().sync_from_backend();
    process_lvgl(10);
    lv_subject_t* text = AmsState::instance().get_endless_chip_text_subject();
    REQUIRE(std::string(lv_subject_get_string(text)).size() > 3);
    CHECK(std::string(lv_subject_get_string(text))
              .substr(std::string(lv_subject_get_string(text)).size() - 3) == "...");

    static int notified = 0;
    notified = 0;
    lv_observer_t* watch =
        lv_subject_add_observer(text, [](lv_observer_t*, lv_subject_t*) { ++notified; }, nullptr);
    const int on_add = notified;
    AmsState::instance().sync_from_backend();
    AmsState::instance().sync_from_backend();
    process_lvgl(10);
    CHECK(notified == on_add);
    lv_observer_delete(watch);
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
                 "AMS unit: a lane that fills or empties shows or drops its label at once",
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

    // And empty it again.
    set_lane_live(1, nullptr);
    labels = over_lane_labels();
    REQUIRE(labels.size() == 4);
    CHECK(lv_obj_is_hidden(labels[1]));
    CHECK(at::s_tray.leader_count == ticks);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: a climate reading arriving after the first layout moves nothing",
                 "[ams][tray][ui_integration][unit-art][slow]") {
    // A Box Turtle configured with a sensor is drawn enclosed from its first layout, before its
    // first reading; the reading then changes neither its drawing nor where it and its pill
    // stand.
    unit_name_ = "BoxTurtle 1";
    build("configured", 4);
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    REQUIRE((drawing && pill));
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    const bool enclosed = helix::ui::unit_reports_climate(0);
    CHECK(enclosed);
    lv_area_t art_before, art_after;
    lv_obj_get_coords(drawing, &art_before);
    // The pill has nothing to show yet; where the layout stands it is already decided.
    const auto plan_before = helix::ui::ams_tray::s_tray.env_pill;
    REQUIRE(plan_before.valid);

    static_cast<AmsBackendMock*>(AmsState::instance().get_backend())
        ->set_environment_mode("passive");
    AmsState::instance().sync_from_backend();
    panel_->refresh_slots();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing);
    CHECK(helix::ui::unit_reports_climate(0) == enclosed);
    lv_obj_get_coords(drawing, &art_after);
    CAPTURE(art_before.y1, art_after.y1, art_before.x2, art_after.x2);
    CHECK((art_after.x1 == art_before.x1 && art_after.y1 == art_before.y1 &&
           art_after.x2 == art_before.x2 && art_after.y2 == art_before.y2));
    // The reading shows the pill at the spot the first layout decided, over the unit.
    const auto plan_after = helix::ui::ams_tray::s_tray.env_pill;
    CHECK_FALSE(lv_obj_is_hidden(pill));
    CAPTURE(plan_before.left, plan_after.left, plan_before.y, plan_after.y);
    CHECK((plan_after.left == plan_before.left && plan_after.y == plan_before.y &&
           plan_after.over_unit == plan_before.over_unit &&
           plan_after.from_bottom == plan_before.from_bottom));
    CHECK(plan_after.over_unit);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: a unit with every lane empty stays below its column's top",
                 "[ams][tray][ui_integration][unit-art]") {
    // With no labels over it the drawing has nothing holding it down: the fit must keep its
    // top on screen, not only the path's foot.
    const int size = GENERATE(range(0, kHostSizes));
    host_at(size);
    unit_name_ = "BoxTurtle 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/false, /*openams=*/false,
          /*buffer=*/false, /*empty_lane=*/kAllLanesEmpty);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    // A Box Turtle has its drawing at every host size.
    REQUIRE(drawing);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    lv_obj_t* column = container_;
    while (column &&
           !(lv_obj_get_name(column) && std::string(lv_obj_get_name(column)) == "left_column"))
        column = lv_obj_get_parent(column);
    REQUIRE(column != nullptr);
    lv_area_t col, art, drawn;
    lv_obj_get_coords(column, &col);
    lv_obj_get_coords(drawing, &art);
    REQUIRE(helix::ui::unit_art_drawn_area(drawing, drawn));
    CHECK(art.y1 + drawn.y1 >= col.y1 - 2);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: lane numbers stand in one row, readable or as dots",
                 "[ams][tray][ui_integration][unit-art][lane-badges]") {
    const int size = GENERATE(range(0, kHostSizes));
    host_at(size);
    unit_name_ = "BoxTurtle 1";
    build("passive", 4);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    // A Box Turtle has its drawing at every host size.
    REQUIRE(drawing);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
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
            // A dot, small and with no number.
            ++dots;
            CHECK(lv_area_get_width(&a) <= 10);
        } else {
            // A number no smaller than it reads.
            CHECK(lv_area_get_width(&a) * 10 >= full_w * 7 - 10);
        }
    }
    // One unit is all numbers or all dots, on one row along the unit's edge: no stairstep.
    CHECK((dots == 0 || dots == 4));
    for (int i = 1; i < 3; ++i) {
        CAPTURE(i, cy[i - 1], cy[i], cy[i + 1]);
        CHECK(std::abs(cy[i + 1] - 2 * cy[i] + cy[i - 1]) <= 2);
    }
    check_badges_apart(4);
}

TEST_CASE_METHOD(AmsTrayPanelFixture, "AMS unit art: no two lane numbers overlap at any size",
                 "[ams][tray][ui_integration][unit-art][lane-badges][lane-label-live]") {
    const int unit = GENERATE(0, 1, 2); // Box Turtle, ACE, OpenAMS's AMS 2 Pro
    const int size = GENERATE(range(0, kHostSizes));
    CAPTURE(unit);
    host_at(size);
    unit_name_ = unit == 0 ? "BoxTurtle 1" : unit == 1 ? "ACE 1" : "AMS2";
    // One lane empty: it shows no label.
    build("passive", 4, /*tool_changer=*/false, /*ace=*/unit == 1, /*openams=*/unit == 2,
          /*buffer=*/unit == 2, /*empty_lane=*/1);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    check_badges_apart(4);
    lv_obj_t* empty = ui_ams_slot_get_material_label(slot(1));
    REQUIRE(empty != nullptr);
    CHECK(lv_obj_is_hidden(empty));
    // Labels, where the drawing shows any, follow the same rules as everywhere.
    std::vector<lv_obj_t*> labels = over_lane_labels();
    check_labels_over_lanes(labels);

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
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_obj_t* spool = lv_obj_find_by_name(slot(i), "lane_spool");
        REQUIRE(spool != nullptr);
        CHECK(lv_obj_get_style_opa(spool, LV_PART_MAIN) == LV_OPA_COVER);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "EMU: an empty lane's climate reading never stands over the drawing",
                 "[ams][tray][ui_integration][unit-art]") {
    // A lane's reading stands beside its label; an empty lane shows no label, so no reading.
    unit_name_ = "EMU EMU_1";
    build("passive", 2, /*tool_changer=*/false, /*ace=*/false, /*openams=*/false,
          /*buffer=*/false, /*empty_lane=*/0);
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    lv_obj_t* empty_label = ui_ams_slot_get_material_label(slot(0));
    REQUIRE(empty_label != nullptr);
    REQUIRE(lv_obj_is_hidden(empty_label));
    lv_obj_t* empty_reading = ui_ams_slot_get_lane_humidity(slot(0));
    REQUIRE(empty_reading != nullptr);
    CHECK((lv_obj_is_hidden(empty_reading) ||
           lv_obj_get_style_opa(empty_reading, LV_PART_MAIN) == LV_OPA_TRANSP));
    // The filled lane's reading, where it shows, stands on its label's row.
    lv_obj_t* label = ui_ams_slot_get_material_label(slot(1));
    lv_obj_t* reading = ui_ams_slot_get_lane_humidity(slot(1));
    REQUIRE(label != nullptr);
    REQUIRE(reading != nullptr);
    if (!lv_obj_is_hidden(reading) && lv_obj_get_style_opa(reading, LV_PART_MAIN) > 0) {
        lv_area_t la, ra;
        lv_obj_get_coords(label, &la);
        lv_obj_get_coords(reading, &ra);
        CAPTURE(la.y1, la.y2, ra.y1, ra.y2);
        CHECK(std::abs((ra.y1 + ra.y2) - (la.y1 + la.y2)) <= 2);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AMS unit view: a rail the view draws no art for keeps its pill in the row",
                 "[ams][tray][unit-art][happy_hare]") {
    // A twelve-gate ERCF has art on the overview, but the unit view stands its spools on the
    // plain rail: the pill takes its own width in the row, or it is pushed off the column.
    auto mock = std::make_unique<AmsBackendMock>(12);
    mock->set_unit_model("ERCF");
    REQUIRE(mock->start().success());
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();
    const auto info = AmsState::instance().system_info();
    REQUIRE(info);
    REQUIRE(info->units.size() == 1);
    REQUIRE(helix::ui::unit_art_available(*info, 0));
    REQUIRE_FALSE(helix::ui::ams_detail_layout::unit_view_draws_art(*info, 0, 12));
    // The unit view's row, with the pill floating in it.
    lv_obj_t* row = lv_obj_create(test_screen());
    AmsDetailWidgets w;
    w.env_indicator = lv_obj_create(row);
    lv_obj_set_size(w.env_indicator, 60, 40);
    lv_obj_set_style_margin_left(w.env_indicator, 2, LV_PART_MAIN);
    lv_obj_set_floating(w.env_indicator, true);
    ams_detail_pre_show_env_indicator(w, 0);
    CHECK(lv_obj_is_floating(w.env_indicator));
    CHECK(lv_obj_get_style_pad_right(row, LV_PART_MAIN) == 60 + 2);
    lv_obj_delete(row);
    AmsState::instance().set_backend(nullptr);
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
    if (std::abs(pitch - 28) <= 1)
        SKIP("pitch on the threshold");
    const bool narrow = pitch < 28;
    CHECK(lv_obj_is_clickable(drawing) == narrow);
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
                 "AMS unit art: a unit cut to fit its path builds its slots and flat image once",
                 "[ams][tray][ui_integration][unit-art][art-fit][2374][slow]") {
    // [slow]: the panel lays a drawn unit out at several sizes, about 200 ms.
    // An 800x480 screen leaves the AMS 2 Pro's drawing, at the size its width gives it, too
    // tall for its path: the panel lays it out at several sizes before one fits.
    host_at(1);
    unit_name_ = "AMS2";
    const int before = helix::ui::unit_art_detail::flat_images_built();
    const int slots_before = helix::ams_slots_made();
    helix::TextLogCapture log;
    build("passive", 4, /*tool_changer=*/false, /*ace=*/false, /*openams=*/true,
          /*buffer=*/true);
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE((drawing != nullptr && !lv_obj_is_hidden(drawing)));
    // The unit was cut to fit, so it was laid out at more than one size.
    REQUIRE(log.contains("drawn at"));
    // Each flat image decodes every layer, seconds on a slow board: one, at the size it shows.
    CHECK(helix::ui::unit_art_detail::flat_images_built() - before == 1);
    // Each slot builds its widgets and spool, most of a second for four on a slow board: one
    // slot a lane, standing at the size the unit was cut to.
    CHECK(helix::ams_slots_made() - slots_before == 4);
    const int32_t width = lv_obj_get_content_width(lv_obj_get_parent(slot_grid_));
    CHECK(lv_obj_get_width(slot(0)) == helix::ui::ams_detail_spool_size(width, 4));
    std::vector<int32_t> tops;
    CHECK(helix::ui::unit_art_column_tops(drawing, tops)); // the image is at its shown size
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
    // The hub stands clear of every lane's number: under each badge, the top edge of its face,
    // which runs at the bus's slope down from the box's high corner.
    auto* cd = helix::ui::fpath::get_data(canvas);
    REQUIRE((cd != nullptr && cd->hits.hub_valid));
    const auto frame = helix::ui::fpath::compute_linear_hub_frame(
        *cd, helix::ui::fpath::compute_base_geometry(canvas, cd));
    REQUIRE(frame.hub_face);
    const float hub_slope = frame.hub_face->slope;
    const lv_area_t& hub = cd->hits.hub;
    const auto face_top = [&](int32_t x) {
        const int32_t high_x = hub_slope > 0.0f ? hub.x1 : hub.x2;
        return (float)hub.y1 + hub_slope * (float)(x - high_x);
    };
    for (int i = 0; i < 4; ++i) {
        lv_obj_t* badge = ui_ams_slot_get_status_badge(slot(i));
        if (!badge || lv_obj_is_hidden(badge))
            continue;
        lv_area_t ba;
        lv_obj_get_coords(badge, &ba);
        const int32_t x1 = LV_MAX(ba.x1, hub.x1);
        const int32_t x2 = LV_MIN(ba.x2, hub.x2);
        if (x1 > x2)
            continue;
        const float top = std::min(face_top(x1), face_top(x2));
        CAPTURE(i, ba.y2, ba.x1, ba.x2, hub.x1, hub.x2, hub.y1, hub_slope, top);
        CHECK((float)ba.y2 < top);
    }
    if (!smallest)
        return;
    // A unit cut to fit keeps that size when a wider row is sized (the overview sizes its hub
    // for its widest unit) and the path is set up again, so its next layout starts there.
    lv_obj_t* slot_area = lv_obj_get_parent(slot_grid_);
    const int32_t width = lv_obj_get_content_width(slot_area);
    const auto shown = (int32_t)helix::ui::ams_tray::s_tray.spool_size;
    REQUIRE(helix::ui::ams_detail_spool_size(width, 4) == shown);
    int wider = 5;
    while (wider < 16 && helix::ui::ams_detail_spool_size(width, wider) / 2 >= shown)
        ++wider;
    CAPTURE(width, shown, wider);
    REQUIRE(wider < 16);
    (void)helix::ui::ams_detail_slot_layout(width, wider);
    CHECK_FALSE(ams_detail_setup_path_canvas(canvas, slot_grid_, -1));
    CHECK(helix::ui::ams_detail_spool_size(width, 4) == shown);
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

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: the path fills the height below the unit, the head near its bottom",
                 "[ams][tray][ui_integration][full-height]") {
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

/// Where the unit and its path stand: the card's top, the lanes' top and the canvas's
/// top and bottom.
std::array<int32_t, 4> diagram_place(lv_obj_t* panel) {
    lv_obj_update_layout(lv_obj_get_screen(panel));
    std::array<int32_t, 4> at{};
    lv_area_t a;
    lv_obj_get_coords(lv_obj_find_by_name(panel, "ams_unit_card"), &a);
    at[0] = a.y1;
    lv_obj_get_coords(lv_obj_find_by_name(panel, "slot_grid"), &a);
    at[1] = a.y1;
    lv_obj_get_coords(lv_obj_find_by_name(panel, "path_canvas"), &a);
    at[2] = a.y1;
    at[3] = a.y2;
    return at;
}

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
                 "AMS unit: the diagram stands still whatever Endless Spool says",
                 "[ams][tray][ui_integration][full-height][endless_chip]") {
    using helix::printer::EndlessSpoolStatusKind;
    const bool small = GENERATE(false, true);
    CAPTURE(small);
    helix::test::ScopedGeometry scoped(small ? 480 : 800, small ? 272 : 480);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    AmsBackend* backend = AmsState::instance().get_backend();
    REQUIRE(backend != nullptr);
    lv_obj_t* chip = lv_obj_find_by_name(panel_obj_, "endless_chip");
    REQUIRE(chip != nullptr);
    const auto settle = [&] {
        process_lvgl(10);
        panel_->refresh_slots();
        process_lvgl(20);
    };

    // Endless Spool on with nothing paired: no chip.
    AmsState::instance().sync_from_backend();
    settle();
    REQUIRE(lv_obj_is_hidden(chip));
    const auto quiet = diagram_place(panel_obj_);

    // A backup between two lanes, from the backend.
    REQUIRE(backend->set_endless_spool_backup(0, 1).success());
    AmsState::instance().sync_from_backend();
    settle();
    REQUIRE_FALSE(lv_obj_is_hidden(chip));
    CHECK(diagram_place(panel_obj_) == quiet);
    REQUIRE(backend->set_endless_spool_backup(0, -1).success());

    publish_endless(EndlessSpoolStatusKind::OnWithoutBackup,
                    "Endless Spool is on, loaded spool has no backup");
    settle();
    REQUIRE_FALSE(lv_obj_is_hidden(chip));
    CHECK(diagram_place(panel_obj_) == quiet);

    publish_endless(EndlessSpoolStatusKind::Off,
                    "Will not switch spools on runout\nThe printer's firmware chooses where to "
                    "switch on runout");
    settle();
    REQUIRE_FALSE(lv_obj_is_hidden(chip));
    CHECK(diagram_place(panel_obj_) == quiet);
}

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
    int32_t band_minus_start[4] = {};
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
        band_minus_start[i] = band - start;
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
        CHECK(drawn.x1 - mark.x2 <= 2 * theme_manager_get_spacing("space_xxs") + 1);
        CHECK(drawn.x1 > aa.x1 + outlet.x);
        CHECK(std::abs((drawn.y1 + drawn.y2) - (mark.y1 + mark.y2)) <= 2);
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
    for (int i = 1; i < 4; ++i)
        CHECK(band_minus_start[i] == band_minus_start[0]);
    CHECK(band_minus_start[0] > 0);
    // The canvas reaches up to every lane's start.
    lv_area_t canvas_area;
    lv_obj_get_coords(lv_obj_find_by_name(panel_obj_, "path_canvas"), &canvas_area);
    for (int i = 0; i < 4; ++i) {
        int32_t start = 0;
        REQUIRE(ui_filament_path_canvas_get_lane_rows(
            lv_obj_find_by_name(panel_obj_, "path_canvas"), i, &start, nullptr));
        CHECK(start >= canvas_area.y1);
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
    // The drawing's foot stands on the unit row's bottom edge; the path's lane entry is the
    // lowest of the lanes' starts on the slanted edge.
    lv_area_t drawn, g, cc;
    REQUIRE(helix::ui::unit_art_drawn_area(art, drawn));
    lv_obj_get_coords(slot_grid_, &g);
    lv_obj_get_coords(container_, &cc);
    CHECK(aa.y1 + drawn.y2 == cc.y2);
    int32_t lowest_start = INT32_MIN;
    for (int i = 0; i < 4; ++i) {
        int32_t start = 0;
        REQUIRE(ui_filament_path_canvas_get_lane_rows(
            lv_obj_find_by_name(panel_obj_, "path_canvas"), i, &start, nullptr));
        lowest_start = std::max(lowest_start, start);
    }
    CHECK(path->lane_entry_offset + g.y1 == lowest_start);
    // The readout stands over the drawing where it has the room: right of the labels over the
    // unit, above the unit in its own columns, whole inside what shows of the view.
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    REQUIRE(pill != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(pill));
    lv_area_t pa, view;
    lv_obj_get_coords(pill, &pa);
    REQUIRE(helix::ui::ams_detail_layout::shown_area(lv_obj_get_parent(pill), view));
    CAPTURE(pa.x1, pa.y1, pa.x2, pa.y2, view.x1, view.y1, view.x2, view.y2);
    CHECK((pa.x1 >= view.x1 && pa.x2 <= view.x2 && pa.y1 >= view.y1 && pa.y2 <= view.y2));
    std::vector<int32_t> tops;
    REQUIRE(helix::ui::unit_art_column_tops(art, tops));
    int32_t unit_top = INT32_MAX;
    for (int32_t x = std::max(pa.x1, aa.x1);
         x <= std::min<int32_t>(pa.x2, aa.x1 + (int32_t)tops.size() - 1); ++x)
        if (tops[(size_t)(x - aa.x1)] >= 0)
            unit_top = std::min(unit_top, aa.y1 + tops[(size_t)(x - aa.x1)]);
    REQUIRE(unit_top != INT32_MAX);
    CHECK(pa.y2 < unit_top);
    int32_t labels_end = INT32_MIN;
    lv_obj_t* labels = lv_obj_find_by_name(panel_obj_, "labels_layer");
    REQUIRE(labels != nullptr);
    for (uint32_t i = 0; i < lv_obj_get_child_count(labels); ++i) {
        lv_obj_t* l = lv_obj_get_child(labels, (int32_t)i);
        if (lv_obj_is_hidden(l) || !lv_obj_check_type(l, &lv_label_class))
            continue;
        lv_area_t la;
        lv_obj_get_coords(l, &la);
        const int32_t text = helix::ui::text_width(lv_label_get_text(l),
                                                   lv_obj_get_style_text_font(l, LV_PART_MAIN));
        labels_end = std::max(labels_end, (la.x1 + la.x2) / 2 + text / 2);
    }
    REQUIRE(labels_end != INT32_MIN);
    CHECK(pa.x1 > labels_end);
    // The bypass spool far below it, its label coming and going, leaves it where it is.
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    lv_obj_t* material = lv_obj_find_by_name(lv_obj_get_parent(canvas), "bypass_material_label");
    REQUIRE(material != nullptr);
    lv_label_set_text(material, "PLA");
    lv_obj_set_hidden(material, false);
    helix::ui::ams_detail_keep_env_pill_clear(canvas);
    lv_obj_update_layout(test_screen());
    lv_area_t after;
    lv_obj_get_coords(pill, &after);
    CHECK((after.x1 == pa.x1 && after.y1 == pa.y1));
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
                 "AMS unit view: the environment pill stands right-justified in the labels' row, "
                 "one label or four",
                 "[ams][tray][ui_integration][no-jump][slow]") {
    // 800x480 and 480x272, the sizes with room in the row over an ACE for it.
    const int size = GENERATE(1, 3);
    CAPTURE(size);
    host_at(size);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    REQUIRE(pill != nullptr);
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
    // One label: lane 0's, the others bare bays with nothing known about a spool.
    set_lane_live(0, "PLA");
    auto* mock = static_cast<AmsBackendMock*>(AmsState::instance().get_backend());
    REQUIRE(mock != nullptr);
    for (int i = 1; i < 4; ++i)
        mock->force_slot_cleared(i);
    const lv_area_t one = settle();
    lv_area_t view;
    REQUIRE(helix::ui::ams_detail_layout::shown_area(lv_obj_get_parent(pill), view));
    const int32_t gap = theme_manager_get_spacing("space_xs");
    CAPTURE(one.x1, one.y1, one.x2, one.y2, view.x2, gap);
    CHECK(one.x2 == view.x2 - gap);
    for (int i = 1; i < 4; ++i)
        set_lane_live(i, "PETG");
    const lv_area_t four = settle();
    CAPTURE(four.x1, four.y1);
    CHECK((four.x1 == one.x1 && four.y1 == one.y1 && four.x2 == one.x2 && four.y2 == one.y2));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "The room kept over a unit for its labels starts over on another screen",
                 "[ams][tray][no-jump]") {
    using helix::ui::ams_detail_layout::LabelRowMemory;
    using helix::ui::ams_detail_layout::reserved_labels_top;
    LabelRowMemory memory;
    int32_t compact = 0, gap = 0;
    {
        // Two rows of 22 px kept at 800x480, as a long material's labels take there.
        helix::test::ScopedGeometry wide(800, 480);
        reserved_labels_top(memory, 0, 4, 200, 2, 22);
    }
    {
        // The same unit at 480x272 keeps its own rows, 15 px tall, not the 800's.
        helix::test::ScopedGeometry small(480, 272);
        compact = reserved_labels_top(memory, 0, 4, 200, 1, 15);
        gap = theme_manager_get_spacing("space_xxs");
    }
    CHECK(compact == 200 - 2 * 15 - gap + 1);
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

TEST_CASE("The room kept over a unit for its labels holds every row it has needed",
          "[ams][tray][no-jump]") {
    using helix::ui::ams_detail_layout::LabelRowMemory;
    using helix::ui::ams_detail_layout::reserved_labels_top;
    LabelRowMemory memory;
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
}

TEST_CASE_METHOD(
    AmsTrayPanelFixture,
    "AMS sidebar: in portrait the status line keeps its height as Cancel comes and goes",
    "[ams][tray][ui_integration][no-jump]") {
    host_at(0); // 320x480, portrait
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    lv_obj_t* status = lv_obj_find_by_name(panel_obj_, "status_section");
    REQUIRE(status != nullptr);
    lv_subject_t* cancel = lv_xml_get_subject(nullptr, "ams_sidebar_cancel_shown");
    REQUIRE(cancel != nullptr);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "ui_is_portrait")) == 1);
    lv_subject_t* action = lv_xml_get_subject(nullptr, "ams_action");
    REQUIRE(action != nullptr);
    // An operation running shows Cancel on the status line, the Bypass toggle gone from it.
    const auto height = [&](int shown) {
        lv_subject_set_int(action, shown ? static_cast<int>(helix::AmsAction::LOADING) : 0);
        lv_subject_set_int(cancel, shown);
        process_lvgl(20);
        lv_obj_update_layout(test_screen());
        return lv_obj_get_height(status);
    };
    const int32_t without = height(0);
    const int32_t with = height(1);
    CAPTURE(without, with);
    CHECK(with == without);
    lv_subject_set_int(cancel, 0);
    lv_subject_set_int(action, 0);
}

TEST_CASE_METHOD(
    AmsTrayPanelFixture,
    "AMS unit art: a pill at the drawing's foot rises clear of the bypass spool and its "
    "label",
    "[ams][tray][ui_integration][unit-art][bypass][slow]") {
    const int size = GENERATE(range(0, kHostSizes));
    CAPTURE(size);
    host_at(size);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    REQUIRE(AmsState::instance().get_backend()->enable_bypass().success());
    AmsState::instance().sync_from_backend();
    process_lvgl(50);
    panel_->refresh_slots();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    lv_obj_t* canvas = lv_obj_find_by_name(panel_obj_, "path_canvas");
    REQUIRE(pill != nullptr);
    REQUIRE(canvas != nullptr);
    const int32_t gap = theme_manager_get_spacing("space_xs");
    lv_obj_t* material = lv_obj_find_by_name(lv_obj_get_parent(canvas), "bypass_material_label");
    REQUIRE(material != nullptr);
    for (const bool labelled : {false, true}) {
        CAPTURE(labelled);
        lv_label_set_text(material, "PLA");
        lv_obj_set_hidden(material, !labelled);
        helix::ui::ams_detail_keep_env_pill_clear(canvas);
        lv_obj_update_layout(test_screen());
        lv_area_t pa, spool;
        lv_obj_get_coords(pill, &pa);
        if (lv_obj_is_hidden(pill) ||
            !helix::ui::bypass_spool_area(lv_obj_get_parent(canvas),
                                          helix::ui::BypassSpoolArea::Drawn, &spool))
            continue;
        CAPTURE(pa.x1, pa.y1, pa.x2, pa.y2, spool.x1, spool.y1, spool.x2, spool.y2);
        const bool beside = pa.x2 + gap < spool.x1 || spool.x2 + gap < pa.x1;
        const bool above = pa.y2 < spool.y1;
        // Over the spool's columns it stands a gap above it, label and all, or wholly below.
        if (!beside && above)
            CHECK(pa.y2 + gap <= spool.y1);
        CHECK((beside || above || pa.y1 > spool.y2));
    }
    lv_obj_set_hidden(material, true);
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
    // The landscape screens: a portrait column scrolls in its viewport as the sidebar under it
    // grows.
    const int size = GENERATE(1, 2, 3);
    CAPTURE(size);
    host_at(size);
    unit_name_ = "ACE 1";
    const bool buffer = GENERATE(false, true);
    CAPTURE(buffer);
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
                 "AMS unit: a lane renamed to a longer material lays its labels out again",
                 "[ams][tray][ui_integration][over-lane][lane-label-live]") {
    const bool art = GENERATE(false, true);
    CAPTURE(art);
    if (art)
        unit_name_ = "BoxTurtle 1";
    build("passive", 4);
    for (int i = 0; i < 4; ++i)
        set_lane_live(i, "PLA");
    panel_->refresh_slots();
    process_lvgl(20);
    // Only the material changes: same color, same fill, the lane still loaded.
    set_lane_live(1, "PETG-CF");
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    const std::vector<lv_obj_t*> labels = over_lane_labels();
    REQUIRE(labels.size() == 4);
    CHECK(std::string(lv_label_get_text(labels[1])) == "PETG-CF");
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

    // A pill the layout moves while it is hidden stands in its new place when it shows again,
    // with no size change to place it.
    lv_obj_set_hidden(pill, true);
    plan.y -= 30;
    helix::ui::ams_detail_layout::update_env_pill();
    lv_obj_set_hidden(pill, false);
    lv_obj_update_layout(test_screen());
    lv_area_t shown, placed;
    lv_obj_get_coords(pill, &shown);
    helix::ui::ams_detail_layout::update_env_pill();
    lv_obj_update_layout(test_screen());
    lv_obj_get_coords(pill, &placed);
    CHECK((shown.x1 == placed.x1 && shown.y1 == placed.y1));
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: on a compact screen, shortened labels still tell their lanes apart",
                 "[ams][tray][ui_integration][over-lane][short-label][slow]") {
    // "PLA", "Silk PLA" and "PLA+" all reduce to "PLA": too crowded for whole names, each reads
    // what sets it apart, and the same filament twice reads alike.
    helix::test::ScopedGeometry geometry(480, 272);
    const char* names[4] = {"PLA", "Silk PLA", "PLA+", "Silk PLA"};
    build("passive", 4);
    for (int i = 0; i < 4; ++i)
        set_lane_live(i, names[i]);
    panel_->refresh_slots();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    const std::vector<lv_obj_t*> labels = over_lane_labels();
    REQUIRE(labels.size() == 4);
    std::string text[4];
    for (int i = 0; i < 4; ++i)
        text[i] = lv_label_get_text(labels[(size_t)i]);
    CAPTURE(text[0], text[1], text[2], text[3]);
    // Short here: the whole names take more than the row.
    REQUIRE(text[1] != "Silk PLA");
    CHECK(text[0] != text[1]);
    CHECK(text[0] != text[2]);
    CHECK(text[1] != text[2]);
    CHECK(text[1] == text[3]);
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit: on a compact screen, labels too crowded for whole names read the "
                 "base material",
                 "[ams][tray][ui_integration][over-lane][short-label]") {
    // At 480x272 twelve "Silk PLA" lanes fit no row; four take two rows whole and one row as
    // "PLA", which the unit's height wants more; two collide centered over their lanes, so
    // they too read "PLA" in one row. 800x480 keeps whole names. A filled grade keeps its
    // filler: "PLA-CF" reads "PLA-CF" short too.
    struct Case {
        int32_t w, h;
        int lanes;
        bool short_form;
        const char* material = "Silk PLA";
        const char* short_text = "PLA";
    };
    const Case c =
        GENERATE(Case{480, 272, 12, true}, Case{480, 272, 4, true}, Case{480, 272, 2, true},
                 Case{800, 480, 12, false}, Case{480, 272, 4, true, "Silk PLA-CF", "PLA-CF"});
    CAPTURE(c.w, c.h, c.lanes);
    helix::test::ScopedGeometry geometry(c.w, c.h);
    build("passive", c.lanes);
    for (int i = 0; i < c.lanes; ++i)
        set_lane_live(i, c.material);
    panel_->refresh_slots();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());

    const std::vector<lv_obj_t*> labels = over_lane_labels();
    REQUIRE((int)labels.size() == c.lanes);
    int shown = 0;
    int32_t row_y = -1;
    for (int i = 0; i < c.lanes; ++i) {
        CAPTURE(i);
        // The lane card's text stays the whole name.
        CHECK(ui_ams_slot_get_material_text(slot(i), false) == c.material);
        if (lv_obj_is_hidden(labels[(size_t)i]))
            continue;
        ++shown;
        const std::string text = lv_label_get_text(labels[(size_t)i]);
        CAPTURE(text);
        if (c.short_form)
            CHECK(text == c.short_text);
        else
            CHECK(text.rfind("Si", 0) == 0); // whole, or cut to its room
        if (c.lanes <= 4) {
            // One row: every label stands at the same height.
            lv_area_t a;
            lv_obj_get_coords(labels[(size_t)i], &a);
            if (row_y < 0)
                row_y = a.y1;
            CHECK(a.y1 == row_y);
        }
    }
    CHECK(shown > 0);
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
    "AMS unit art: a hidden bypass spool is placed all the same, for the pill to clear",
    "[ams][tray][ui_integration][unit-art][bypass]") {
    host_at(1);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    REQUIRE(AmsState::instance().get_backend()->enable_bypass().success());
    AmsState::instance().sync_from_backend();
    process_lvgl(50);
    panel_->refresh_slots();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    lv_obj_t* box = lv_obj_find_by_name(panel_obj_, "bypass_spool_box");
    REQUIRE(box != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(box));
    lv_area_t shown;
    lv_obj_get_coords(box, &shown);

    // Hidden and moved away, it comes back to the spot it holds when shown.
    lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(box, 0, 0);
    lv_obj_update_layout(test_screen());
    lv_area_t away;
    lv_obj_get_coords(box, &away);
    REQUIRE((away.x1 != shown.x1 || away.y1 != shown.y1));
    helix::AmsPanelTestAccess::place_bypass(*panel_);
    process_lvgl(20);
    lv_obj_update_layout(test_screen());
    lv_area_t placed;
    lv_obj_get_coords(box, &placed);
    CHECK(lv_obj_is_hidden(box));
    CHECK((placed.x1 == shown.x1 && placed.y1 == shown.y1));
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: placing the bypass spool again with nothing changed keeps its spot",
                 "[ams][tray][ui_integration][unit-art][bypass]") {
    const int size = GENERATE(range(0, kHostSizes));
    host_at(size);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    REQUIRE(AmsState::instance().get_backend()->enable_bypass().success());
    AmsState::instance().sync_from_backend();
    process_lvgl(50);
    lv_obj_update_layout(test_screen());
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    auto& w = helix::AmsPanelTestAccess::bypass(*panel_);
    REQUIRE(w.valid());
    lv_obj_t* path = helix::AmsPanelTestAccess::path_canvas(*panel_);
    const auto* d = helix::ui::fpath::get_data(path);
    helix::AmsPanelTestAccess::place_bypass(*panel_);
    lv_obj_update_layout(test_screen());
    lv_area_t first;
    lv_obj_get_coords(w.box, &first);
    const int32_t cx = d->bypass_spool_cx, spool = d->bypass_spool_size;
    const bool side = d->bypass_side_entry;
    for (int i = 0; i < 3; ++i) {
        helix::AmsPanelTestAccess::place_bypass(*panel_);
        process_lvgl(10);
        lv_obj_update_layout(test_screen());
        lv_area_t now;
        lv_obj_get_coords(w.box, &now);
        CAPTURE(size, i, first.x1, first.y1, first.x2, now.x1, now.y1, now.x2);
        CHECK(
            (now.x1 == first.x1 && now.y1 == first.y1 && now.x2 == first.x2 && now.y2 == first.y2));
        CHECK(d->bypass_spool_cx == cx);
        CHECK(d->bypass_spool_size == spool);
        CHECK(d->bypass_side_entry == side);
    }
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: a bypass that appears with the panel open stands on its merge line",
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
    // Placed again from nothing, it stands where it appeared.
    helix::AmsPanelTestAccess::place_bypass(*panel_);
    lv_obj_update_layout(test_screen());
    lv_area_t placed;
    lv_obj_get_coords(w.box, &placed);
    CAPTURE(size, appeared.x1, appeared.y1, placed.x1, placed.y1);
    CHECK((placed.x1 == appeared.x1 && placed.y1 == appeared.y1 && placed.x2 == appeared.x2));
}

TEST_CASE_METHOD(AmsTrayPanelFixture,
                 "AMS unit art: a bypass tube into the spool's side runs up to its drawn rim",
                 "[ams][tray][ui_integration][unit-art][bypass]") {
    // A six-lane Box Turtle fills a panel this narrow, so no lane-sized card fits beside it
    // and the spool stands below it, across the merge line.
    const auto dims = GENERATE(std::array<int32_t, 4>{800, 480, 520, 400},
                               std::array<int32_t, 4>{1024, 600, 600, 500});
    host_sized(dims[0], dims[1], dims[2], dims[3]);
    unit_name_ = "BoxTurtle 1";
    build("passive", 6, /*tool_changer=*/false, /*ace=*/false, /*openams=*/false,
          /*buffer=*/false, /*empty_lane=*/kAllLanesEmpty);
    REQUIRE(AmsState::instance().get_backend()->enable_bypass().success());
    AmsState::instance().sync_from_backend();
    panel_->refresh_slots();
    for (int i = 0; i < 4; ++i) {
        process_lvgl(30);
        lv_obj_update_layout(test_screen());
    }
    auto& w = helix::AmsPanelTestAccess::bypass(*panel_);
    lv_obj_t* path = helix::AmsPanelTestAccess::path_canvas(*panel_);
    const auto* d = helix::ui::fpath::get_data(path);
    REQUIRE(w.valid());
    REQUIRE(d->bypass_side_entry);
    int32_t merge_y = 0;
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(path, nullptr, &merge_y));

    // The card is placed from the row the tube is drawn along, and stands across it clear of
    // its rounded corners.
    {
        using namespace helix::ui::fpath;
        const BaseGeometry g = compute_base_geometry(path, d);
        const LinearHubFrame f = compute_linear_hub_frame(*d, g);
        static PathPlan plan;
        plan_linear_hub(f, *d, g, plan);
        REQUIRE(plan.bypass_route >= 0);
        const float tube_y = plan.routes[plan.bypass_route].path.segs[0].p0.y;
        lv_area_t c;
        lv_obj_get_coords(w.box, &c);
        const int32_t clear = theme_manager_get_spacing("border_radius");
        CAPTURE(c.y1, c.y2, merge_y, tube_y, clear);
        CHECK((float)merge_y == Catch::Approx(tube_y).margin(0.5));
        CHECK((c.y1 + clear <= merge_y && merge_y <= c.y2 - clear));
    }
    // The spool's drawn rim across the tube's rows.
    lv_area_t sc, card;
    lv_obj_get_coords(w.spool_canvas, &sc);
    lv_obj_get_coords(w.box, &card);
    const int32_t half = (helix::ui::filament_path_tube_width(path) + 1) / 2;
    const int32_t edge =
        helix::ui::spool_canvas_silhouette_edge(w.spool_canvas, helix::ui::SilhouetteSide::Left,
                                                merge_y - half - sc.y1, merge_y + half - sc.y1);
    REQUIRE(edge >= 0);
    const int32_t rim = sc.x1 + edge;

    // The tube as painted once the canvas has settled at its size: its last covered pixel in
    // its rows, right of the hub.
    for (int i = 0; i < 4; ++i) {
        process_lvgl(60);
        lv_obj_update_layout(test_screen());
    }
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(path, nullptr, &merge_y));
    const lv_draw_buf_t* buf = d->layers.overlay_buf;
    REQUIRE(buf);
    lv_area_t pc;
    lv_obj_get_coords(path, &pc);
    const int32_t bx = d->layers.painted_x;
    const int32_t by = pc.y2 - (int32_t)buf->header.h + 1;
    int32_t tube_right = INT32_MIN;
    for (int32_t y = merge_y - half; y <= merge_y + half; ++y) {
        for (int32_t x = card.x2; x >= card.x1 - 40 && x > tube_right; --x) {
            if (x - bx < 0 || x - bx >= (int32_t)buf->header.w || y - by < 0 ||
                y - by >= (int32_t)buf->header.h)
                continue;
            const auto* px = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, x - bx, y - by));
            if (px[3] > 0) {
                tube_right = x;
                break;
            }
        }
    }
    CAPTURE(rim, tube_right, card.x1, merge_y, half);
    REQUIRE(tube_right != INT32_MIN);
    CHECK(tube_right < rim);
    CHECK(rim - tube_right <= 3);
}

TEST_CASE_METHOD(
    AmsTrayPanelFixture,
    "AMS unit art: a bypass spool that leaves the path gives the canvas its default spot",
    "[ams][tray][ui_integration][unit-art][bypass]") {
    host_at(1);
    unit_name_ = "ACE 1";
    build("passive", 4, /*tool_changer=*/false, /*ace=*/true);
    REQUIRE(AmsState::instance().get_backend()->enable_bypass().success());
    AmsState::instance().sync_from_backend();
    process_lvgl(50);
    lv_obj_t* drawing = lv_obj_find_by_name(container_, "unit_view_art");
    REQUIRE(drawing != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(drawing));
    auto& w = helix::AmsPanelTestAccess::bypass(*panel_);
    const auto* d = helix::ui::fpath::get_data(helix::AmsPanelTestAccess::path_canvas(*panel_));
    helix::AmsPanelTestAccess::sync_bypass(*panel_);
    REQUIRE_FALSE(lv_obj_is_hidden(w.box));
    // Placed beside the drawn unit, the spool stands at its own spot, larger than the token.
    REQUIRE(d->bypass_spool_size > 0);

    // The node leaves the path (no system to feed it), and the panel hides the spool.
    AmsState::instance().set_backend(nullptr);
    helix::AmsPanelTestAccess::sync_bypass(*panel_);
    REQUIRE(lv_obj_is_hidden(w.box));
    CHECK(d->bypass_spool_cx == -1);
    CHECK(d->bypass_spool_size == 0);
    CHECK_FALSE(d->bypass_side_entry);
}
