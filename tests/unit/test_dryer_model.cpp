// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_environment_overlay.h"
#include "ui_dryer_presentation.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/configfile_mock_client.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/qidi_box_test_access.h"
#include "../test_helpers/update_queue_test_access.h"
#include "ams_backend_qidi.h"
#include "ams_state.h"
#include "bed_drying_controller.h"
#include "dryer_request.h"
#include "dryer_text.h"
#include "moonraker_api.h"
#include "panel_widget_manager.h"
#include "printer_capabilities_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "src/ui/panel_widgets/dryer_model.h"
#include "src/ui/panel_widgets/dryer_widget.h"
#include "standalone_dryer.h"
#include "temperature_controller.h"
#include "test_helpers/backend_harness.h"

#include <ctime>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

struct DryerModelFixture : public LVGLUITestFixture {
    DryerModelFixture() {
        reset_sources();
        dryer_model::init_subjects();
        drain();
    }
    ~DryerModelFixture() override {
        reset_sources();
        drain();
    }

    void reset_sources() {
        state().capabilities_state().set_has_chamber_dryer(false);
        state().capabilities_state().set_bed_drying(false, false);
        PanelWidgetManager::instance().unregister_shared_resource<BedDryingController>();
        // A restored bed run latches the spools on the shared printer state, and the
        // latch refuses every later test's gcode until something clears it.
        state().print_state().set_spool_latch(false, {});
    }
    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    static bool gate() {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "home_dryer_available");
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject) != 0;
    }
    static int version() {
        return lv_subject_get_int(dryer_model::version_subject());
    }
};

std::unique_ptr<helix::test::StartedBackend<AmsBackendQidi>>
boxes_one_drying(int boxes, std::time_t end_time_s) {
    auto backend = std::make_unique<helix::test::StartedBackend<AmsBackendQidi>>();
    fire_vars(*backend, json{{"box_count", boxes}});
    QidiBoxTestAccess::set_clock(*backend, [] { return std::time_t{1'000'000}; });
    QidiBoxTestAccess::set_drying_timer_supported(*backend, true);
    backend->fire_status(
        json{{"heater_generic heater_box1", json{{"temperature", 48.0}, {"target", 55.0}}},
             {"heater_generic heater_box2", json{{"temperature", 24.0}, {"target", 0.0}}}});
    QidiBoxTestAccess::apply_box_extras(
        *backend, json{{"box_drying_state", json{{"box1", json{{"end_time", end_time_s}}},
                                                 {"box2", json{{"end_time", 0}}}}}});
    return backend;
}

std::unique_ptr<helix::test::StartedBackend<AmsBackendQidi>>
two_boxes_one_drying(std::time_t end_time_s) {
    return boxes_one_drying(2, end_time_s);
}

} // namespace

// Its next init resets the subject's observer list, which would orphan the node.
TEST_CASE_METHOD(DryerModelFixture, "dryer model: a torn-down filament system is not observed",
                 "[dryer][model]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    lv_subject_t* humidity = ams.get_unit_humidity_subject(0);
    dryer_model::refresh();
    REQUIRE(lv_ll_get_len(&humidity->subs_ll) == 1);

    ams.deinit_subjects();
    dryer_model::refresh();
    CHECK(lv_ll_get_len(&humidity->subs_ll) == 0);

    ams.init_subjects(false);
    dryer_model::refresh();
    CHECK(lv_ll_get_len(&humidity->subs_ll) == 1);
}

TEST_CASE_METHOD(DryerModelFixture, "dryer model: a running bed cycle reports its progress",
                 "[dryer][model][bed]") {
    constexpr long long kNow = 2'000'000;
    helix::testing::ShutdownFirst<ConfigfileMockClient> client(
        MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, state());
    TemperatureController tc(state(), &api);

    bed_drying::RunRecord record;
    record.latched = true;
    record.material = 0;
    record.start_s = kNow - 3600;
    record.end_s = kNow + 3 * 3600;
    record.bed_c = 70;
    (void)SettingsManager::instance().set_bed_drying_record(record);

    BedDryingController ctrl(state(), &api, &tc, [] { return kNow; });
    ctrl.init_subjects();
    PanelWidgetManager::instance().register_shared_resource<BedDryingController>(&ctrl);
    state().capabilities_state().set_bed_drying(true, true);
    ctrl.restore();
    dryer_model::init_subjects(); // attach to the controller that came up
    drain();

    const DryerSummary& s = dryer_model::summary();
    REQUIRE(s.sources.size() == 1);
    CHECK(s.sources[0].kind == DryerSourceKind::Bed);
    CHECK(s.sources[0].drying);
    CHECK(s.sources[0].remaining_min == 180);
    CHECK(s.sources[0].progress_pct == 25);
    CHECK(s.sources[0].target_c == 70);

    PanelWidgetManager::instance().unregister_shared_resource<BedDryingController>();
    SettingsManager::instance().clear_bed_drying_record();
}

