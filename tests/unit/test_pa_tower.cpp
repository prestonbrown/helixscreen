// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_overlay_pa_tuning.h"
#include "ui_pa_tower.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/part_on_bed.h"
#include "../test_helpers/registered_backend.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "app_globals.h"
#include "bed_occupancy_state.h"
#include "bed_plate_context.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "pa_tower_plan.h"
#include "pa_tower_start.h"
#include "pa_tuning.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "safety_settings_manager.h"

#include <memory>
#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::pa::PaTestConfig;
using helix::pa::plan_tower;
using namespace helix;
using helix::ui::PaTuningOverlay;
using namespace helix::ui;

// Pressure advance towers held to the max volumetric flow: the firmware
// tower's velocities and print time, and the classic tower's wall speed.

TEST_CASE("The firmware tower's time follows its knobs", "[pa_tower_plan]") {
    const PaTestConfig defaults;
    const int seconds = helix::pa::tower_seconds(defaults, 0.4f);
    // The issue measured about 30 minutes for the defaults (250 layers at
    // 0.2 mm, 2 perimeters); moves at commanded speed are a lower bound.
    CHECK(seconds > 25 * 60);
    CHECK(seconds < 32 * 60);

    PaTestConfig more = defaults;
    more.perimeters = 3;
    CHECK(helix::pa::tower_seconds(more, 0.4f) > seconds);
    PaTestConfig faster = defaults;
    faster.fast_velocity_mm_s = 150.0f;
    CHECK(helix::pa::tower_seconds(faster, 0.4f) < seconds);
    PaTestConfig thicker = defaults;
    thicker.layer_height_mm = 0.3f;
    CHECK(helix::pa::tower_seconds(thicker, 0.4f) < seconds);
    CHECK(helix::pa::tower_seconds(defaults, 0.0f) == 0);
}

