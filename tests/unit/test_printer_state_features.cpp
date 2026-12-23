// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../../include/printer_calibration_state.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/sensors_forget.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "printer_capabilities_state.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/printer_state_model.h"
#include "src/ui/panel_widgets/printer_state_widget.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

// PrinterState capability answers: the printer-type lookup, answers that
//        arrive before the subjects exist, external z-offset persistence, and the
//        enclosure top.
//
// Tests use set_printer_type_sync(), which calls the internal method directly;
// the async set_printer_type() defers to the main thread.

// Capability answers that arrive before the subjects exist

/**
 * Discovery runs on the WebSocket thread and its answers reach PrinterState
 * through AsyncLifetimeGuard::defer(), so on a fast printer they can land before
 * init_subjects() has run. INIT_SUBJECT_INT then resets the subject to its
 * hardcoded default and the answer is simply lost - and nothing re-runs
 * discovery in a stable session.
 *
 * That is how a connected Spoolman stayed dark for five days on a K2 Plus
 * (2026-08-24, verified on the device): the discovery log said
 * "Spoolman status: connected=true" at +7.8s, subject init ran at +9.5s, and
 * SpoolmanManager - whose observer drops the identity cache behind every slot's
 * vendor and material on the falling edge - never saw availability again.
 */

TEST_CASE("PrinterCapabilitiesState: a force sensor offers pressure advance measuring",
          "[printer_state][capabilities][pa_calibration]") {
    lv_init_safe();
    PrinterCapabilitiesState caps;
    caps.init_subjects(false);
    CapabilityOverrides overrides;

    PrinterDiscovery plain;
    plain.parse_objects(nlohmann::json::array({"extruder"}));
    plain.set_printer_objects({"extruder"});
    overrides.bind_hardware(plain);
    caps.set_hardware(plain, overrides);
    CHECK(lv_subject_get_int(caps.subject(Capability::CanAddPaCal)) == 0);

    PrinterDiscovery sensor;
    sensor.parse_objects(nlohmann::json::array({"extruder", "load_cell_probe"}));
    sensor.set_printer_objects({"extruder", "load_cell_probe"});
    overrides.bind_hardware(sensor);
    caps.set_hardware(sensor, overrides);
    CHECK(lv_subject_get_int(caps.subject(Capability::CanAddPaCal)) == 1);
    CHECK(lv_subject_get_int(caps.subject(Capability::HasPaCal)) == 0);
}

TEST_CASE("PrinterCapabilitiesState: every setter's pre-init answer survives init",
          "[printer_state][capabilities]") {
    lv_init_safe();

    PrinterDiscovery hardware;
    hardware.parse_objects(nlohmann::json::array({"ff_pa", "timelapse"}));
    CapabilityOverrides overrides;
    overrides.bind_hardware(hardware);

    PrinterCapabilitiesState caps;
    caps.set_hardware(hardware, overrides);
    caps.set_has_individual_xyz_homing(false); // subject default is 1
    caps.set_supports_belt_compare(true);
    caps.set_has_chamber_sensor(true);
    caps.set_has_chamber_heater_diagnostics(true);
    caps.set_has_chamber_filter_fan(true);
    caps.set_has_chamber_element_temp(true);
    caps.set_has_chamber_dryer(true);

    caps.init_subjects(false);

    CHECK(lv_subject_get_int(caps.subject(Capability::HasTimelapse)) == 1);
    CHECK(lv_subject_get_int(caps.subject(Capability::HasPaCal)) == 1);
    CHECK(lv_subject_get_int(caps.subject(Capability::HasIndividualXyzHoming)) == 0);
    CHECK(lv_subject_get_int(caps.subject(Capability::SupportsBeltCompare)) == 1);
    CHECK(lv_subject_get_int(caps.subject(Capability::HasChamber)) == 1);
    CHECK(lv_subject_get_int(caps.subject(Capability::HasChamberHeaterDiagnostics)) == 1);
    CHECK(lv_subject_get_int(caps.subject(Capability::HasChamberFilterFan)) == 1);
    CHECK(lv_subject_get_int(caps.subject(Capability::HasChamberElementTemp)) == 1);
    CHECK(lv_subject_get_int(caps.subject(Capability::HasChamberDryer)) == 1);

    caps.deinit_subjects();
}