TEST_CASE_METHOD(DryerModelFixture, "dryer model: units that come up after attach are watched",
                 "[dryer][model][ams]") {
    auto& ams = AmsState::instance();
    ams.deinit_subjects();
    dryer_model::init_subjects(); // no filament system yet
    drain();
    CHECK_FALSE(gate());

    ams.init_subjects(false);
    ams.set_backend(two_boxes_one_drying(1'000'000 + 30 * 60));
    ams.sync_from_backend();
    dryer_model::refresh(); // whatever brings the model back: a widget attaching
    drain();
    CHECK(gate());
    const DryerSummary& s = dryer_model::summary();
    REQUIRE(s.sources.size() == 2);
    CHECK(s.sources[0].kind == DryerSourceKind::Box);
    CHECK(s.sources[0].drying);
    CHECK_FALSE(s.sources[1].drying);
    CHECK(s.drying_count == 1);

    const int before = version();
    ams.sync_from_backend(); // nothing changed: nothing to announce
    drain();
    CHECK(version() == before);

    // From here the per-unit subjects are watched without another init.
    ams.set_backend(two_boxes_one_drying(0));
    ams.sync_from_backend();
    drain();
    CHECK(dryer_model::summary().drying_count == 0);

    ams.deinit_subjects();
}

TEST_CASE_METHOD(DryerModelFixture,
                 "dryer model: a unit added while a tile is attached gets its row",
                 "[dryer][model][ams]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    ams.set_backend(boxes_one_drying(1, 1'000'000 + 30 * 60));
    ams.sync_from_backend();
    PanelWidgetManager::instance().init_widget_subjects();
    drain();

    PanelWidgetHarness<DryerWidget> tile(test_screen(), "dryer");
    tile.resize(1, 1, 234, 232);
    drain();
    lv_subject_t* rows = lv_xml_get_subject(nullptr, "dryer_row_count");
    REQUIRE(rows != nullptr);
    CHECK(lv_subject_get_int(rows) == 1);

    ams.set_backend(boxes_one_drying(2, 1'000'000 + 30 * 60));
    ams.sync_from_backend();
    drain();
    CHECK(dryer_model::summary().sources.size() == 2);
    CHECK(lv_subject_get_int(rows) == 2);

    ams.deinit_subjects();
}

namespace {

// Registers one two-chamber standalone dryer for the scope of a test and removes it again.
struct StandaloneDryerScope {
    static constexpr const char* kOwner = "plugin:model-test";

    StandaloneDryerScope() {
        standalone_dryer::StandaloneDryerRegistry::instance().init_subjects();
    }
    ~StandaloneDryerScope() {
        auto& registry = standalone_dryer::StandaloneDryerRegistry::instance();
        registry.remove_owner(kOwner);
        registry.deinit_subjects();
    }

    static std::string add() {
        standalone_dryer::DryerSpec spec;
        spec.id = "vds";
        spec.name = "Test dryer";
        spec.limits = {45.0f, 85.0f, 60, 2880};
        spec.zones = {{"a", "Chamber A"}, {"b", "Chamber B"}};
        standalone_dryer::DryerControl control;
        control.start = [](const std::string&, int, int) { return AmsErrorHelper::success(); };
        control.stop = [](const std::string&) { return AmsErrorHelper::success(); };
        return standalone_dryer::StandaloneDryerRegistry::instance().add_dryer(
            kOwner, std::move(spec), std::move(control));
    }
};

} // namespace

