// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/part_on_bed.h"
#include "bed_occupancy_state.h"
#include "bed_plate_context.h"
#include "bed_plate_draw.h"
#include "bed_plate_gesture.h"
#include "motion_presets.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"

#include <memory>
#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A printer state that has reported no axis bounds, and a bed-occupancy state
/// over a history of the test's choosing published as the global state.
class PlateContextFixture : public LVGLUITestFixture {
  public:
    PlateContextFixture() {
        printer_state_.init_subjects(false);
        SettingsManager::instance().init_subjects();
        bed_ = std::make_unique<helix::test::PartOnBed>(printer_state_);
        ui::UpdateQueue::instance().drain();
        previous_ = get_bed_occupancy_state();
        set_bed_occupancy_state(&bed_->state());
    }
    ~PlateContextFixture() override {
        set_bed_occupancy_state(previous_);
        bed_.reset();
    }

    /// A part on the bed, @p height tall or of a height not recorded, or no part.
    void put_part(bool occupied, std::optional<double> height) {
        bed_->put(occupied, height);
    }

    /// Click @p button on the open dialog, which closes it.
    void answer(const char* button) {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_send_event(lv_obj_find_by_name(dialog, button), LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);
        ui::UpdateQueue::instance().drain();
    }

    PrinterState printer_state_;
    std::unique_ptr<helix::test::PartOnBed> bed_;
    BedOccupancyState* previous_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(PlateContextFixture, "unknown Z bounds refuse a plate move over a part",
                 "[bed_plate_context][motion]") {
    REQUIRE_FALSE(move_clamp_bounds(printer_state_).has_z);

    put_part(false, std::nullopt);
    CHECK(current_plate_lift(printer_state_, 0.2).kind == PlateLift::Kind::None);
    CHECK(park_plate_lift(printer_state_, 0.2).kind == PlateLift::Kind::None);

    put_part(true, 38.0);
    CHECK(current_plate_lift(printer_state_, 0.2).kind == PlateLift::Kind::Refuse);
    CHECK(park_plate_lift(printer_state_, 0.2).kind == PlateLift::Kind::Refuse);

    put_part(true, std::nullopt);
    CHECK(current_plate_lift(printer_state_, 0.2).kind == PlateLift::Kind::Refuse);
    CHECK(park_plate_lift(printer_state_, 0.2).kind == PlateLift::Kind::Refuse);
}

TEST_CASE_METHOD(PlateContextFixture,
                 "a calibration asks about the bed only while a print may be on it",
                 "[bed_plate_context][2105]") {
    AsyncLifetimeGuard owner;
    int starts = 0;
    int declines = 0;
    const auto start = [&starts] { ++starts; };
    const auto declined = [&declines] { ++declines; };

    put_part(false, std::nullopt);
    ensure_bed_clear_then(owner.token(), start);
    CHECK(starts == 1);
    CHECK(ModalStack::instance().top_dialog() == nullptr);

    put_part(true, std::nullopt);
    ensure_bed_clear_then(owner.token(), start, declined);
    CHECK(starts == 1);
    answer("btn_secondary");
    CHECK(starts == 1);
    CHECK(declines == 1);
    CHECK(bed_->state().current().occupied);

    ensure_bed_clear_then(owner.token(), start, declined);
    answer("btn_primary");
    CHECK(starts == 2);
    CHECK(declines == 1);
    CHECK_FALSE(bed_->state().current().occupied);

    // A print that takes the printer while the question is up gets no calibration moves.
    put_part(true, std::nullopt);
    ensure_bed_clear_then(owner.token(), start, declined);
    lv_subject_set_int(state().print_state().get_machine_motion_blocked_subject(), 1);
    answer("btn_primary");
    lv_subject_set_int(state().print_state().get_machine_motion_blocked_subject(), 0);
    CHECK(starts == 2);
    CHECK(declines == 2);
    CHECK_FALSE(bed_->state().current().occupied);

    // A screen closed while the question is up starts nothing, but the answer still
    // clears the bed.
    put_part(true, std::nullopt);
    ensure_bed_clear_then(owner.token(), start);
    owner.invalidate();
    answer("btn_primary");
    CHECK(starts == 2);
    CHECK_FALSE(bed_->state().current().occupied);
}

using helix::BedCoordMapper;
using helix::BedObjectOutline;
using helix::BedPlateLayersInput;
using helix::plan_bed_plate_layers;

namespace {

BedPlateLayersInput square_bed(float size_mm) {
    BedPlateLayersInput in;
    in.x_min = 0.0f;
    in.x_max = size_mm;
    in.y_min = 0.0f;
    in.y_max = size_mm;
    return in;
}

BedCoordMapper mapper_for(const BedPlateLayersInput& in, int viewport_px) {
    return BedCoordMapper(in.x_max - in.x_min, in.y_max - in.y_min, viewport_px, viewport_px,
                          in.x_min, in.y_min);
}

BedObjectOutline square_outline(float x1, float y1, float x2, float y2) {
    return BedObjectOutline{{{x1, y1}, {x2, y1}, {x2, y2}, {x1, y2}}};
}

} // namespace

TEST_CASE("plate grid: left out when 50mm is under the minimum spacing", "[bed_plate_draw]") {
    const auto in = square_bed(350.0f);
    // 50mm at 60px / 350mm is about 8.6px.
    CHECK(plan_bed_plate_layers(in, mapper_for(in, 60)).grid.empty());
}

TEST_CASE("plate outlines: fewer than three points are dropped", "[bed_plate_draw]") {
    auto in = square_bed(350.0f);
    in.outlines.push_back(BedObjectOutline{{{10, 10}, {20, 20}}});
    in.outlines.push_back(square_outline(100, 100, 150, 150));
    const auto layers = plan_bed_plate_layers(in, mapper_for(in, 357));
    REQUIRE(layers.outlines.size() == 1);
    CHECK(layers.outlines[0].size() == 4);
}

using helix::AxisTarget;
using helix::BedPlateGesture;
using helix::PlateLift;

namespace {

/// Records every hook call. A point maps to target (x, y) in millimetres, one to one, so
/// a test reads the sent target straight off the pixels it pressed.
struct Recorder {
    bool can_move = true;
    PlateLift lift_result{PlateLift::Kind::None, 0.0};
    int can_move_calls = 0;
    int lift_calls = 0;
    int refused_calls = 0;
    std::vector<AxisTarget> sent;

