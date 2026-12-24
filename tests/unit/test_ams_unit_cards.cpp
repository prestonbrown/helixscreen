// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_slot.h"
#include "ui_ams_slot_layout.h"
#include "ui_panel_ams_overview.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_tray_shell_draw.h"
#include "ams_types.h"
#include "ams_unit_pages.h"
#include "ams_unit_shell.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "theme_manager.h"

#include <lvgl/lvgl.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct UnitShape {
    bool connected;
    bool absent;
};

class ConnectionMock : public AmsBackendMock {
  public:
    ConnectionMock(std::vector<UnitShape> shapes, std::string type_name)
        : AmsBackendMock(static_cast<int>(shapes.size()) * 4), shapes_(std::move(shapes)),
          type_name_(std::move(type_name)) {}

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        if (!type_name_.empty()) {
            info.type_name = type_name_;
        }
        info.units.clear();
        for (size_t u = 0; u < shapes_.size(); ++u) {
            AmsUnit unit;
            unit.unit_index = static_cast<int>(u);
            // Unit 0 is named the way AFC names an OpenAMS unit, so its logo is color art.
            unit.name = u == 0 ? "OpenAMS AMS_1" : "conn_unit_" + std::to_string(u);
            unit.slot_count = 4;
            unit.first_slot_global_index = static_cast<int>(u) * 4;
            unit.connected = shapes_[u].connected;
            unit.absent = shapes_[u].absent;
            for (int s = 0; s < 4; ++s) {
                SlotInfo slot;
                slot.slot_index = s;
                slot.global_index = unit.first_slot_global_index + s;
                unit.slots.push_back(slot);
            }
            info.units.push_back(unit);
        }
        info.total_slots = static_cast<int>(shapes_.size()) * 4;
        return info;
    }

  private:
    std::vector<UnitShape> shapes_;
    std::string type_name_;
};

/// @p type_name replaces the system's type name when not empty.
void install(std::vector<UnitShape> shapes, std::string type_name = {}) {
    AmsState::instance().deinit_subjects();
    auto mock = std::make_unique<ConnectionMock>(std::move(shapes), std::move(type_name));
    REQUIRE(mock->start().success());
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(AmsState::instance().get_backend()->get_system_info().units.size() >= 2);
}

int subject_int(const std::string& name) {
    lv_subject_t* subj = lv_xml_get_subject(nullptr, name.c_str());
    REQUIRE(subj != nullptr);
    return lv_subject_get_int(subj);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "An offline unit reads disconnected on subjects and its card",
                 "[ams][disconnected]") {
    // Unit 2 is an absent placeholder: it has its own "Not connected" state.
    install({{true, false}, {false, false}, {false, true}});

    CHECK(subject_int(AmsState::unit_disconnected_subject_name(0)) == 0);
    CHECK(subject_int(AmsState::unit_disconnected_subject_name(1)) == 1);
    CHECK(subject_int(AmsState::unit_disconnected_subject_name(2)) == 0);
    CHECK(subject_int("ams_all_units_disconnected") == 0);

    for (auto [viewed, disconnected] : {std::pair{1, 1}, std::pair{0, 0}, std::pair{-1, 0}}) {
        AmsState::instance().set_viewed_unit(viewed);
        CHECK(subject_int("ams_viewed_unit_disconnected") == disconnected);
    }

    // The offline card fades its contents, stays tappable and shows its chip at full
    // contrast; the connected one does neither.
    for (int unit : {1, 0}) {
        CAPTURE(unit);
        const bool offline = unit == 1;
        const std::string absent = AmsState::unit_absent_subject_name(unit);
        const std::string disc = AmsState::unit_disconnected_subject_name(unit);
        const char* attrs[] = {"absent",     absent.c_str(), "disconnected",
                               disc.c_str(), nullptr,        nullptr};
        auto* card = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_unit_card", attrs));
        REQUIRE(card != nullptr);
        CHECK_FALSE(lv_obj_has_state(card, LV_STATE_DISABLED));
        CHECK(lv_obj_get_style_opa(card, LV_PART_MAIN) == LV_OPA_COVER);
        lv_obj_t* bars = lv_obj_find_by_name(card, "bars_container");
        lv_obj_t* chip = lv_obj_find_by_name(card, "unit_disconnected_chip");
        REQUIRE(bars != nullptr);
        REQUIRE(chip != nullptr);
        CHECK((lv_obj_get_style_opa(bars, LV_PART_MAIN) < LV_OPA_COVER) == offline);
        CHECK(lv_obj_is_hidden(chip) != offline);
        if (offline) {
            lv_obj_t* header = lv_obj_find_by_name(card, "unit_header");
            REQUIRE(header != nullptr);
            CHECK(lv_obj_get_style_opa(header, LV_PART_MAIN) < LV_OPA_COVER);
            CHECK(lv_obj_get_style_opa(chip, LV_PART_MAIN) == LV_OPA_COVER);
            CHECK(lv_obj_get_style_opa(lv_obj_get_parent(chip), LV_PART_MAIN) == LV_OPA_COVER);
            lv_obj_t* count = lv_obj_find_by_name(card, "slot_count");
            REQUIRE(count != nullptr);
            CHECK(lv_obj_is_hidden(count));
        }
        lv_obj_delete(card);
    }

    // Every present unit offline is the whole system offline.
    install({{false, false}, {false, true}});
    CHECK(subject_int("ams_all_units_disconnected") == 1);
}

