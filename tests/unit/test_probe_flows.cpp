// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_nav_manager.h"
#include "ui_panel_calibration_zoffset.h"
#include "ui_probe_overlay.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/probe_overlay_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "notice.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "probe_preparation.h"
#include "probe_sensor_manager.h"

#include <array>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::probe_prep::Operation;
using helix::probe_prep::Preparation;
using helix::probe_prep::resolve_from_rules;
using json = nlohmann::json;
using helix::ui::probe_config_display_value;
using helix::ui::probe_config_klipper_default;

namespace {

/// The rule we intend to ship for ZMOD, verbatim in shape.
json zmod_rule(const char* id = "zmod_tare", const char* macro = "LOAD_CELL_TARE") {
    return json{
        {"id", id},
        {"when",
         json::array({json{{"type", "macro_match"}, {"field", "macros"}, {"pattern", macro}}})},
        {"operations",
         json::array({"screws_tilt", "bed_mesh", "probe_accuracy", "z_offset_calibrate"})},
        {"gcode", json::array({macro})},
        {"label", "Zeroing load cell"},
        {"timeout_s", 60},
        {"reason", "load-cell zero drifts with bed screws"},
    };
}

const std::unordered_set<std::string> kZmodMacros = {"LOAD_CELL_TARE", "BED_LEVEL_SCREWS_TUNE",
                                                     "SCREWS_TILT_CALCULATE"};
const std::unordered_set<std::string> kStockMacros = {"SCREWS_TILT_CALCULATE", "G28"};

} // namespace

/**
 * The rename case that drove the design: ship a rule per macro name and let the
 * predicate act as the version detector. Both rules ship; the printer selects.
 */

TEST_CASE("gcode accepts a bare string or an array", "[calibration][probe_prep]") {
    SECTION("string form") {
        json rule = zmod_rule();
        rule["gcode"] = "LOAD_CELL_TARE";
        REQUIRE(
            resolve_from_rules(json::array({rule}), kZmodMacros, {}, Operation::ScrewsTilt).gcode ==
            "LOAD_CELL_TARE");
    }
    SECTION("multi-command array joins with newlines") {
        json rule = zmod_rule();
        rule["gcode"] = json::array({"M104 S130", "M140 S80", "LOAD_CELL_TARE"});
        REQUIRE(
            resolve_from_rules(json::array({rule}), kZmodMacros, {}, Operation::ScrewsTilt).gcode ==
            "M104 S130\nM140 S80\nLOAD_CELL_TARE");
    }
}

/**
 * Fail-closed is the whole safety story here: these rules execute motion and
 * heating on someone's printer. An unrecognised predicate must never be read as
 * "no objection".
 */

TEST_CASE("Malformed rules are skipped without taking the list down", "[calibration][probe_prep]") {
    // A throw here would cost the whole database, the way a bad "version" field
    // once took out printer detection entirely.
    const json rules = json::array({
        json("not even an object"),
        json{{"id", "no_gcode"},
             {"when", json::array({json{{"type", "macro_match"}, {"pattern", "LOAD_CELL_TARE"}}})},
             {"operations", json::array({"screws_tilt"})}},
        json{{"id", "gcode_wrong_type"},
             {"when", json::array({json{{"type", "macro_match"}, {"pattern", "LOAD_CELL_TARE"}}})},
             {"operations", json::array({"screws_tilt"})},
             {"gcode", 42}},
        zmod_rule("good_rule"),
    });

    Preparation p;
    REQUIRE_NOTHROW(p = resolve_from_rules(rules, kZmodMacros, {}, Operation::ScrewsTilt));
    REQUIRE(p.rule_id == "good_rule");
}

TEST_CASE("Non-string entries in a rule's lists are ignored, not fatal",
          "[calibration][probe_prep]") {
    json rule = zmod_rule();
    rule["operations"] = json::array({7, nullptr, "bed_mesh"});
    rule["skip_if_macro_in"] = json::array({5, "OTHER_MACRO"});
    const json rules = json::array({rule});

    CHECK(resolve_from_rules(rules, kZmodMacros, {}, Operation::BedMesh).rule_id == "zmod_tare");
    CHECK(resolve_from_rules(rules, kZmodMacros, {}, Operation::ScrewsTilt).empty());
    CHECK(resolve_from_rules(rules, kZmodMacros, {}, Operation::BedMesh, "other_macro").empty());
    CHECK_FALSE(resolve_from_rules(rules, kZmodMacros, {}, Operation::BedMesh, "5").empty());

    json bad_line = zmod_rule("bad_line");
    bad_line["gcode"] = json::array({"LOAD_CELL_TARE", 3});
    CHECK(resolve_from_rules(json::array({bad_line}), kZmodMacros, {}, Operation::ScrewsTilt)
              .empty());
}