    BedPlateGesture make() {
        return BedPlateGesture({
            [](int x, int y) -> std::optional<AxisTarget> {
                AxisTarget t;
                t.x = static_cast<double>(x);
                t.y = static_cast<double>(y);
                return t;
            },
            [this]() {
                ++can_move_calls;
                return can_move;
            },
            [this]() {
                ++lift_calls;
                return lift_result;
            },
            [this](const AxisTarget& t) { sent.push_back(t); },
            [this]() { ++refused_calls; },
        });
    }
};

} // namespace

TEST_CASE("plate gesture: one lift per gesture, stamped on every target", "[bed_plate_gesture]") {
    Recorder r;
    r.lift_result = {PlateLift::Kind::Lift, 43.0};
    auto g = r.make();
    REQUIRE(g.press(100, 100));
    g.pressing(120, 100);
    g.pressing(140, 100);
    g.release(160, 100);
    REQUIRE(r.sent.size() == 3);
    CHECK(r.lift_calls == 1);
    for (const auto& t : r.sent) {
        REQUIRE(t.z.has_value());
        CHECK(*t.z == 43.0);
    }

    // The next gesture decides its own lift.
    r.lift_result = {PlateLift::Kind::None, 0.0};
    REQUIRE(g.press(100, 100));
    g.pressing(120, 120);
    CHECK(r.lift_calls == 2);
    REQUIRE(r.sent.size() == 4);
    CHECK_FALSE(r.sent[3].z.has_value());
}

TEST_CASE("plate gesture: a refused lift sends nothing for the whole gesture",
          "[bed_plate_gesture]") {
    Recorder r;
    r.lift_result = {PlateLift::Kind::Refuse, 0.0};
    auto g = r.make();
    REQUIRE(g.press(100, 100));
    g.pressing(120, 100);
    g.pressing(140, 100);
    g.release(160, 100);
    CHECK(r.sent.empty());
    CHECK(r.refused_calls == 1);
    CHECK(r.lift_calls == 1);
}

TEST_CASE("plate gesture: send_once asks can_move and lift every call", "[bed_plate_gesture]") {
    Recorder r;
    r.lift_result = {PlateLift::Kind::Lift, 12.0};
    auto g = r.make();
    AxisTarget t;
    t.x = 10.0;
    t.y = 20.0;
    CHECK(g.send_once(t));
    CHECK(g.send_once(t));
    CHECK(r.lift_calls == 2);
    CHECK(r.can_move_calls == 2);
    REQUIRE(r.sent.size() == 2);
    CHECK(*r.sent[1].z == 12.0);

    r.lift_result = {PlateLift::Kind::Refuse, 0.0};
    CHECK_FALSE(g.send_once(t));
    CHECK(r.refused_calls == 1);
    r.can_move = false;
    CHECK_FALSE(g.send_once(t));
    CHECK(r.sent.size() == 2);
    CHECK(r.lift_calls == 3);
}

namespace {

double clearance() {
    return static_cast<double>(SettingsManager::instance().get_bed_map_clearance_mm());
}

} // namespace

TEST_CASE_METHOD(PlateContextFixture, "Z down stops at the floor over a part of unknown height",
                 "[bed_plate_context][motion]") {
    REQUIRE(clearance() > 0.0);

    put_part(false, std::nullopt);
    CHECK(clamp_z_down_to_current_floor(0.0) == Catch::Approx(0.0));

    put_part(true, std::nullopt);
    CHECK(clamp_z_down_to_current_floor(0.0) == Catch::Approx(clearance()));
    CHECK(clamp_z_down_to_current_floor(clearance() + 3.0) == Catch::Approx(clearance() + 3.0));

    put_part(true, 38.0);
    CHECK(clamp_z_down_to_current_floor(0.0) == Catch::Approx(38.0 + clearance()));
}