// A unit card gives its width to the lane bars first; the environment readout takes one
// line under them only when it fits.

using helix::ui::CardEnvironment;
using helix::ui::decide_unit_card_fit;

namespace {
// The overview's bar floor and gap at the 800x480 breakpoint.
constexpr int32_t kMinBar = 6;
constexpr int32_t kGap = 3;
} // namespace

TEST_CASE("Unit card fit: bars first, then the environment line only if it fits",
          "[ams_overview][card_fit]") {
    struct Row {
        int32_t width, lanes, readout;
        int bars;
        CardEnvironment environment;
    };
    using Env = CardEnvironment;
    // 89 px holds (89 + 3) / 9 = 10 bars of 6 px with 3 px gaps.
    const Row rows[] = {
        {89, 4, 0, 4, Env::None},
        {89, 11, 0, 10, Env::None},
        {87, 10, 0, 10, Env::None}, // the last bar needs no trailing gap
        {86, 10, 0, 9, Env::None},
        {89, 4, 74, 4, Env::Line},
        {89, 4, 89, 4, Env::Line}, // exactly as wide as the card
        {70, 4, 71, 4, Env::Dropped},
        // With lanes left out, the line under the bars gives the lane count instead.
        {89, 12, 40, 10, Env::Dropped},
        {89, 12, 0, 10, Env::None},
        {89, 0, 0, 0, Env::None},
        {89, 0, 40, 0, Env::Line},
        {5, 4, 0, 0, Env::None},
        {0, 4, 0, 0, Env::None},
    };
    for (const Row& r : rows) {
        CAPTURE(r.width, r.lanes, r.readout);
        const auto fit = decide_unit_card_fit(r.width, r.lanes, kMinBar, kGap, r.readout);
        CHECK(fit.bars_shown == r.bars);
        CHECK(fit.environment == r.environment);
    }
}

using namespace helix::ui;

namespace {

AmsSystemInfo make_info(const std::vector<std::string>& hubs, int slots_per_unit = 4) {
    AmsSystemInfo info;
    int first = 0;
    for (size_t i = 0; i < hubs.size(); ++i) {
        AmsUnit u;
        u.unit_index = static_cast<int>(i);
        u.hub_id = hubs[i];
        u.slot_count = slots_per_unit;
        u.first_slot_global_index = first;
        first += slots_per_unit;
        info.units.push_back(u);
    }
    info.total_slots = first;
    return info;
}

std::vector<int> unit_order(const std::vector<UnitPage>& pages) {
    std::vector<int> out;
    for (const auto& p : pages)
        out.push_back(p.unit_index);
    return out;
}

const auto never = [](int) { return false; };

} // namespace

TEST_CASE("unit pages run in the order the overview's cards stand in", "[ams][pages]") {
    // multiACE's ACE stands left of the SnapSwap on the overview, so its page comes first.
    auto info = make_info({"", ""});
    CHECK(unit_order(build_unit_pages(info, never, {1, 0})) == std::vector<int>{1, 0});
    CHECK(unit_order(build_unit_pages(info, never)) == std::vector<int>{0, 1});
    // Hubs keep their members together in that order too.
    auto hubs = make_info({"fps", "fps2", "fps"});
    CHECK(unit_order(build_unit_pages(hubs, never, {2, 1, 0})) == std::vector<int>{2, 0, 1});
}

TEST_CASE("initial unit page follows the active slot", "[ams][pages]") {
    auto info = make_info({"a", "b", "a"});
    auto pages = build_unit_pages(info, never);
    REQUIRE(unit_order(pages) == std::vector<int>{0, 2, 1});

    info.current_slot = -1;
    CHECK(initial_unit_page(pages, info) == 0);

    info.current_slot = 9; // unit 2
    CHECK(initial_unit_page(pages, info) == 1);

    info.current_slot = 5; // unit 1
    CHECK(initial_unit_page(pages, info) == 2);

    info.current_slot = 99; // no unit holds it
    CHECK(initial_unit_page(pages, info) == 0);

    CHECK(initial_unit_page({}, info) == -1);
}