/**
 * skip_if_macro_in: BED_LEVEL_SCREWS_TUNE already tares, and taring twice stops being harmless
 * the moment a rule grows a heat step. object_exists keys a rule off the module object, for a
 * command that is no gcode_macro.
 */
TEST_CASE("A rule stands down for a self-preparing macro, and can key off a module object",
          "[1529][calibration][probe_prep]") {
    json skipping = zmod_rule("skipping");
    skipping["skip_if_macro_in"] = json::array({"BED_LEVEL_SCREWS_TUNE"});
    json by_object = zmod_rule("by_object");
    by_object["when"] = json::array({json{
        {"type", "object_exists"}, {"field", "printer_objects"}, {"pattern", "load_cell_probe"}}});
    json anchored = zmod_rule("anchored");
    anchored["when"] = json::array({json{{"type", "object_exists"}, {"pattern", "^box$"}}});

    struct Row {
        const char* name;
        json rule;
        std::unordered_set<std::string> macros;
        std::vector<std::string> objects;
        Operation op;
        const char* command;
        bool fires;
    };
    const auto tilt = Operation::ScrewsTilt;
    const Row rows[] = {
        {"bare command", skipping, kZmodMacros, {}, tilt, "SCREWS_TILT_CALCULATE", true},
        {"self-preparing macro", skipping, kZmodMacros, {}, tilt, "BED_LEVEL_SCREWS_TUNE", false},
        {"any case", skipping, kZmodMacros, {}, tilt, "bed_level_screws_tune", false},
        {"another operation", skipping, kZmodMacros, {}, Operation::BedMesh, "", true},
        {"object present", by_object, kStockMacros, {"load_cell_probe"}, tilt, "", true},
        {"object absent", by_object, kStockMacros, {"toolhead"}, tilt, "", false},
        {"object in any case", by_object, kStockMacros, {"LOAD_CELL_PROBE"}, tilt, "", true},
        {"anchored, longer name",
         anchored,
         kStockMacros,
         {"gcode_macro BOX_UNLOAD"},
         tilt,
         "",
         false},
        {"anchored, whole name", anchored, kStockMacros, {"box"}, tilt, "", true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const Preparation p = resolve_from_rules(json::array({row.rule}), row.macros, row.objects,
                                                 row.op, row.command);
        CHECK(p.empty() != row.fires);
        if (row.fires) {
            CHECK(p.gcode == "LOAD_CELL_TARE");
        }
    }
}

/**
 * The shipped rules, as data. On COSMOS the load_cell module registers
 * LOAD_CELL_TARE as a command - never a gcode_macro - so macro_match cannot see
 * it and the ZMOD rule is dead data there. The COSMOS rule keys off the
 * load_cell_probe object together with COSMOS's own _COSMOS_SETTINGS macro, so a
 * load cell on any other firmware is not sent a command it may not define.
 * First-match-wins keeps the macro path authoritative when a printer exposes both.
 */
TEST_CASE("Shipped rules: COSMOS tares via its object, the ZMOD via its macro",
          "[1529][calibration][probe_prep]") {
    const json rules = helix::probe_prep::database_rules();
    REQUIRE(rules.is_array());
    REQUIRE(rules.size() >= 2);

    const std::unordered_set<std::string> cosmos = {"_COSMOS_SETTINGS", "SCREWS_TILT_CALCULATE",
                                                    "G28"};
    const std::unordered_set<std::string> other = {"SCREWS_TILT_CALCULATE", "G28"};
    std::unordered_set<std::string> zmod = cosmos;
    zmod.insert("LOAD_CELL_TARE");
    const std::vector<std::string> load_cell = {"load_cell_probe", "toolhead"};

    struct Row {
        const char* name;
        std::unordered_set<std::string> macros;
        std::vector<std::string> objects;
        Operation op;
        const char* rule_id; ///< "" = nothing is sent
    };
    const char* const tare = "cosmos_load_cell_tare";
    const Row rows[] = {
        {"COSMOS probe accuracy", cosmos, load_cell, Operation::ProbeAccuracy, tare},
        {"COSMOS z-offset", cosmos, load_cell, Operation::ZOffsetCalibrate, tare},
        // Only a self-preparing shipped sequence skips it, and that never reaches the rules.
        {"COSMOS screws tilt", cosmos, load_cell, Operation::ScrewsTilt, tare},
        // COSMOS's BED_MESH_CALIBRATE tares the load cell itself.
        {"COSMOS bed mesh", cosmos, load_cell, Operation::BedMesh, ""},
        {"no _COSMOS_SETTINGS, accuracy", other, load_cell, Operation::ProbeAccuracy, ""},
        {"no _COSMOS_SETTINGS, z-offset", other, load_cell, Operation::ZOffsetCalibrate, ""},
        {"no load_cell_probe", cosmos, {"toolhead"}, Operation::ProbeAccuracy, ""},
        {"ZMOD: the macro rule fires first", zmod, load_cell, Operation::ProbeAccuracy,
         "zmod_load_cell_tare"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const Preparation p = resolve_from_rules(rules, row.macros, row.objects, row.op);
        CHECK(p.rule_id == row.rule_id);
        CHECK(p.gcode == (p.rule_id.empty() ? "" : "LOAD_CELL_TARE"));
    }
}

TEST_CASE("resolve() hands the discovered objects and macros to the rules",
          "[1529][calibration][probe_prep]") {
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"load_cell_probe", "gcode_macro _COSMOS_SETTINGS"}));

    const Preparation p = helix::probe_prep::resolve(hw, Operation::ProbeAccuracy);
    REQUIRE(p.rule_id == "cosmos_load_cell_tare");
}