TEST_CASE("PrinterCapabilitiesState: the ripple check needs an accelerometer and X geometry",
          "[printer_state][capabilities][ripple]") {
    lv_init_safe();
    PrinterDiscovery hardware;
    hardware.parse_config_keys(nlohmann::json{{"adxl345", nlohmann::json::object()}});
    hardware.set_kinematics("corexy");
    CapabilityOverrides overrides;
    PrinterCapabilitiesState caps;
    caps.init_subjects(false);

    caps.set_hardware(hardware, overrides);
    CHECK(lv_subject_get_int(caps.subject(Capability::SupportsRippleCheck)) == 0);
    hardware.parse_stepper_geometry(nlohmann::json{{"stepper_x", {{"rotation_distance", 40}}}});
    caps.set_hardware(hardware, overrides);
    CHECK(lv_subject_get_int(caps.subject(Capability::SupportsRippleCheck)) == 1);
    caps.deinit_subjects();
}

// External z-offset persistence override (prestonbrown/helixscreen#1401)

// Refuting an over-matched persistence provider (prestonbrown/helixscreen#1401)
//
// One provider row is keyed on the SET_GCODE_OFFSET wrapper object, which
// proves a wrapper is installed but not that it stores the offset - benign
// wrappers (logging, clamping, per-tool offsets) are a standard pattern.
// Discovery latches FIRMWARE_MANAGED on the match anyway, because losing the
// Save button is recoverable and the opposite mistake is not. update_from_status
// is where a frame that PROVES the store is absent releases the latch.