// A row of five or more slots overlaps by half a slot: each slot must answer
// taps on its own spool only, and its number badge must sit on the drawn spool.

namespace {
lv_obj_t* create_ams_slot(lv_obj_t* parent, int slot_index) {
    const std::string index = std::to_string(slot_index);
    const char* attrs[] = {"slot_index", index.c_str(), nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "ams_slot", attrs));
}
lv_obj_t* slot_owning(lv_obj_t* hit, lv_obj_t* const* slots, int count) {
    for (lv_obj_t* obj = hit; obj; obj = lv_obj_get_parent(obj)) {
        for (int i = 0; i < count; ++i) {
            if (slots[i] == obj)
                return obj;
        }
    }
    return nullptr;
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_slot: a tap on a spool in an overlapping row opens that slot",
                 "[ui][ams_slot][hit_band]") {
    ui_ams_slot_register();
    constexpr int kCount = 8;

    lv_obj_t* row = lv_obj_create(test_screen());
    lv_obj_set_size(row, 700, 300);
    lv_obj_set_style_pad_all(row, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);

    lv_obj_t* slots[kCount] = {};
    for (int i = 0; i < kCount; ++i) {
        slots[i] = create_ams_slot(row, i);
        REQUIRE(slots[i] != nullptr);
        ui_ams_slot_set_layout_info(slots[i], i, kCount);
        // Every child a lane can show, shown: an empty lane's placeholder and a
        // faulted lane's error dot both stand on top of the spool.
        for (const char* name : {"empty_placeholder", "error_indicator"}) {
            lv_obj_t* child = UITest::find_by_name(slots[i], name);
            REQUIRE(child != nullptr);
            lv_obj_set_hidden(child, false);
        }
    }
    lv_obj_update_layout(row);

    // A row as tight as the smallest screens: neighbouring spools, their
    // containers and their placeholders all overlap, as well as the slots.
    lv_obj_t* placeholder = UITest::find_by_name(slots[0], "empty_placeholder");
    const int32_t spool_w = lv_obj_get_width(UITest::find_by_name(slots[0], "spool_container"));
    const int32_t placeholder_w = lv_obj_get_width(placeholder);
    // The error dot stands off the spool's centre, past the half pitch, so it
    // overhangs the neighbour's band as it does on a 480x320 screen of 8 lanes.
    lv_area_t ph_area;
    lv_area_t dot_area0;
    lv_obj_get_coords(placeholder, &ph_area);
    lv_obj_get_coords(UITest::find_by_name(slots[0], "error_indicator"), &dot_area0);
    const int32_t dot_offset = dot_area0.x1 - (ph_area.x1 + ph_area.x2) / 2;
    REQUIRE(dot_offset > 4);
    const int32_t target_pitch = std::min<int32_t>(placeholder_w * 3 / 4, 2 * dot_offset - 6);
    const AmsSlotLayout layout =
        calculate_ams_slot_layout(target_pitch * 2 * (kCount + 1) / 2, kCount);
    const int32_t pitch = layout.slot_width - layout.overlap;
    REQUIRE(layout.overlap > 0);
    REQUIRE(spool_w > pitch + 4);
    REQUIRE(placeholder_w > pitch + 4);
    REQUIRE(dot_offset > pitch / 2 + 1);

    lv_obj_set_style_pad_column(row, -layout.overlap, LV_PART_MAIN);
    for (int i = 0; i < kCount; ++i) {
        lv_obj_set_width(slots[i], layout.slot_width);
        helix::ui::ams_slot_set_hit_band(slots[i], helix::ui::ams_slot_hit_band(layout, i, kCount));
    }
    lv_obj_update_layout(row);
    lv_area_t bands[kCount];
    for (int i = 0; i < kCount; ++i) {
        const helix::ui::AmsSlotHitBand band = helix::ui::ams_slot_hit_band(layout, i, kCount);
        lv_obj_get_coords(slots[i], &bands[i]);
        bands[i].x1 += band.left_inset;
        bands[i].x2 -= band.right_inset;
    }

    lv_area_t spool_area;
    lv_area_t dot_area;
    lv_obj_get_coords(placeholder, &spool_area);
    lv_obj_get_coords(UITest::find_by_name(slots[0], "error_indicator"), &dot_area);
    const int32_t rows_y[] = {(spool_area.y1 + spool_area.y2) / 2, (dot_area.y1 + dot_area.y2) / 2};

    // Every pixel across the row, at the spool's middle and at the error dot's
    // height, belongs to the slot whose band holds it.
    helix::test::SampleChecks samples;
    std::size_t probed = 0;
    for (int32_t y : rows_y) {
        for (int32_t x = bands[0].x1; x <= bands[kCount - 1].x2; ++x) {
            int owner = -1;
            for (int i = 0; i < kCount; ++i) {
                if (x >= bands[i].x1 && x <= bands[i].x2)
                    owner = i;
            }
            lv_point_t p{x, y};
            const std::string label = "x " + std::to_string(x) + " y " + std::to_string(y) +
                                      " owner " + std::to_string(owner);
            probed += 2;
            SAMPLE_REQUIRE(samples, owner >= 0, label);
            SAMPLE_REQUIRE(samples,
                           slot_owning(lv_indev_search_obj(row, &p), slots, kCount) == slots[owner],
                           label);
        }
    }
    samples.done(probed);
    lv_obj_delete(row);
}