TEST_CASE("The firmware tower's velocities are held to the flow limit", "[pa_tower_plan]") {
    PaTestConfig thick;
    thick.layer_height_mm = 0.4f;
    struct Row {
        const char* name;
        PaTestConfig config;
        float nozzle, limit, max_velocity;
        bool changed, over;
        float fast, medium, slow; // 0: not checked
        int time;                 // against the default tower: -1 quicker, 1 longer, 0 any
        const char* params;       // nullptr: not checked
    };
    const PaTestConfig def;
    // PLA's 12 mm³/s on a 0.4 mm nozzle at 0.2 mm layers allows 150 mm/s, TPU's 3.2 allows 40,
    // and 0.5 on a 1.0 mm nozzle at 0.4 mm layers allows 1.
    const Row rows[] = {
        {"unknown limit", def, 0.4f, 0.0f, 300.0f, false, false, 80, 50, 25, 0, ""},
        {"raised to the limit", def, 0.4f, 12.0f, 300.0f, true, false, 150, 50, 25, -1,
         " SLOW_VELOCITY=25 MEDIUM_VELOCITY=50 FAST_VELOCITY=150"},
        {"capped by max_velocity", def, 0.4f, 12.0f, 100.0f, true, false, 100, 0, 0, 0, nullptr},
        {"no max_velocity, never raised", def, 0.4f, 100.0f, 0.0f, false, false, 80, 0, 0, 0, ""},
        {"no max_velocity, lowered", def, 0.4f, 5.0f, 0.0f, true, true, 62, 0, 0, 0, nullptr},
        {"too low for slow < medium < fast", thick, 1.0f, 0.5f, 300.0f, false, true, 80, 0, 0, 0,
         ""},
        {"config over the limit", def, 0.4f, 5.0f, 300.0f, true, true, 62, 0, 0, 1, nullptr},
        {"under the medium velocity", def, 0.4f, 3.2f, 300.0f, true, true, 40, 25, 12, 0,
         " SLOW_VELOCITY=12 MEDIUM_VELOCITY=25 FAST_VELOCITY=40"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto plan = plan_tower(row.config, row.nozzle, row.limit, row.max_velocity);
        CHECK(plan.changed == row.changed);
        CHECK(plan.config_over_limit == row.over);
        CHECK(plan.config.fast_velocity_mm_s == row.fast);
        if (row.medium > 0) {
            CHECK(plan.config.medium_velocity_mm_s == row.medium);
            CHECK(plan.config.slow_velocity_mm_s == row.slow);
        }
        if (row.changed) {
            CHECK(plan.flow_mm3_s <= row.limit + 1e-3f);
        }
        if (row.time != 0) {
            CHECK((plan.seconds - helix::pa::tower_seconds(def, 0.4f)) * row.time > 0);
        }
        if (row.params) {
            CHECK(helix::pa::tower_velocity_params(plan) == row.params);
        }
    }
    CHECK(plan_tower(def, 0.4f, 0.0f, 300.0f).flow_mm3_s == Catch::Approx(6.4f));
    CHECK(plan_tower(def, 0.4f, 5.0f, 300.0f).config_flow_mm3_s == Catch::Approx(6.4f));
    // At exactly the limit nothing is over.
    CHECK_FALSE(plan_tower(def, 0.4f, 6.4f, 300.0f).config_over_limit);

    // A ratio whole mm/s would collapse still keeps slow < medium < fast.
    PaTestConfig tight;
    tight.slow_velocity_mm_s = 48.0f;
    tight.medium_velocity_mm_s = 49.0f;
    tight.fast_velocity_mm_s = 50.0f;
    const auto t = plan_tower(tight, 0.4f, 1.0f, 300.0f); // 12 mm/s
    CHECK(t.config.slow_velocity_mm_s < t.config.medium_velocity_mm_s);
    CHECK(t.config.medium_velocity_mm_s < t.config.fast_velocity_mm_s);
}

TEST_CASE("Discovery reads the tower's knobs, the firmware's defaults filling the rest",
          "[pa_tower_plan]") {
    helix::PrinterDiscovery hw;
    hw.parse_pa_test_size(nlohmann::json::object());
    CHECK_FALSE(hw.pa_test_config().has_value());

    hw.parse_pa_test_size(nlohmann::json{
        {"pa_test", {{"fast_velocity", 150.0}, {"layer_height", 0.25}, {"perimeters", 3}}}});
    REQUIRE(hw.pa_test_config().has_value());
    const auto& c = *hw.pa_test_config();
    CHECK(c.fast_velocity_mm_s == 150.0f);
    CHECK(c.layer_height_mm == 0.25f);
    CHECK(c.perimeters == 3);
    CHECK(c.medium_velocity_mm_s == 50.0f);
    CHECK(c.size_x_mm == 50.0f);
}

TEST_CASE("The classic tower's walls slow to fit the limit", "[pa_tower_plan]") {
    // 100 mm/s x 0.2 mm x 0.45 mm needs 9 mm³/s.
    struct Row {
        float limit; // 0: unknown
        bool over;
        float wall;        // 0: not checked
        bool first_slowed; // below the usual 25 mm/s
    };
    for (const Row row : {Row{0.0f, false, 100.0f, false}, Row{12.0f, false, 100.0f, false},
                          Row{5.0f, true, 55.0f, false},
                          // No whole speed fits: still counted as over, and nothing changes.
                          Row{0.05f, true, 100.0f, false}, Row{2.0f, true, 0.0f, true}}) {
        CAPTURE(row.limit);
        helix::pa::TestPrintParams p;
        p.nozzle_diameter_mm = 0.4f;
        p.max_flow_mm3_s = row.limit;
        CHECK(helix::pa::hold_to_flow_limit(p) == row.over);
        if (row.wall > 0) {
            CHECK(p.wall_speed_mm_s == row.wall);
        }
        if (row.limit >= 2.0f) {
            CHECK(helix::pa::wall_flow_mm3_s(p) <= row.limit + 1e-3f);
            CHECK((p.first_layer_speed_mm_s < 25.0f) == row.first_slowed);
        }
        if (row.limit == 12.0f) {
            CHECK(helix::pa::wall_flow_mm3_s(p) == Catch::Approx(9.0f));
        }
    }
}

TEST_CASE("The firmware tower's footprint comes from [pa_test] when it sets both",
          "[pa_tower_plan][pa_nonlinear][pa_tower_layout]") {
    helix::PrinterDiscovery hw;
    hw.parse_pa_test_size(nlohmann::json{{"pa_test", {{"size_x", 60.0}, {"size_y", 45.0}}}});
    REQUIRE(hw.pa_test_size_mm().has_value());
    CHECK(hw.pa_test_size_mm()->first == Catch::Approx(60.0f));
    CHECK(hw.pa_test_size_mm()->second == Catch::Approx(45.0f));

    // One size alone, or none, leaves the firmware's default.
    for (const char* config :
         {R"({"pa_test":{"size_x":60.0}})", R"({"pa_test":{"size_x":0.0,"size_y":0.0}})", "{}"}) {
        CAPTURE(config);
        hw.parse_pa_test_size(nlohmann::json::parse(config, nullptr, false));
        CHECK_FALSE(hw.pa_test_size_mm().has_value());
    }
}

// What both pressure advance tuners ask before a tower prints: filament in the toolhead,
// and one confirmation that also stands for "the bed is clear".

namespace {

/// A mock filament system whose answer for a head is the test's to choose.
class HeadAnswerBackend : public AmsBackendMock {
  public:
    explicit HeadAnswerBackend(int slots) : AmsBackendMock(slots) {}
    std::optional<bool> answer;
    [[nodiscard]] std::optional<bool> head_has_filament(int) const override {
        return answer;
    }
};

class TowerStartFixture : public LVGLUITestFixture {
  public:
    TowerStartFixture() {
        get_printer_state().init_subjects(false);
        helix::ui::modal_init_subjects();
        bed_ = std::make_unique<helix::test::PartOnBed>(get_printer_state());
        helix::ui::UpdateQueue::instance().drain();
        previous_ = get_bed_occupancy_state();
        set_bed_occupancy_state(&bed_->state());
    }
    ~TowerStartFixture() override {
        set_bed_occupancy_state(previous_);
        bed_.reset();
        bed_.reset();
    }

    void put_part_on_bed() {
        bed_->put(true, std::nullopt);
    }

    /// Click @p button on the open dialog, which closes it.
    void answer(const char* button) {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_send_event(lv_obj_find_by_name(dialog, button), LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);
        helix::ui::UpdateQueue::instance().drain();
    }

    std::unique_ptr<helix::test::PartOnBed> bed_;
    BedOccupancyState* previous_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(TowerStartFixture, "starting a tower asks once, and Start marks the bed cleared",
                 "[pa_tune][pa_tower_start]") {
    AsyncLifetimeGuard owner;
    int starts = 0;
    put_part_on_bed();

    helix::ui::confirm_tower_print("Clear the plate.", {}, owner.token(), [&starts] { ++starts; });
    answer("btn_secondary");
    CHECK(starts == 0);
    CHECK(bed_->state().current().occupied);

    helix::ui::confirm_tower_print("Clear the plate.", {}, owner.token(), [&starts] { ++starts; });
    answer("btn_primary");
    CHECK(starts == 1);
    CHECK_FALSE(bed_->state().current().occupied);
    CHECK(ModalStack::instance().top_dialog() == nullptr);

    // With the confirmation off, a clear bed starts at once and an occupied one still asks.
    auto& safety = helix::SafetySettingsManager::instance();
    const bool saved = safety.get_test_print_require_confirmation();
    safety.set_test_print_require_confirmation(false);
    helix::ui::confirm_tower_print("Clear the plate.", {}, owner.token(), [&starts] { ++starts; });
    CHECK(starts == 2);
    put_part_on_bed();
    helix::ui::confirm_tower_print("Clear the plate.", {}, owner.token(), [&starts] { ++starts; });
    CHECK(starts == 2);
    answer("btn_primary");
    CHECK(starts == 3);
    safety.set_test_print_require_confirmation(saved);
}

TEST_CASE_METHOD(TowerStartFixture, "the linear tower's setup asks one question, not two",
                 "[pa_tune][pa_tower_start][pa_tuner]") {
    PaTuningOverlay overlay;
    overlay.init_subjects();
    overlay.set_api(api());
    put_part_on_bed();

    overlay.confirm_and_start_for_test();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    answer("btn_primary");
    // The first answer started the tower, so no "Is the bed clear?" follows it.
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK_FALSE(bed_->state().current().occupied);
    overlay.cleanup();
}

TEST_CASE("a tower head is empty only where something reports it so", "[pa_tune][pa_tower_start]") {
    helix::test::RegisteredBackend<HeadAnswerBackend> harness(4);

    harness->answer = false;
    CHECK(helix::ui::tower_head_empty(2));
    harness->answer = true;
    CHECK_FALSE(helix::ui::tower_head_empty(2));
    // Nothing on this machine can tell: the tower is not blocked.
    harness->answer = std::nullopt;
    CHECK_FALSE(helix::ui::tower_head_empty(2));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "pa_tower: a tap or drag reports the height under the finger, plate to top, "
                 "on the face it started on",
                 "[pa_tuner][pa_tower_widget]") {
    UITest::init(lv_screen_active());
    lv_obj_t* tower =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "pa_tower", nullptr));
    REQUIRE(tower != nullptr);
    lv_obj_set_pos(tower, 0, 0);
    lv_obj_set_size(tower, 300, 400);
    PaTowerModel m;
    m.banded = false;
    m.fill = PaTowerFill::Full;
    m.faces = {helix::pa::TowerFace::Left, helix::pa::TowerFace::Front};
    pa_tower_set_model(tower, m);
    lv_obj_update_layout(tower);
    int picks = 0;
    lv_obj_add_event_cb(
        tower, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_VALUE_CHANGED, &picks);

    lv_area_t a;
    lv_obj_get_content_coords(tower, &a);
    const int32_t h = a.y2 - a.y1;
    const int32_t left_x = a.x1 + 20;
    const int32_t front_x = a.x2 - 20;
    const int32_t low_y = a.y1 + h * 3 / 4;
    const int32_t high_y = a.y1 + h / 4;
    // The plate sits near the bottom, the top of the tower near the top.
    CHECK(pa_tower_height_at(tower, a.y2) == Catch::Approx(0.0f).margin(0.01f));
    CHECK(pa_tower_height_at(tower, a.y1) == Catch::Approx(m.height_mm).margin(0.01f));

    REQUIRE(UITest::press_at(left_x, low_y));
    CHECK(picks == 1);
    CHECK(pa_tower_tap_face(tower) == 0);
    const float low = pa_tower_tap_height(tower);
    CHECK(low == Catch::Approx(pa_tower_height_at(tower, low_y)).margin(0.01f));

    // Up the tower in small steps, drifting over the front face on the way.
    for (int32_t y = low_y - 10; y >= high_y; y -= 10) {
        REQUIRE(UITest::move_to(y < (low_y + high_y) / 2 ? front_x : left_x, y));
    }
    CHECK(picks > 2);
    const float high = pa_tower_tap_height(tower);
    CHECK(high > low);
    CHECK(pa_tower_tap_face(tower) == 0);

    const int before_release = picks;
    REQUIRE(UITest::release());
    CHECK(picks == before_release);
    CHECK(pa_tower_tap_face(tower) == 0);
    CHECK(pa_tower_tap_height(tower) == Catch::Approx(high));

    // The banded tower maps the same way to its own height.
    PaTowerModel banded;
    banded.banded = true;
    banded.height_mm = 31.25f;
    pa_tower_set_model(tower, banded);
    CHECK(pa_tower_height_at(tower, a.y1) == Catch::Approx(31.25f).margin(0.01f));
    lv_obj_delete(tower);
    UITest::cleanup();
}

TEST_CASE_METHOD(LVGLUITestFixture, "pa_tower: a banded tower with no bands yet draws",
                 "[pa_tuner][pa_tower_widget]") {
    // The pick before the printer reported a band: the ruler has nothing to mark.
    lv_obj_t* tower =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "pa_tower", nullptr));
    REQUIRE(tower != nullptr);
    lv_obj_set_size(tower, 200, 400);
    for (auto fill : {PaTowerFill::Preview, PaTowerFill::Outline, PaTowerFill::Live,
                      PaTowerFill::Full, PaTowerFill::Wall}) {
        PaTowerModel m;
        m.banded = true;
        m.height_mm = 31.25f;
        m.fill = fill;
        pa_tower_set_model(tower, m);
        lv_refr_now(nullptr);
    }
    PaTowerModel faces;
    faces.banded = false;
    faces.faces = {helix::pa::TowerFace::Left, helix::pa::TowerFace::Front};
    for (auto fill : {PaTowerFill::Preview, PaTowerFill::Outline, PaTowerFill::Live,
                      PaTowerFill::Full, PaTowerFill::Wall}) {
        faces.fill = fill;
        pa_tower_set_model(tower, faces);
        lv_refr_now(nullptr);
    }
    CHECK(pa_tower_height_at(tower, 0) >= 0.0f);
    lv_obj_delete(tower);
}