// A PROBE_ACCURACY run whose RPC is lost to the transport still reaches
//        a terminal state the user can see.
//
// The absorb path keeps the gcode_response handler registered because the
// printer may still be measuring. Nothing else in the overlay can conclude the
// run: progress advances only on arriving sample lines, and the handler is
// removed only by a results line, an error line, or the next run. The backstop
// is the one thing that can move the modal out of "measuring"
// (prestonbrown/helixscreen#1543).

namespace {

class ProbeAccuracyFixture : public LVGLTestFixture {
  public:
    ProbeAccuracyFixture() : api_(client_, state_) {
        overlay_.init_subjects();
        overlay_.set_api(&api_);
    }

    ~ProbeAccuracyFixture() override {
        overlay_.set_api(nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Run the armed backstop now instead of waiting out its real budget.
    void fire_backstop() {
        lv_timer_t* timer = ProbeOverlayTestAccess::accuracy_backstop_timer(overlay_);
        REQUIRE(timer != nullptr);
        lv_timer_set_period(timer, 1);
        lv_timer_ready(timer);
        process_lvgl(20);
    }

    static constexpr uint32_t kBackstopMs = 300000;

    MoonrakerClientMock client_{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state_;
    MoonrakerAPIMock api_;
    ProbeOverlay overlay_;
};

} // namespace

TEST_CASE_METHOD(ProbeAccuracyFixture,
                 "a probe accuracy run lost to the transport ends in a state the user can see",
                 "[probe][1543]") {
    ProbeOverlayTestAccess::stage_accuracy_run(overlay_, "probe_accuracy_1");
    REQUIRE(ProbeOverlayTestAccess::accuracy_state(overlay_) == 1); // PROBING

    overlay_.arm_accuracy_backstop("probe_accuracy_1", kBackstopMs);
    fire_backstop();

    CHECK(ProbeOverlayTestAccess::accuracy_state(overlay_) == 3); // ERROR
    CHECK(ProbeOverlayTestAccess::accuracy_error(overlay_).find("probe accuracy") !=
          std::string::npos);
}

TEST_CASE_METHOD(LVGLUITestFixture, "a probe accuracy error line shows the firmware's message",
                 "[probe][firmware_error_envelope]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};
    client.force_next_gcode_dropped_response("PROBE_ACCURACY");

    ProbeOverlay& overlay = get_global_probe_overlay();
    overlay.init_subjects();
    overlay.set_api(&api);
    overlay.handle_probe_accuracy();
    REQUIRE(ProbeOverlayTestAccess::accuracy_state(overlay) == 1); // PROBING

    client.dispatch_gcode_response(
        R"(!! {"coded": "0003-0522-0002-0008", "oneshot": 0, "msg":"Lost communication with MCU 'e0'"})");
    helix::ui::UpdateQueue::instance().drain();

    CHECK(ProbeOverlayTestAccess::accuracy_state(overlay) == 3); // ERROR
    CHECK(ProbeOverlayTestAccess::accuracy_error(overlay) == "Lost communication with MCU 'e0'");

    overlay.set_api(nullptr);
    StaticPanelRegistry::instance().destroy_all();
    helix::ui::UpdateQueue::instance().drain();
}

// Probe config rows for options left out of printer.cfg.
//
// Klipper's configfile.config lists only what printer.cfg sets, so a stock
// [probe] has no x_offset, samples, ... at all. Those rows show the value
// Klipper actually uses, and the edit field starts empty instead of holding
// a placeholder word that would be written back as the value.

TEST_CASE("unset probe options show Klipper's default value", "[probe][config_defaults]") {
    CHECK(probe_config_klipper_default("x_offset") == "0");
    CHECK(probe_config_klipper_default("y_offset") == "0");
    CHECK(probe_config_klipper_default("samples") == "1");
    CHECK(probe_config_klipper_default("speed") == "5");
    CHECK(probe_config_klipper_default("sample_retract_dist") == "2");
    CHECK(probe_config_klipper_default("samples_tolerance") == "0.1");

    CHECK(probe_config_display_value("samples", "") == "1 (Default)");
    CHECK(probe_config_display_value("x_offset", "") == "0 (Default)");
}

// A failed probe config edit reaches the user, not only the log.
//
// The edit modal closes as soon as Save is tapped, so the safe-edit flow's
// failure callback is the only place left to say that nothing was written.
// An error-level log line reaches no one at the screen (prestonbrown/helixscreen#1373).

namespace {

std::atomic<int> g_restarts_announced{0};

void count_announced_restart(const helix::UiRequest&) {
    ++g_restarts_announced;
}

class ProbeEditFixture : public LVGLTestFixture {
  public:
    ProbeEditFixture() : api_(client_, state_) {
        // The settings layer takes no change while the app's Klippy is not ready.
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        helix::ui::set_test_notification_error_hook(
            [this](const std::string& message) { errors_.push_back(message); });
        overlay_.set_api(&api_);
    }

    ~ProbeEditFixture() override {
        if (expect_error_) {
            wait_for_errors(1);
        }
        helix::ui::set_test_notification_error_hook(nullptr);
        overlay_.set_api(nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// The edit runs on a worker and reports back through the UI queue.
    bool wait_for_errors(size_t n) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            helix::ui::UpdateQueue::instance().drain();
            if (errors_.size() >= n) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return errors_.size() >= n;
    }

    MoonrakerClientMock client_{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state_;
    MoonrakerAPIMock api_;
    ProbeOverlay overlay_;
    std::vector<std::string> errors_;
    bool expect_error_ = true;
};

} // namespace

TEST_CASE_METHOD(ProbeEditFixture, "a probe config edit that cannot be applied tells the user",
                 "[probe][config_edit][1373]") {
    // Nothing seeded: the config load itself fails before any edit is attempted.
    ProbeOverlayTestAccess::stage_edit(overlay_, "probe", "z_offset", "1.250");
    ProbeOverlayTestAccess::save(overlay_);

    REQUIRE(wait_for_errors(1));
    CHECK(errors_[0].find("z_offset") != std::string::npos);
}

TEST_CASE_METHOD(ProbeEditFixture, "a probe config edit that took reports no error and reloads",
                 "[probe][config_edit][settings_apply][wiring]") {
    expect_error_ = false;
    client_.set_simulation_speedup(1000.0);
    api_.set_config_files({{"printer.cfg", "[probe]\nz_offset: 1.000\n"}});
    // The restart loads what was written: the save is judged on the value Klipper reports.
    client_.set_config_settings_section("probe", {{"z_offset", 1.25}});
    g_restarts_announced = 0;
    auto* previous = helix::set_ui_request_handler(helix::UiRequestKind::ExpectKlippyRestart,
                                                   &count_announced_restart);
    ProbeOverlayTestAccess::stage_edit(overlay_, "probe", "z_offset", "1.250");
    ProbeOverlayTestAccess::save(overlay_);

    // A RESTART went out for the edit.
    REQUIRE(wait_until(
        [this]() {
            helix::ui::UpdateQueue::instance().drain();
            return g_restarts_announced.load() == 1;
        },
        15000));
    // Let the check that follows the restart finish: a failure raises the error the case
    // rules out.
    REQUIRE(wait_until(
        [this]() {
            helix::ui::UpdateQueue::instance().drain();
            return !ProbeOverlayTestAccess::applying(overlay_);
        },
        15000));
    helix::set_ui_request_handler(helix::UiRequestKind::ExpectKlippyRestart, previous);
    CHECK(errors_.empty());
    CHECK(g_restarts_announced.load() == 1);
    CHECK(api_.get_uploaded_config("printer.cfg").value_or("").find("z_offset: 1.250") !=
          std::string::npos);
}

TEST_CASE_METHOD(ProbeEditFixture, "a probe edit Klipper does not take is reported, not applied",
                 "[probe][config_edit][settings_apply][wiring]") {
    client_.set_simulation_speedup(1000.0);
    api_.set_config_files({{"printer.cfg", "[probe]\nz_offset: 1.000\n"}});
    // Klipper restarts and still reports the old value.
    client_.set_config_settings_section("probe", {{"z_offset", 1.0}});
    ProbeOverlayTestAccess::stage_edit(overlay_, "probe", "z_offset", "1.250");
    ProbeOverlayTestAccess::save(overlay_);

    REQUIRE(wait_for_errors(1));
    CHECK(errors_[0].find("z_offset") != std::string::npos);
}

// The Probe overlay's scan-probe calibrate buttons open the Z-offset
//        calibration flow.
//
// PROBE_EDDY_CURRENT_CALIBRATE, BEACON_CALIBRATE and CARTOGRAPHER_SCAN_CALIBRATE
// put Klipper in a manual probe session that needs jog, Accept and Abort
// controls on the screen. Those live on the Z-offset panel, so each button
// opens it rather than sending the command into a session nothing on the
// screen can finish (#1994).

namespace {

class EddyCalibrateFixture : public LVGLUITestFixture {
  protected:
    EddyCalibrateFixture() {
        for (auto& p : panels_)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels_.data());
        ui_probe_overlay_register_callbacks();

        helix::PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json::array({"probe_eddy_current btt_eddy"}));
        helix::sensors::ProbeSensorManager::instance().discover(hw);
    }

    ~EddyCalibrateFixture() override {
        helix::sensors::ProbeSensorManager::instance().discover(helix::PrinterDiscovery{});
        StaticPanelRegistry::instance().destroy_all();
        settle();
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    /// Click a button bound to @p callback and check the Z-offset panel opened
    /// in IDLE: the run starts from the panel's own Start.
    void expect_opens_zoffset_panel(const char* callback) {
        auto& panel = get_global_zoffset_cal_panel();
        REQUIRE(panel.get_root() == nullptr);

        lv_event_cb_t cb = lv_xml_get_event_cb(nullptr, callback);
        REQUIRE(cb != nullptr);
        lv_obj_t* button = lv_button_create(lv_screen_active());
        lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        settle();

        REQUIRE(panel.get_root() != nullptr);
        CHECK(panel.is_visible());
        CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::IDLE);

        NavigationManager::instance().go_back();
        settle();
    }

    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

} // namespace

TEST_CASE_METHOD(EddyCalibrateFixture,
                 "Probe overlay: each scan-probe Calibrate opens the Z-offset panel",
                 "[probe][zoffset][eddy][1994]") {
    const auto* callback = GENERATE(as<const char*>{}, "on_eddy_calibrate", "on_beacon_calibrate",
                                    "on_carto_scan_cal");
    CAPTURE(callback);
    expect_opens_zoffset_panel(callback);
}