namespace {

/// A printer whose objects list carries the given gcode macros.
helix::PrinterDiscovery discovery_with_macros(std::initializer_list<const char*> macros) {
    nlohmann::json objects = nlohmann::json::array();
    objects.push_back("gcode_move");
    objects.push_back("toolhead");
    for (const char* m : macros) {
        objects.push_back(std::string("gcode_macro ") + m);
    }
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// A save_variables status frame carrying exactly the given variables dict.
nlohmann::json save_variables_frame(const nlohmann::json& variables) {
    return nlohmann::json{{"save_variables", nlohmann::json{{"variables", variables}}}};
}

} // namespace

TEST_CASE("PrinterState: a status frame without the store refutes a wrapper-only match",
          "[printer_state][capabilities][1401]") {
    LVGLTestFixture fixture;

    helix::PrinterState state;
    state.init_subjects(false);
    state.set_hardware(discovery_with_macros({"SET_GCODE_OFFSET"}));

    // An unknown printer resolves to probe/endstop, so the stand-down below is
    // visible rather than the type's own answer.
    state.set_printer_type_sync("Unknown Printer");
    REQUIRE(state.profile_state().z_offset_calibration_strategy() !=
            ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);

    // Discovery latches on the wrapper object - conservative by design.
    state.set_z_offset_external_persistence_internal("Helper-Script");
    REQUIRE(state.profile_state().z_offset_calibration_strategy() ==
            ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    REQUIRE(lv_subject_get_int(state.profile_state().get_z_offset_can_save_subject()) == 0);

    // The save_variables store arrives complete, carrying someone else's
    // variables and no `zoffset` key: save-zoffset.cfg is not installed, the
    // wrapper stores nothing, and Save Z Offset must come back.
    state.update_from_status(save_variables_frame(nlohmann::json{{"lan_clients", 7}}));

    CHECK(state.profile_state().z_offset_calibration_strategy() !=
          ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    CHECK(lv_subject_get_int(state.profile_state().get_z_offset_can_save_subject()) == 1);

    // One-shot: further frames of the same shape find nothing latched and must
    // not thrash the strategy back and forth.
    state.update_from_status(save_variables_frame(nlohmann::json::object()));
    CHECK(state.profile_state().z_offset_calibration_strategy() !=
          ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    CHECK(lv_subject_get_int(state.profile_state().get_z_offset_can_save_subject()) == 1);
}

// The damaging direction: re-enabling Save Z Offset on a printer that really persists folds the
// offset into the probe and the firmware re-applies it at boot, growing the probe offset by the
// full offset on every save cycle until the nozzle is on the bed.
TEST_CASE("PrinterState: a frame that does not prove the store absent keeps the stand-down",
          "[printer_state][capabilities][1401]") {
    LVGLTestFixture fixture;
    struct Row {
        const char* name;
        const char* macro;
        const char* provider;
        nlohmann::json frame;
    };
    const Row rows[] = {
        {"a real value", "SET_GCODE_OFFSET", "Helper-Script",
         save_variables_frame({{"zoffset", {{"z", -0.475}}}})},
        {"installed, never used", "SET_GCODE_OFFSET", "Helper-Script",
         save_variables_frame({{"zoffset", {{"z", nullptr}}}})},
        {"no save_variables in this delta",
         "SET_GCODE_OFFSET",
         "Helper-Script",
         {{"gcode_move", {{"speed", 100.0}}}}},
        {"save_variables without variables",
         "SET_GCODE_OFFSET",
         "Helper-Script",
         {{"save_variables", nlohmann::json::object()}}},
        // SAVE_ZMOD_DATA belongs to one firmware, so no frame argues with it.
        {"ZMOD", "SAVE_ZMOD_DATA", "ZMOD", save_variables_frame({{"lan_clients", 7}})},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::PrinterState state;
        state.init_subjects(false);
        state.set_hardware(discovery_with_macros({row.macro}));
        state.set_printer_type_sync("Unknown Printer");
        state.set_z_offset_external_persistence_internal(row.provider);
        REQUIRE(state.profile_state().z_offset_calibration_strategy() ==
                ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);

        state.update_from_status(row.frame);

        CHECK(state.profile_state().z_offset_calibration_strategy() ==
              ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
        CHECK(lv_subject_get_int(state.profile_state().get_z_offset_can_save_subject()) == 0);
    }
}

namespace {

PrinterDiscovery discovery_with(const json& objects) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

const json kTopFitted = {{"purifier", {{"power_detected", true}, {"mode", 0}}}};

} // namespace

TEST_CASE("PrinterState: the enclosure top follows status frames",
          "[printer_state][enclosure_top]") {
    helix::test::SensorsForget forget;
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto& caps = state.capabilities_state();
    const json u1_objects = {"purifier", "fm175xx_reader", "tool"};

    SECTION("discovery, then the first frame") {
        state.set_hardware(discovery_with(u1_objects));
        REQUIRE_FALSE(caps.enclosure_top_fitted());

        state.update_from_status(kTopFitted);
        CHECK(caps.enclosure_top_fitted());

        // Delta frames that do not carry the flag keep the last report.
        state.update_from_status({{"purifier", {{"inner_fan_rpm", 1500.0}}}});
        CHECK(caps.enclosure_top_fitted());
        state.update_from_status({{"extruder", {{"temperature", 25.0}}}});
        CHECK(caps.enclosure_top_fitted());

        state.update_from_status({{"purifier", {{"power_detected", false}}}});
        CHECK_FALSE(caps.enclosure_top_fitted());

        // A second printer of the same kind starts from its own first frame.
        state.update_from_status(kTopFitted);
        REQUIRE(caps.enclosure_top_fitted());
        state.set_hardware(discovery_with(u1_objects));
        CHECK_FALSE(caps.enclosure_top_fitted());
    }

    SECTION("a frame before discovery, then the subscribe response's status") {
        // A live frame can reach PrinterState while it still holds the previous
        // printer's discovery; discovery then dispatches the subscribe
        // response's whole-object status after set_hardware.
        state.set_hardware(discovery_with({"extruder"}));
        state.update_from_status(kTopFitted);
        CHECK_FALSE(caps.enclosure_top_fitted());

        state.set_hardware(discovery_with(u1_objects));
        CHECK_FALSE(caps.enclosure_top_fitted());
        state.update_from_status(kTopFitted);
        CHECK(caps.enclosure_top_fitted());
    }

    SECTION("a purifier on another printer is not an enclosure top") {
        state.set_hardware(discovery_with({"purifier", "extruder"}));
        state.update_from_status(kTopFitted);
        CHECK_FALSE(caps.enclosure_top_fitted());
    }
}

// Z-offset strategy from the discovered Z endstop

namespace {

/// A discovery snapshot: a probe when @p probe, stepper_z position_endstop
/// when @p endstop_mm is set, and the given kinematics.
helix::PrinterDiscovery z_homing_discovery(bool probe, std::optional<double> endstop_mm,
                                           const char* kinematics) {
    helix::PrinterDiscovery hw;
    nlohmann::json objects = nlohmann::json::array({"gcode_move", "toolhead"});
    if (probe) {
        objects.push_back("probe");
    }
    hw.parse_objects(objects);
    hw.parse_config_keys(nlohmann::json{{"printer", {{"kinematics", kinematics}}}});
    nlohmann::json stepper_z = nlohmann::json::object();
    if (endstop_mm) {
        stepper_z["position_endstop"] = *endstop_mm;
    }
    hw.parse_z_position_endstop(nlohmann::json{{"stepper_z", stepper_z}});
    return hw;
}

} // namespace

TEST_CASE("PrinterState: a Z endstop reading that lands after discovery re-resolves",
          "[printer_state][capabilities][zoffset_strategy]") {
    LVGLTestFixture fixture;
    helix::PrinterState state;
    state.init_subjects(false);
    state.set_hardware(z_homing_discovery(true, std::nullopt, "corexy"));
    state.set_printer_type_sync("Unknown Printer");
    REQUIRE(state.profile_state().z_offset_calibration_strategy() ==
            ZOffsetCalibrationStrategy::PROBE_CALIBRATE);

    state.set_z_position_endstop_known_internal(true);
    CHECK(state.profile_state().z_offset_calibration_strategy() ==
          ZOffsetCalibrationStrategy::ENDSTOP);

    state.set_z_position_endstop_known_internal(false);
    CHECK(state.profile_state().z_offset_calibration_strategy() ==
          ZOffsetCalibrationStrategy::PROBE_CALIBRATE);
}

// Tests for the "blocking non-print operation in progress" signal.
//
// PrinterState::is_blocking_operation_active() is the predicate that a later
// send-boundary guard uses to refuse discretionary g-code (fan/temp/LED/moves)
// while the printer is executing a blocking non-print op (G28, BED_MESH_CALIBRATE,
// QGL, PROBE_ACCURACY, manual probe, long macro).
//
// Signal =
//     (idle_timeout.state == "Printing" AND print_job_state NOT IN {PRINTING, PAUSED})
//     OR manual_probe.is_active
//
// The idle_timeout.state == "Printing" flag is Klipper's canonical busy indicator,
// true for the whole duration of ANY blocking command issued from idle. Excluding
// real file prints (PRINTING/PAUSED) keeps mid-print fan/temp tweaks working.
//
// These tests drive the underlying subjects directly (no mock idle_timeout
// plumbing) and also exercise the JSON parse path in
// PrinterCalibrationState::update_from_status via PrinterState::update_from_status.

namespace {

class BlockingOpFixture : public LVGLTestFixture {
  public:
    BlockingOpFixture() {
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
    }

    // Every case here means "a blocking op is under way", i.e. one that has
    // already outlasted the IdleTimeoutBusy settle window. Back-date the
    // debounce so these read as sustained rather than just-started; the settle
    // behaviour itself is covered in test_idle_behavior.cpp.
    void set_idle_timeout_printing(int v) {
        helix::PrinterStateTestAccess::set_sustained_idle_timeout_printing(state, v != 0);
    }

    void set_manual_probe(int v) {
        lv_subject_set_int(state.calibration_state().get_manual_probe_active_subject(), v);
    }

    void set_print_state(PrintJobState s) {
        lv_subject_set_int(state.print_state().get_print_state_enum_subject(), static_cast<int>(s));
    }

    PrinterState state;
};

} // namespace

// Case 3: once-per-episode busy-queue toast latch (#1108)
//
// When benign discretionary gcode queues behind a blocking op, the guard should
// tell the user ONCE per episode, not once per command. claim_busy_queue_toast()
// returns true for the first claim after the op starts, false thereafter, and
// re-arms on the op's falling edge (idle_timeout Ready, or manual_probe inactive).

TEST_CASE_METHOD(BlockingOpFixture, "claim_busy_queue_toast fires once per blocking episode",
                 "[printer_state][busy_guard]") {
    // The re-arm consults is_blocking_operation_active(), which excludes real file
    // prints — keep the fixture in a non-print state so the blocking signals apply.
    set_print_state(PrintJobState::STANDBY);

    auto idle_timeout = [&](const char* s) {
        state.update_from_status(nlohmann::json{{"idle_timeout", {{"state", s}}}});
    };
    auto manual_probe = [&](bool active) {
        state.update_from_status(nlohmann::json{{"manual_probe", {{"is_active", active}}}});
    };

    SECTION("idle_timeout episode: claimed once, then re-armed after it ends") {
        idle_timeout("Printing"); // episode 1 begins
        CHECK(state.calibration_state().claim_busy_queue_toast());
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());

        idle_timeout("Ready");    // op flushes -> re-arm
        idle_timeout("Printing"); // episode 2 begins
        CHECK(state.calibration_state().claim_busy_queue_toast());
    }

    SECTION("manual-probe episode re-arms once it clears") {
        manual_probe(true); // probe episode begins (idle_timeout stays Ready/0)
        CHECK(state.calibration_state().claim_busy_queue_toast());
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());

        manual_probe(false); // probe done -> composite clears -> re-arm
        manual_probe(true);  // new probe episode
        CHECK(state.calibration_state().claim_busy_queue_toast());
    }

    SECTION("idle_timeout bounce mid manual-probe does NOT re-toast (composite episode)") {
        // A PROBE_CALIBRATE / TESTZ session: manual_probe holds the block, but
        // idle_timeout bounces Printing->Ready between TESTZ moves. That bounce must
        // NOT re-arm the toast — it is still one episode (#1108 review, Finding 1).
        manual_probe(true);
        idle_timeout("Printing");
        CHECK(state.calibration_state().claim_busy_queue_toast()); // first tap -> toast
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());

        idle_timeout("Ready"); // idle bounce, probe still active
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast()); // STILL suppressed
        idle_timeout("Printing");                                        // next TESTZ move
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast()); // STILL the same episode

        // Episode ends only when BOTH signals clear.
        manual_probe(false);
        idle_timeout("Ready");
        idle_timeout("Printing"); // a fresh homing/leveling episode
        CHECK(state.calibration_state().claim_busy_queue_toast());
    }
}