// A printed unit's front in the user's colors, drawn by the live tray.

using namespace helix::ui::tray;

namespace {

TrayBox lid_box() {
    const float dz = box_depth(110);
    return {20, 420, 100, 140, dz, box_rise(dz), 10};
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "tray shell draw: a printed unit's front takes the user's colors by region",
                 "[ams][tray][unit-art][unit-colors]") {
    const UnitShell* shell = unit_shell_by_id("box_turtle");
    REQUIRE(shell != nullptr);
    REQUIRE(shell->body_region >= 0);
    const TrayBox box = lid_box();
    const float lane_x[1] = {150.0f};
    helix::UnitColors colors;
    colors.main = 0xC02080;
    colors.accent = 0x2040C0;
    colors.panels = 0x20C0C0;

    lv_draw_buf_t* buf = lv_draw_buf_create(480, 200, LV_COLOR_FORMAT_ARGB8888, 0);
    REQUIRE(buf != nullptr);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, buf);
    const auto px = [&](float x, float y) {
        const uint8_t* p = static_cast<const uint8_t*>(
            lv_draw_buf_goto_xy(buf, (uint32_t)std::lround(x), (uint32_t)std::lround(y)));
        return (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
    };
    // The right side halfway back, clear of the corner block at its back end, and that block.
    const PointF top_front = cheek_point(box, *shell, 110.0f, box.fr, 0);
    const PointF top_back = cheek_point(box, *shell, 110.0f, box.fr, shell->cheek_n - 1);
    const PointF side = {(top_front.x + top_back.x) / 2,
                         ((top_front.y + top_back.y) / 2 + box.fb - box.rise / 2) / 2};
    const float back_x = box.fr + kDepthSkew * box.depth;
    const PointF corner = {back_x - 4.0f, (box.ft + box.fb) / 2 - box.rise};
    REQUIRE(side.x < back_x - 8.0f);
    REQUIRE(back_x < 480.0f);
    // Each part's middle, then the side and the corner, drawn with and without the user's colors.
    const auto draw_parts = [&](const ShellView& view, std::vector<uint32_t>& out) {
        lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_TRANSP);
        lv_layer_t layer;
        lv_canvas_init_layer(canvas, &layer);
        draw_shell_front(view, &layer, lv_point_t{0, 0});
        lv_canvas_finish_layer(canvas, &layer);
        out.clear();
        for (int p = 0; p < shell->front_n; ++p) {
            float b[4];
            front_part_box(box, shell->front[p], 110.0f, lane_x[0], b);
            out.push_back(px((b[0] + b[2]) / 2, (b[1] + b[3]) / 2));
        }
        out.push_back(px(side.x, side.y));
        out.push_back(px(corner.x, corner.y));
    };
    std::vector<uint32_t> baked, picked;
    draw_parts(ShellView{box, shell, 110.0f, lane_x, 1}, baked);
    draw_parts(ShellView{box, shell, 110.0f, lane_x, 1, colors}, picked);

    int recolored = 0;
    for (int p = 0; p < shell->front_n; ++p) {
        const FrontPart& part = shell->front[p];
        INFO("part " << p);
        CHECK(baked[p] == part.color);
        CHECK(picked[p] ==
              helix::unit_color_part(part.color, part.region, shell->color_defaults, colors));
        recolored += part.region >= 0 && picked[p] != part.color ? 1 : 0;
    }
    // Every region tagged on the front shows in its pick; the untagged tick keeps its white.
    CHECK(recolored == 5);
    const size_t side_at = static_cast<size_t>(shell->front_n);
    CHECK(baked[side_at] == shell->body);
    CHECK(picked[side_at] ==
          helix::unit_color_part(shell->body, shell->body_region, shell->color_defaults, colors));
    CHECK(baked[side_at + 1] == shell->corner);
    CHECK(picked[side_at + 1] == helix::unit_color_part(shell->corner, shell->corner_region,
                                                        shell->color_defaults, colors));
    CHECK(picked[side_at] != shell->body);
    CHECK(picked[side_at + 1] != shell->corner);
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}