TEST_CASE_METHOD(
    DryerModelFixture,
    "dryer model: a standalone dryer makes the model available with no filament system",
    "[dryer][model][standalone]") {
    StandaloneDryerScope scope;
    dryer_model::refresh(); // attach to the registry's subject, now that it is live
    CHECK_FALSE(gate());

    REQUIRE(StandaloneDryerScope::add().empty());
    drain();

    CHECK(gate());
    const DryerSummary& s = dryer_model::summary();
    REQUIRE(s.sources.size() == 2);
    for (const auto& src : s.sources) {
        CHECK(src.kind == DryerSourceKind::Box);
        CHECK(src.host == printer::ZoneHostKind::Standalone);
    }

    // A row's tap opens that dryer's own box screen.
    PanelWidgetManager::instance().init_widget_subjects();
    PanelWidgetHarness<DryerWidget> tile(test_screen(), "dryer");
    tile.resize(1, 1, 234, 232);
    drain();
    lv_obj_t* row = lv_obj_find_by_name(tile.root(), "dryer_row_0");
    REQUIRE(row != nullptr);
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    drain();
    CHECK(NavigationManager::instance().is_panel_on_top(
        helix::ui::get_ams_environment_overlay().get_root()));
    while (NavigationManager::instance().has_open_overlays()) {
        NavigationManager::instance().go_back();
        drain();
    }
    helix::ui::destroy_static_panels();
    drain();
}

using helix::ui::drying_status_text;