// Klippy-volatile state (#1129)

TEST_CASE("PrinterState: per-extruder subjects are independent", "[printer_state][filament_used]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    SubjectLifetime lt0, lt2;
    auto* subj0 = state.print_state().get_extruder_filament_used_subject(0, lt0);
    auto* subj2 = state.print_state().get_extruder_filament_used_subject(2, lt2);
    REQUIRE(subj0 != nullptr);
    REQUIRE(subj2 != nullptr);
    REQUIRE(subj0 != subj2);

    json status;
    status["extruder"]["filament_used"] = 100.0;
    status["extruder2"]["filament_used"] = 250.0;
    state.update_from_status(status);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(lv_subject_get_int(subj0) == 100);
    REQUIRE(lv_subject_get_int(subj2) == 250);
}

TEST_CASE("PrinterState: per-extruder SubjectLifetime expires on deinit_subjects (L077)",
          "[printer_state][filament_used]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Acquire the lifetime token observers would hold. The dynamic-subject
    // contract says tearing down the owner must signal death so ObserverGuard
    // skips lv_observer_delete() on the about-to-be-freed subject.
    SubjectLifetime lifetime;
    auto* subj = state.print_state().get_extruder_filament_used_subject(1, lifetime);
    REQUIRE(subj != nullptr);
    REQUIRE(static_cast<bool>(lifetime));
    REQUIRE(*lifetime == true);

    // A weak copy proves the shared_ptr was actually destroyed (not just
    // reassigned) when the state tore down its subjects.
    std::weak_ptr<bool> weak_alive = lifetime;
    REQUIRE_FALSE(weak_alive.expired());

    // Tearing down the owner must:
    //   (a) flip *lifetime to false so other holders see the subject dead
    //   (b) drop the owner's strong ref so weak_ptrs expire once callers release
    state.deinit_subjects();

    REQUIRE(*lifetime == false);
    lifetime.reset();
    REQUIRE(weak_alive.expired());

    // Re-init creates fresh subjects; the old pointer is stale and not
    // reused, but a new accessor returns a valid (non-null) subject.
    state.init_subjects(false);
    SubjectLifetime new_lifetime;
    auto* new_subj = state.print_state().get_extruder_filament_used_subject(1, new_lifetime);
    REQUIRE(new_subj != nullptr);
    REQUIRE(static_cast<bool>(new_lifetime));
}