namespace {

DryerInfo running(DryingPhase phase, int remaining_min) {
    DryerInfo d;
    d.supported = true;
    d.active = true;
    d.target_temp_c = 55.0f;
    d.remaining_min = remaining_min;
    d.phase = phase;
    return d;
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "The drying status line says what the dryer is doing",
                 "[ams][dryer][dryer_presentation]") {
    CHECK(drying_status_text(running(DryingPhase::Heating, 205)) == "Heating \xC2\xB7 3:25 left");
    CHECK(drying_status_text(running(DryingPhase::Holding, 205)) == "Drying \xC2\xB7 3:25 left");
    CHECK(drying_status_text(running(DryingPhase::Unknown, 61)) == "Drying \xC2\xB7 1:01 left");

    SECTION("heating with no known target reads as drying") {
        DryerInfo d = running(DryingPhase::Heating, 30);
        d.target_temp_c = 0.0f;
        CHECK(drying_status_text(d) == "Drying \xC2\xB7 30 min left");
    }
    SECTION("a cycle whose end is not known shows no time left") {
        CHECK(drying_status_text(running(DryingPhase::Holding, 0)) == "Drying");
    }
    SECTION("an idle dryer has no status line") {
        DryerInfo d = running(DryingPhase::Heating, 30);
        d.active = false;
        CHECK(drying_status_text(d).empty());
    }
}

TEST_CASE_METHOD(HelixTestFixture, "Every dryer surface labels a preset and a cycle one way",
                 "[ams][dryer][dryer_presentation][dryer_text]") {
    CHECK(drying_preset_label("ABS_ASA", 60.0f, 240) == "ABS/ASA \xC2\xB7 60\xC2\xB0"
                                                        "C \xC2\xB7 4h");
    CHECK(drying_preset_label("PETG", 65.0f, 90) == "PETG \xC2\xB7 65\xC2\xB0"
                                                    "C \xC2\xB7 1.5h");

    CHECK(drying_cycle_text(37.4f, 45.0f, 239) == "37/45\xC2\xB0"
                                                  "C \xC2\xB7 3:59 left");
    // No target yet: the temperature alone; no known end: no time.
    CHECK(drying_cycle_text(24.0f, 0.0f, 192) == "24\xC2\xB0"
                                                 "C \xC2\xB7 3:12 left");
    CHECK(drying_cycle_text(24.0f, 55.0f, 0) == "24/55\xC2\xB0"
                                                "C");
}

// The dryer decisions every filament backend shares (include/dryer_request.h):
// request classification, the refusal it renders, the
// stop-and-restart request and the countdown to a known end. Pure: no I/O.

namespace {

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr float kInf = std::numeric_limits<float>::infinity();

/// The ACE Pro's range.
constexpr DryerLimits kAcePro{35.0f, 55.0f, 720};
/// A 45..60 C unit with the seven-day ceiling.
constexpr DryerLimits kWeekUnit{45.0f, 60.0f, 10080};
/// No temperature bounds stated.
constexpr DryerLimits kUnbounded{0.0f, 0.0f, 10080};
/// A floor and no stated ceiling: judged against DryerInfo's default 70 C.
constexpr DryerLimits kFloorOnly{45.0f, 0.0f, 720};

struct Row {
    const char* name;
    DryerLimits limits;
    float temp_c;
    int duration_min;
    DryerRequestVerdict expected;
};

std::string describe(const DryerRequestVerdict& v) {
    const char* why = v.refusal == DryerRefusal::None          ? "accepted"
                      : v.refusal == DryerRefusal::Temperature ? "refused:temperature"
                                                               : "refused:duration";
    return std::string(why) + " " + std::to_string(v.temp_c) + "C " +
           std::to_string(v.duration_min) + "min";
}

} // namespace

TEST_CASE("classify_dryer_request: limits x requests", "[dryer_request]") {
    using R = DryerRefusal;
    const std::vector<Row> rows = {
        // The range is inclusive of both ends; an accepted request is sent as given.
        {"lowest temperature, shortest cycle", kAcePro, 35.0f, 1, {R::None, 35.0f, 1}},
        {"highest temperature, longest cycle", kAcePro, 55.0f, 720, {R::None, 55.0f, 720}},
        {"a fraction is sent as given", kAcePro, 45.7f, 240, {R::None, 45.7f, 240}},
        {"a seven-day ceiling", kWeekUnit, 55.0f, 10080, {R::None, 55.0f, 10080}},
        // Temperature is judged first.
        {"below the floor", kAcePro, 34.9f, 60, {R::Temperature, 34.9f, 60}},
        {"above the ceiling", kAcePro, 55.1f, 60, {R::Temperature, 55.1f, 60}},
        {"NaN temperature", kAcePro, kNaN, 60, {R::Temperature, kNaN, 60}},
        {"+inf temperature", kAcePro, kInf, 60, {R::Temperature, kInf, 60}},
        {"zero duration", kAcePro, 45.0f, 0, {R::Duration, 45.0f, 0}},
        {"past the longest cycle", kAcePro, 45.0f, 721, {R::Duration, 45.0f, 721}},
        {"both wrong names the temperature", kAcePro, 80.0f, 0, {R::Temperature, 80.0f, 0}},
        // A floor of 0 is unset; a missing ceiling is DryerInfo's default 70 C. A target
        // must still be a finite temperature above 0.
        {"unbounded takes the default ceiling", kUnbounded, 70.0f, 60, {R::None, 70.0f, 60}},
        {"unbounded refuses past the default ceiling",
         kUnbounded,
         70.1f,
         60,
         {R::Temperature, 70.1f, 60}},
        {"unbounded takes a low target", kUnbounded, 5.0f, 60, {R::None, 5.0f, 60}},
        {"unbounded refuses zero", kUnbounded, 0.0f, 60, {R::Temperature, 0.0f, 60}},
        {"unbounded refuses a negative target", kUnbounded, -5.0f, 60, {R::Temperature, -5.0f, 60}},
        {"unbounded refuses NaN", kUnbounded, kNaN, 60, {R::Temperature, kNaN, 60}},
        {"unbounded refuses +inf", kUnbounded, kInf, 60, {R::Temperature, kInf, 60}},
        {"no ceiling takes the default ceiling", kFloorOnly, 70.0f, 60, {R::None, 70.0f, 60}},
        {"no ceiling refuses past the default", kFloorOnly, 95.0f, 60, {R::Temperature, 95.0f, 60}},
        {"no ceiling keeps the floor", kFloorOnly, 44.0f, 60, {R::Temperature, 44.0f, 60}},
    };
    std::vector<std::string> mismatches;
    for (const Row& row : rows) {
        const auto got = classify_dryer_request(row.limits, row.temp_c, row.duration_min);
        if (!(got == row.expected)) {
            mismatches.push_back(std::string(row.name) + ": got " + describe(got) + ", expected " +
                                 describe(row.expected));
        }
    }
    std::string list;
    for (const auto& m : mismatches) {
        list += m + "\n";
    }
    INFO(list);
    CHECK(mismatches.empty());
}