// The Printer State home widget: the machine-status classification, and the bound
// outcome against the real subjects, fonts and XML.
//
// Boxes are tile sizes from a live grid at 800x480: 55x54 (0.5x0.5), 114x54 (1x0.5) and
// 234x54 (2x0.5).

namespace {

struct PrinterStateFixture : public LVGLUITestFixture {
    PrinterStateFixture() {
        printer_state_model::init_subjects();
        state().set_printer_connection_state(static_cast<int>(ConnectionState::CONNECTED), "");
        state().set_klippy_state_sync(KlippyState::READY);
        set_job("standby");
    }
    ~PrinterStateFixture() override {
        set_job("standby");
    }

    void set_job(const char* job) {
        state().update_from_status({{"print_stats", {{"state", job}}}});
        drain();
    }
    void set_connection(ConnectionState conn) {
        state().set_printer_connection_state(static_cast<int>(conn), "");
        drain();
    }
    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

/// Which word the tile shows (its label's name less the prefix), or "" when none.
std::string shown_word(PanelWidgetHarnessBase& h) {
    lv_obj_t* words = h.child("printer_state_words");
    REQUIRE(words != nullptr);
    if (lv_obj_is_hidden(words)) {
        return "";
    }
    std::string shown;
    int visible = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(words); ++i) {
        lv_obj_t* w = lv_obj_get_child(words, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(w)) {
            ++visible;
            shown = lv_obj_get_name(w) + std::string_view("printer_state_word_").size();
        }
    }
    CHECK(visible == 1);
    return shown;
}

} // namespace

TEST_CASE_METHOD(PrinterStateFixture, "printer_state: a narrow tile shows the dot alone",
                 "[printer_state][widget_size]") {
    PanelWidgetHarness<PrinterStateWidget> h(test_screen(), "printer_state", state());
    set_job("printing");

    h.resize(1, 1, 55, 54);
    CHECK(shown_word(h).empty());
    CHECK_FALSE(lv_obj_is_hidden(h.child("printer_state_dot")));
    CHECK(h.widget().fits_at(55, 54));

    h.resize(2, 1, 114, 54);
    CHECK(shown_word(h) == "printing");

    // A box that holds "Idle" but not "Printing": the state changing in place re-decides.
    set_job("standby");
    h.resize(1, 1, 75, 54);
    REQUIRE(shown_word(h) == "idle");
    set_job("printing");
    CHECK(shown_word(h).empty());
    set_job("standby");
    CHECK(shown_word(h) == "idle");
}
