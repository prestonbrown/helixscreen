// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/filament_slot_override_store_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_device_action_value.h"
#include "ams_error.h"
#include "ams_types.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_source_store.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/qidi_box_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"
#include "test_helpers/update_queue_test_access.h"
#include "text_io.h"
#include "ui/ams_drawing_utils.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsAction;
using helix::AmsBackendQidi;
using helix::AmsType;
using helix::DryerInfo;
using helix::kAmsDefaultSlotColor;
using helix::PathTopology;
using helix::QidiBoxTestAccess;
using helix::SlotInfo;
using helix::SlotStatus;

using json = nlohmann::json;

// Subclass that captures execute_gcode() invocations so write-path tests
// can assert the exact gcode emitted without needing a real Moonraker.
class RecordingQidiBackend : public AmsBackendQidi {
  public:
    explicit RecordingQidiBackend(helix::IMoonrakerAPI* api = nullptr)
        : AmsBackendQidi(api, nullptr) {}
    helix::AmsError execute_gcode(const std::string& gcode) override {
        if (fail_dispatch) {
            return helix::AmsErrorHelper::not_supported("fixture dispatch failure");
        }
        sent.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    // The completion form records each line of the script; `reject` answers
    // as Klipper does when a command raises, after the send.
    helix::AmsError execute_gcode(const std::string& gcode,
                                  helix::SharedCallback<void()> on_complete,
                                  helix::SharedCallback<void(const MoonrakerError&)> on_error,
                                  bool /*silent*/) override {
        if (fail_dispatch) {
            return helix::AmsErrorHelper::not_supported("fixture dispatch failure");
        }
        for (const auto line : helix::text_io::lines(gcode)) {
            sent.emplace_back(line);
        }
        if (hold) {
            held_complete = on_complete;
            held_error = on_error;
        } else if (reject) {
            if (on_error) {
                MoonrakerError err;
                err.message = "rejected";
                on_error(err);
            }
        } else if (on_complete) {
            on_complete();
        }
        return helix::AmsErrorHelper::success();
    }
    bool reject = false;
    // While set, a completion form's answer waits for the test to fire it.
    bool hold = false;
    helix::SharedCallback<void()> held_complete;
    helix::SharedCallback<void(const MoonrakerError&)> held_error;
    // While set, every dispatch fails - for the writes whose echo can never
    // arrive because the command never reached the box.
    bool fail_dispatch = false;
    std::vector<std::string> sent;

    // The lines of `sent` as the one script they were.
    [[nodiscard]] std::string script() const {
        std::string out;
        for (const auto& line : sent) {
            out += (out.empty() ? "" : "\n") + line;
        }
        return out;
    }
};

// Clear Spool as the slot menu runs it: the cleared edit, which writes the
// Box's own clear, then the lane half.
static void clear_as_the_menu_does(helix::AmsBackend& backend, int slot) {
    SlotInfo cleared = backend.get_slot_info(slot);
    cleared.material.clear();
    cleared.color_rgb = kAmsDefaultSlotColor;
    cleared.brand.clear();
    cleared.clear_spoolman_link();
    (void)backend.commit_user_edit(slot, backend.get_slot_info(slot), cleared);
    backend.clear_slot_override(slot);
}

// Build a Moonraker-shaped status notification carrying save_variables.
static json make_save_variables_notification(const json& variables) {
    return json{{"save_variables", json{{"variables", variables}}}};
}

// =====================================================================
// Type identification — pin down what the stub already advertises so
// later refactors don't silently change it.
// =====================================================================

TEST_CASE("QIDI Box type identification", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    REQUIRE(backend.get_type() == AmsType::QIDI_BOX);
    REQUIRE(backend.get_topology() == PathTopology::HUB);
}

TEST_CASE("QIDI Box default system_info shape", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    auto info = backend.get_system_info();

    REQUIRE(info.type == AmsType::QIDI_BOX);
    REQUIRE(info.total_slots == 4);
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slot_count == 4);
    REQUIRE(info.units[0].topology == PathTopology::HUB);
    // Only an explicit enable_box=0 disconnects the unit; one that has not
    // reported yet reads connected, so the UI does not flash "Disconnected".
    REQUIRE(info.units[0].connected);
}

// =====================================================================
// parse_save_variables: enable_box gate
// =====================================================================
// `box_extras.py` reads `save_variables.variables.enable_box` and treats
// 0 as "Box installed but disabled" / 1 as "Box active." Mirror that
// onto AmsUnit::connected so the UI can show the right state.

TEST_CASE("QIDI Box parse_save_variables: enable_box drives the unit's connection",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(backend, json{{"enable_box", 0}});
    REQUIRE_FALSE(backend.get_system_info().units[0].connected);

    QidiBoxTestAccess::parse_vars(backend, json{{"enable_box", 1}});

    REQUIRE(backend.get_system_info().units[0].connected);
    // The box publishes no toolhead sensor.
    CHECK_FALSE(backend.get_system_info().units[0].has_toolhead_sensor);
}

// =====================================================================
// parse_save_variables: box_count resizes the system
// =====================================================================
// `box_detect.py` writes save_variables.variables.box_count whenever USB
// enumeration changes. Each physical box = 4 slots, chainable up to 4
// boxes / 16 slots. The backend must model one AmsUnit per physical box so
// the UI stacks boxes instead of drawing one clipped slot row.

TEST_CASE("QIDI Box parse_save_variables: box_count=2 expands to two 4-slot units",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    REQUIRE(backend.get_system_info().total_slots == 4);

    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 2}});

    auto info = backend.get_system_info();
    REQUIRE(info.total_slots == 8);
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[0].slot_count == 4);
    REQUIRE(info.units[1].slot_count == 4);
    REQUIRE(info.units[0].first_slot_global_index == 0);
    REQUIRE(info.units[1].first_slot_global_index == 4);

    for (const auto& unit : info.units) {
        for (size_t i = 0; i < unit.slots.size(); ++i) {
            REQUIRE(unit.slots[i].slot_index == static_cast<int>(i));
            REQUIRE(unit.slots[i].global_index ==
                    unit.first_slot_global_index + static_cast<int>(i));
        }
    }
}

TEST_CASE("QIDI Box parse_save_variables: box_count=0 removes all physical units",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 0}});

    auto info = backend.get_system_info();
    REQUIRE(info.total_slots == 0);
    REQUIRE(info.units.empty());
}

TEST_CASE("QIDI Box parse_save_variables: box_count=4 expands to sixteen slots",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 4}});

    auto info = backend.get_system_info();
    REQUIRE(info.total_slots == 16);
    REQUIRE(info.units.size() == 4);
    for (int unit = 0; unit < 4; ++unit) {
        REQUIRE(info.units[static_cast<size_t>(unit)].slot_count == 4);
        REQUIRE(info.units[static_cast<size_t>(unit)].first_slot_global_index == unit * 4);
    }
}

// Every QIDI Box feeds the printer's one extruder, so the overview draws one
// toolhead with each box routed into it.
TEST_CASE("QIDI Box: four boxes converge on one toolhead in the system path layout",
          "[ams][qidi_box][tool_layout][ams_draw]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 4}});

    const auto layout = ams_draw::compute_system_tool_layout(backend.get_system_info(), &backend);

    CHECK(layout.total_physical_tools == 1);
    REQUIRE(layout.units.size() == 4);
    for (const auto& unit : layout.units) {
        CHECK(unit.tool_count == 1);
        CHECK(unit.first_physical_tool == 0);
    }
}

// =====================================================================
// parse_save_variables: per-slot state from slot<N> values
// =====================================================================
// box_stepper.py writes save_variables.variables.slot<N> as the slot's
// state machine cursor. From box_stepper.py LED-state mapping:
//   0   = empty / no filament
//   1   = filament loaded in box, retracted (available)
//   2   = filament loaded all the way to extruder
//   3   = mid-transition (loading/unloading in progress)
//   -1  = slot load failed
//   -2  = extruder load failed
//   -3  = runout-during-print detected by motion sensor

TEST_CASE("QIDI Box per-slot positive states map to SlotStatus", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"slot0", 0}, // empty
                                               {"slot1", 1}, // available (parked in box)
                                               {"slot2", 2}, // loaded to extruder
                                               {"slot3", 3}, // mid-transition
                                           });

    auto info = backend.get_system_info();
    REQUIRE(info.units[0].slots[0].status == SlotStatus::EMPTY);
    REQUIRE(info.units[0].slots[1].status == SlotStatus::AVAILABLE);
    REQUIRE(info.units[0].slots[2].status == SlotStatus::LOADED);
    // Mid-transition: show as AVAILABLE so UI doesn't flicker — the
    // foreground action belongs on system_info_.action, not slot status.
    REQUIRE(info.units[0].slots[3].status == SlotStatus::AVAILABLE);
}

TEST_CASE("QIDI Box per-slot negative states map to BLOCKED", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    SECTION("-1 = slot load failed") {
        QidiBoxTestAccess::parse_vars(backend, json{{"slot0", -1}});
        REQUIRE(backend.get_system_info().units[0].slots[0].status == SlotStatus::BLOCKED);
    }
    SECTION("-2 = extruder load failed") {
        QidiBoxTestAccess::parse_vars(backend, json{{"slot0", -2}});
        REQUIRE(backend.get_system_info().units[0].slots[0].status == SlotStatus::BLOCKED);
    }
    SECTION("-3 = runout-during-print") {
        QidiBoxTestAccess::parse_vars(backend, json{{"slot0", -3}});
        REQUIRE(backend.get_system_info().units[0].slots[0].status == SlotStatus::BLOCKED);
    }
}

// =====================================================================
// parse_save_variables: value_t<N> tool->slot mapping
// =====================================================================
// box_extras.py stores tool mappings as save_variables.variables.value_t<N>
// with value "slot<M>". This means "tool N prints from slot M." Default
// (when value_t<N> is missing) is tool N = slot N, which the resize
// code already establishes.

TEST_CASE("QIDI Box parse_save_variables: value_t<N>=slot<M> maps tool N to slot M",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"value_t0", "slot2"},
                                               {"value_t1", "slot3"},
                                           });

    auto info = backend.get_system_info();
    REQUIRE(info.units[0].slots[2].mapped_tool == 0);
    REQUIRE(info.units[0].slots[3].mapped_tool == 1);
}

// =====================================================================
// handle_status routes save_variables changes through to parse
// =====================================================================
// Moonraker delivers save_variables changes inside notify_status_update as
// `{"save_variables": {"variables": {...}}}`. The backend must extract the
// inner variables payload and feed it to parse_save_variables so live
// updates flow through.

TEST_CASE("QIDI Box handle_status_update applies save_variables changes", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(backend, json{{"enable_box", 0}});
    REQUIRE_FALSE(backend.get_system_info().units[0].connected);

    QidiBoxTestAccess::handle_status(backend, make_save_variables_notification(json{
                                                  {"enable_box", 1},
                                                  {"box_count", 2},
                                              }));

    auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[0].connected);
    REQUIRE(info.units[1].connected);
    REQUIRE(info.total_slots == 8);
}

TEST_CASE("QIDI Box handle_status_update ignores unrelated keys", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    // Notification without save_variables shouldn't touch state.
    QidiBoxTestAccess::handle_status(backend,
                                     json{{"toolhead", {{"position", json::array({0, 0, 0, 0})}}}});

    REQUIRE(backend.get_system_info().units[0].connected);
    REQUIRE(backend.get_system_info().total_slots == 4);
}

// =====================================================================
// last_load_slot: which slot is currently in the extruder
// =====================================================================
// box_extras.py is the source of truth for "which slot is loaded right
// now." Per-slot `slot<N>=2` is the secondary signal (and may be stale
// after error recovery). When last_load_slot is set, that slot must be
// LOADED and no other slot should claim LOADED.

TEST_CASE("QIDI Box last_load_slot promotes a single slot to LOADED", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"slot0", 1}, // available
                                               {"slot1", 1}, // available
                                               {"slot2", 1}, // available
                                               {"slot3", 1}, // available
                                               {"last_load_slot", "slot2"},
                                           });

    auto info = backend.get_system_info();
    REQUIRE(info.units[0].slots[0].status == SlotStatus::AVAILABLE);
    REQUIRE(info.units[0].slots[1].status == SlotStatus::AVAILABLE);
    REQUIRE(info.units[0].slots[2].status == SlotStatus::LOADED);
    REQUIRE(info.units[0].slots[3].status == SlotStatus::AVAILABLE);
}

TEST_CASE("QIDI Box last_load_slot=slot-1 means nothing is in the extruder", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    // Seed slot2 as loaded, then explicitly clear via last_load_slot
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"slot2", 2}, // claims LOADED
                                               {"last_load_slot", "slot-1"},
                                           });

    REQUIRE(backend.get_system_info().units[0].slots[2].status == SlotStatus::AVAILABLE);
}

// =====================================================================
// parse_save_variables: RFID per-slot indices
// =====================================================================
// box_extras.py writes save_variables.variables.filament_slot<N> (1-99,
// index into officiall_filas_list.cfg), color_slot<N> (1-24, index into
// the color palette), and vendor_slot<N> (always 1 in the wild so far).
// The backend captures the raw IDs into a private side-table; resolution
// to material/color happens in a follow-up cycle once the cfg resolver
// lands.

TEST_CASE("QIDI Box filament_slot<N> captures raw RFID material index", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"filament_slot0", 42},
                                               {"filament_slot1", 7},
                                           });

    REQUIRE(QidiBoxTestAccess::filament_id(backend, 0) == 42);
    REQUIRE(QidiBoxTestAccess::filament_id(backend, 1) == 7);
    // Unset slots default to 0 (= unknown).
    REQUIRE(QidiBoxTestAccess::filament_id(backend, 2) == 0);
    REQUIRE(QidiBoxTestAccess::filament_id(backend, 3) == 0);
}

TEST_CASE("QIDI Box color_slot<N> captures raw RFID color index", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"color_slot0", 3},  // some palette index
                                               {"color_slot2", 24}, // max palette index
                                           });

    REQUIRE(QidiBoxTestAccess::color_id(backend, 0) == 3);
    REQUIRE(QidiBoxTestAccess::color_id(backend, 2) == 24);
    REQUIRE(QidiBoxTestAccess::color_id(backend, 1) == 0);
}

TEST_CASE("QIDI Box vendor_slot<N> captures raw RFID vendor index", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"vendor_slot0", 1},
                                               {"vendor_slot3", 1},
                                           });

    REQUIRE(QidiBoxTestAccess::vendor_id(backend, 0) == 1);
    REQUIRE(QidiBoxTestAccess::vendor_id(backend, 3) == 1);
    REQUIRE(QidiBoxTestAccess::vendor_id(backend, 1) == 0);
}

TEST_CASE("QIDI Box RFID side-table resizes with box_count", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"box_count", 2},
                                               {"filament_slot7", 99},
                                           });

    REQUIRE(QidiBoxTestAccess::filament_id(backend, 7) == 99);
    REQUIRE(QidiBoxTestAccess::filament_id(backend, 0) == 0);
}

// =====================================================================
// handle_status: heater_box drying state + aht20_f humidity
// =====================================================================
// The QIDI Box has per-box drying: heater_generic heater_box<N> provides
// temperature + target, aht20_f heater_box<N> provides humidity. Each physical
// box is modeled as its own AmsUnit so the UI can show the matching env data.

TEST_CASE("QIDI Box heater_generic heater_box1 populates unit environment", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    REQUIRE_FALSE(backend.get_system_info().units[0].environment.has_value());

    QidiBoxTestAccess::handle_status(
        backend,
        json{{"heater_generic heater_box1", json{{"temperature", 45.5}, {"target", 50.0}}}});

    auto info = backend.get_system_info();
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->temperature_c == Catch::Approx(45.5).epsilon(0.01));
}

TEST_CASE("QIDI Box aht20_f heater_box1 populates humidity", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::handle_status(
        backend, json{{"aht20_f heater_box1", json{{"temperature", 23.0}, {"humidity", 38.7}}}});

    auto info = backend.get_system_info();
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->has_humidity);
    REQUIRE(info.units[0].environment->humidity_pct == Catch::Approx(38.7).epsilon(0.01));
}

TEST_CASE("QIDI Box multiple heater_box readings populate matching units", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 2}});

    QidiBoxTestAccess::handle_status(
        backend, json{
                     {"heater_generic heater_box1", json{{"temperature", 50.0}}},
                     {"heater_generic heater_box2", json{{"temperature", 22.5}}},
                 });

    auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[1].environment.has_value());
    REQUIRE(info.units[0].environment->temperature_c == Catch::Approx(50.0).epsilon(0.01));
    REQUIRE(info.units[1].environment->temperature_c == Catch::Approx(22.5).epsilon(0.01));
}

// QIDI Q2 firmware 01.01.02.01 (June 2026) refactor: box_config.py declares the
// dryer thermistor as `temperature_sensor heater_temp_a/b_box<N>` (#1047), but it
// still creates `heater_generic heater_box<N>`. Box temperature must come from the
// heater object, NOT the thermistor (which mirrors the heater element and would
// over-report). A thermistor-only delta must not drive the displayed box temp.
TEST_CASE("QIDI Box 01.01.02 box temp comes from heater_generic, not heater_temp thermistor",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    // heater_temp thermistor reads hotter than the heater object; it must be
    // ignored for temperature, so the heater_generic value wins.
    QidiBoxTestAccess::handle_status(
        backend, json{
                     {"temperature_sensor heater_temp_a_box1", json{{"temperature", 99.0}}},
                     {"heater_generic heater_box1", json{{"temperature", 55.0}}},
                 });

    auto info = backend.get_system_info();
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->temperature_c == Catch::Approx(55.0).epsilon(0.01));
}

// An unrelated temperature_sensor (chamber/MCU) must NOT be mistaken for a box
// dryer thermistor — the "_box" guard keeps it out of the box environment.
TEST_CASE("QIDI Box non-box temperature_sensor is ignored", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::handle_status(backend,
                                     json{{"temperature_sensor Chamber_Thermal_Protection_Sensor",
                                           json{{"temperature", 60.0}}}});

    REQUIRE_FALSE(backend.get_system_info().units[0].environment.has_value());
}

// Defensive: if the 01.01.02 firmware relocates the humidity field onto a box
// object other than aht20_f, the backend still surfaces it (best-effort — the
// exact source is unconfirmed on hardware, #1047).
TEST_CASE("QIDI Box humidity is read from any matched box object", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::handle_status(backend,
                                     json{{"temperature_sensor heater_temp_a_box1",
                                           json{{"temperature", 30.0}, {"humidity", 22.0}}}});

    auto info = backend.get_system_info();
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->has_humidity);
    REQUIRE(info.units[0].environment->humidity_pct == Catch::Approx(22.0).epsilon(0.01));
}

// =====================================================================
// apply_query_response: bootstrap from printer.objects.query result
// =====================================================================
// on_started() issues a printer.objects.query to fetch the initial state
// of save_variables (and per-box heater objects when they exist). The
// response shape is `{result: {status: {save_variables: {...}, ...}}}`.
// apply_query_response unwraps the result.status envelope and feeds the
// inner object through handle_status, reusing every parser we
// already test.

TEST_CASE("QIDI Box apply_query_response unwraps result.status and parses", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(backend, json{{"enable_box", 0}});
    REQUIRE_FALSE(backend.get_system_info().units[0].connected);

    json response = json{
        {"result",
         json{
             {"status",
              json{
                  {"save_variables",
                   json{{"variables", json{{"enable_box", 1}, {"box_count", 2}}}}},
              }},
         }},
    };
    QidiBoxTestAccess::apply_query(backend, response);

    auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[0].connected);
    REQUIRE(info.units[1].connected);
    REQUIRE(info.total_slots == 8);
}

TEST_CASE("QIDI Box apply_query_response handles missing result gracefully", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{{"enable_box", 0}});
    // Wrong-shape response — must not crash, must not mutate state.
    QidiBoxTestAccess::apply_query(backend, json{{"error", "timed out"}});

    REQUIRE_FALSE(backend.get_system_info().units[0].connected);
}

TEST_CASE("QIDI Box notifications without heater data leave environment alone", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    // Seed an environment reading.
    QidiBoxTestAccess::handle_status(
        backend, json{{"heater_generic heater_box1", json{{"temperature", 40.0}}}});
    REQUIRE(backend.get_system_info().units[0].environment.has_value());

    // Unrelated notification should not clobber.
    QidiBoxTestAccess::handle_status(backend,
                                     json{{"toolhead", {{"position", json::array({0, 0, 0, 0})}}}});

    auto info = backend.get_system_info();
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->temperature_c == Catch::Approx(40.0).epsilon(0.01));
}

// =====================================================================
// Write-path: always enabled (commands verified vs QIDI firmware, #1030)
// =====================================================================

TEST_CASE("QIDI Box reports environment sensors (dryer indicator reachable)", "[ams][qidi_box]") {
    RecordingQidiBackend backend;
    // The box has a PTC heater + aht20_f humidity chip; the env indicator widget
    // is hard-hidden unless the backend advertises environment sensors (#1041).
    REQUIRE(backend.has_environment_sensors());
}

TEST_CASE("QIDI Box manages preheat itself (no UI-driven heat on load)", "[ams][qidi_box]") {
    RecordingQidiBackend backend;
    REQUIRE(backend.supports_auto_heat_on_load());
}

TEST_CASE("QIDI Box load_filament: heats, EXTRUDER_LOADs the slot, clears, cools",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;

    // Fresh load into an empty extruder; no profile temp → default load temp.
    auto err = backend.load_filament(2);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M109 S250\nEXTRUDER_LOAD SLOT=slot2\nCLEAR_NOZZLE\nM104 S0");
}

TEST_CASE("QIDI Box load_filament: addresses the slot directly, not value_t mapping",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;

    // value_t mapping is for the slicer's T<n> commands; EXTRUDER_LOAD takes the
    // slot name directly, so a mapping must not change which slot is loaded.
    QidiBoxTestAccess::parse_vars(backend, json{{"value_t0", "slot3"}});

    auto err = backend.load_filament(3);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M109 S250\nEXTRUDER_LOAD SLOT=slot3\nCLEAR_NOZZLE\nM104 S0");
}

TEST_CASE("QIDI Box load_filament: unloads a different loaded slot first",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    // Slot 0 is in the extruder; loading slot 2 must retract slot 0 first so
    // EXTRUDER_LOAD doesn't jam on top of loaded filament.
    QidiBoxTestAccess::parse_vars(backend, json{{"last_load_slot", "slot0"}});

    auto err = backend.load_filament(2);

    REQUIRE(err.success());
    REQUIRE(
        backend.script() ==
        "M603 S250\nENABLE_ALL_SENSOR\nM109 S250\nEXTRUDER_LOAD SLOT=slot2\nCLEAR_NOZZLE\nM104 S0");
}

TEST_CASE("QIDI Box load_filament accepts global slots from later boxes",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 2}});

    auto err = backend.load_filament(5);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M109 S250\nEXTRUDER_LOAD SLOT=slot5\nCLEAR_NOZZLE\nM104 S0");
}

TEST_CASE("QIDI Box load_filament: reloading the active slot does not self-unload",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend, json{{"last_load_slot", "slot2"}});

    auto err = backend.load_filament(2);

    REQUIRE(err.success());
    // No leading M603 — slot 2 is already the loaded slot.
    REQUIRE(backend.script() == "M109 S250\nEXTRUDER_LOAD SLOT=slot2\nCLEAR_NOZZLE\nM104 S0");
}

TEST_CASE("QIDI Box unload_filament: emits M603 (stock unload)", "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;

    auto err = backend.unload_filament(1);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M603 S250\nENABLE_ALL_SENSOR");
}

TEST_CASE("QIDI Box unload_filament with -1 unloads the active slot via M603",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    // Seed slot 2 as LOADED so unload_filament(-1) targets it.
    QidiBoxTestAccess::parse_vars(backend, json{{"last_load_slot", "slot2"}});

    auto err = backend.unload_filament(-1);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M603 S250\nENABLE_ALL_SENSOR");
}

TEST_CASE("QIDI Box unload_filament accepts global slots from later boxes",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 2}});

    auto err = backend.unload_filament(5);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M603 S250\nENABLE_ALL_SENSOR");
}

TEST_CASE("QIDI Box unload_filament with -1 and nothing loaded errors",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;

    auto err = backend.unload_filament(-1);

    REQUIRE_FALSE(err.success());
    REQUIRE(backend.sent.empty());
}

TEST_CASE("QIDI Box unload falls back to EXTRUDER_UNLOAD when M603 is absent",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    // Simulate a firmware revision without the M603 macro.
    QidiBoxTestAccess::set_fw_caps(backend, /*m603=*/false, /*clear_nozzle=*/true);

    auto err = backend.unload_filament(1);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M109 S250\nEXTRUDER_UNLOAD SLOT=slot1\nM104 S0");
}

TEST_CASE("QIDI Box load omits CLEAR_NOZZLE when the macro is absent",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::set_fw_caps(backend, /*m603=*/true, /*clear_nozzle=*/false);

    auto err = backend.load_filament(2);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M109 S250\nEXTRUDER_LOAD SLOT=slot2\nM104 S0");
}

TEST_CASE("QIDI Box change_tool resolves to the slot and drives the load path",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;

    // Default mapping is tool=slot, so changing to tool 3 loads slot 3 via the
    // verified EXTRUDER_LOAD sequence rather than a non-existent T3 macro.
    auto err = backend.change_tool(3);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M109 S250\nEXTRUDER_LOAD SLOT=slot3\nCLEAR_NOZZLE\nM104 S0");
}

TEST_CASE("QIDI Box change_tool resolves tool mappings in later boxes",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 2}, {"value_t0", "slot5"}});

    auto err = backend.change_tool(0);

    REQUIRE(err.success());
    REQUIRE(backend.script() == "M109 S250\nEXTRUDER_LOAD SLOT=slot5\nCLEAR_NOZZLE\nM104 S0");
}

TEST_CASE("QIDI Box set_tool_mapping emits SAVE_VARIABLE for value_t<N>",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;

    auto err = backend.set_tool_mapping(/*tool=*/1, /*slot_idx=*/3);

    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] == "SAVE_VARIABLE VARIABLE=value_t1 VALUE='\"slot3\"'");
}

TEST_CASE("QIDI Box set_tool_mapping accepts global slots from later boxes",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 2}});

    auto err = backend.set_tool_mapping(/*tool=*/1, /*slot_idx=*/5);

    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] == "SAVE_VARIABLE VARIABLE=value_t1 VALUE='\"slot5\"'");
}

TEST_CASE("QIDI Box lane eject is unsupported until force_move is enabled",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;

    REQUIRE_FALSE(backend.supports_lane_eject());
    auto err = backend.eject_lane(0);
    REQUIRE_FALSE(err.success());
    REQUIRE(backend.sent.empty());
}

TEST_CASE("QIDI Box [force_move] enable_force_move turns on lane eject",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"force_move", {{"enable_force_move", true}}}});

    REQUIRE(backend.supports_lane_eject());

    auto err = backend.eject_lane(1);
    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] ==
            "FORCE_MOVE STEPPER=\"box_stepper slot1\" VELOCITY=100 DISTANCE=-878");
}

TEST_CASE("QIDI Box lane eject accepts global slots from later boxes",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 2}});
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"force_move", {{"enable_force_move", true}}}});

    auto err = backend.eject_lane(5);

    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] ==
            "FORCE_MOVE STEPPER=\"box_stepper slot5\" VELOCITY=100 DISTANCE=-878");
}

TEST_CASE("QIDI Box eject sliders set the distance and speed lane eject uses",
          "[ams][qidi_box][write_path][device_actions]") {
    // Different QIDI Box variants need different push-out distances (#1041). The
    // stored positive magnitude is negated into the box direction.
    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects(); // idempotent; ensures the subjects hold real values
    const int saved_dist = settings.get_ams_eject_distance();
    const int saved_vel = settings.get_ams_eject_velocity();

    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"force_move", {{"enable_force_move", true}}}});

    const auto sections = backend.get_device_sections();
    REQUIRE(sections.size() == 1);
    const auto actions = backend.get_device_actions();
    REQUIRE(actions.size() == 2);
    for (const auto& a : actions) {
        CHECK(a.type == helix::printer::ActionType::SLIDER);
        CHECK(a.section == sections[0].id);
    }

    // The sliders send float, as the section overlay does.
    REQUIRE(backend.execute_device_action("eject_distance", std::any(500.0f)).success());
    REQUIRE(backend.execute_device_action("eject_velocity", std::any(60.0f)).success());
    CHECK(backend.sent.empty());
    CHECK(helix::printer::device_action_number(backend.get_device_actions()[0].current_value) ==
          500.0);

    auto err = backend.eject_lane(2);
    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] ==
            "FORCE_MOVE STEPPER=\"box_stepper slot2\" VELOCITY=60 DISTANCE=-500");

    CHECK_FALSE(backend.execute_device_action("eject_distance").success());
    CHECK_FALSE(backend.execute_device_action("eject_nonsense", std::any(1.0f)).success());

    // Restore so sibling tests in this shard see the default eject gcode.
    settings.set_ams_eject_distance(saved_dist);
    settings.set_ams_eject_velocity(saved_vel);
}

TEST_CASE("QIDI Box supplies its own eject defaults while none is stored",
          "[ams][qidi_box][write_path][device_actions]") {
    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects();
    const int saved_dist = settings.get_ams_eject_distance();
    const int saved_vel = settings.get_ams_eject_velocity();

    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"force_move", {{"enable_force_move", true}}}});

    // The generic setting stores 0 until a value is chosen; the box fills it in.
    settings.set_ams_eject_distance(0);
    settings.set_ams_eject_velocity(0);
    REQUIRE(settings.get_ams_eject_distance() == 0);
    CHECK(helix::printer::device_action_number(backend.get_device_actions()[0].current_value) ==
          878.0);
    CHECK(helix::printer::device_action_number(backend.get_device_actions()[1].current_value) ==
          100.0);
    REQUIRE(backend.eject_lane(1).success());
    REQUIRE(backend.sent.size() == 1);
    CHECK(backend.sent[0] == "FORCE_MOVE STEPPER=\"box_stepper slot1\" VELOCITY=100 DISTANCE=-878");

    // A stored value below the box's slider range is raised to it.
    settings.set_ams_eject_distance(50);
    settings.set_ams_eject_velocity(5);
    REQUIRE(backend.eject_lane(1).success());
    REQUIRE(backend.sent.size() == 2);
    CHECK(backend.sent[1] == "FORCE_MOVE STEPPER=\"box_stepper slot1\" VELOCITY=10 DISTANCE=-100");

    settings.set_ams_eject_distance(saved_dist);
    settings.set_ams_eject_velocity(saved_vel);
}

TEST_CASE("QIDI Box [force_move] disabled keeps lane eject off", "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"force_move", {{"enable_force_move", false}}}});

    REQUIRE_FALSE(backend.supports_lane_eject());
}

// ---------------------------------------------------------------------------
// Controller dialect (multi_color_controller): the Max 4 box rejects the
// box_stepper FORCE_MOVE with "Invalid pin value" and drives load, unload and
// eject through the multi_color_controller command surface instead. Presence of
// a [multi_color_controller] config section is the dialect discriminator: the
// Max 4 and Q2 firmware 01.01.02.x carry it, Q2 1.1.x and the Plus 4 do not.
// (prestonbrown/helixscreen#1083)
// ---------------------------------------------------------------------------

TEST_CASE("QIDI Box multi_color_controller dialect loads through the controller",
          "[ams][qidi_box][write_path][max4]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"multi_color_controller", json::object()}});

    SECTION("an empty extruder") {
        REQUIRE(backend.load_filament(2).success());
        REQUIRE(backend.sent.size() == 1);
        CHECK(backend.sent[0] == "MULTI_COLOR_LOAD SLOT=slot2");
    }
    SECTION("another slot loaded: the controller swaps it, so no unload goes first") {
        QidiBoxTestAccess::parse_vars(backend, json{{"last_load_slot", "slot0"}});
        REQUIRE(backend.load_filament(2).success());
        REQUIRE(backend.sent.size() == 1);
        CHECK(backend.sent[0] == "MULTI_COLOR_LOAD SLOT=slot2");
    }
}

TEST_CASE("QIDI Box multi_color_controller dialect unloads through the controller",
          "[ams][qidi_box][write_path][max4]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"multi_color_controller", json::object()}});

    SECTION("a named slot") {
        REQUIRE(backend.unload_filament(1).success());
        REQUIRE(backend.sent.size() == 1);
        CHECK(backend.sent[0] == "MULTI_COLOR_UNLOAD SLOT=slot1");
    }
    SECTION("the active slot") {
        QidiBoxTestAccess::parse_vars(backend, json{{"last_load_slot", "slot3"}});
        REQUIRE(backend.unload_filament(-1).success());
        REQUIRE(backend.sent.size() == 1);
        CHECK(backend.sent[0] == "MULTI_COLOR_UNLOAD SLOT=slot3");
    }
}

TEST_CASE("QIDI Box Max 4 dialect ejects via MULTI_COLOR_BOX_UNLOAD",
          "[ams][qidi_box][write_path][max4]") {
    RecordingQidiBackend backend;
    // [multi_color_controller] present, force_move absent — the Max 4 shape.
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"multi_color_controller", json::object()}});

    // Eject is available on the Max 4 without [force_move] enable_force_move.
    REQUIRE(backend.supports_lane_eject());

    auto err = backend.eject_lane(1);
    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] == "MULTI_COLOR_BOX_UNLOAD SLOT=slot1");
}

TEST_CASE("QIDI Box Max 4 dialect is detected from an instanced section key",
          "[ams][qidi_box][write_path][max4]") {
    RecordingQidiBackend backend;
    // Some configs instance the section (e.g. "[multi_color_controller box0]").
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"multi_color_controller box0", json::object()}});

    REQUIRE(backend.supports_lane_eject());
    auto err = backend.eject_lane(0);
    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] == "MULTI_COLOR_BOX_UNLOAD SLOT=slot0");
}

TEST_CASE("QIDI Box Max 4 dialect takes precedence over box_stepper FORCE_MOVE",
          "[ams][qidi_box][write_path][max4]") {
    RecordingQidiBackend backend;
    // Even if force_move is also enabled, a multi_color_controller printer must
    // use MULTI_COLOR_BOX_UNLOAD, never the FORCE_MOVE that errors on the Max 4.
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"multi_color_controller", json::object()},
                                                  {"force_move", {{"enable_force_move", true}}}});

    auto err = backend.eject_lane(2);
    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] == "MULTI_COLOR_BOX_UNLOAD SLOT=slot2");
    REQUIRE(backend.sent[0].find("FORCE_MOVE") == std::string::npos);
}

TEST_CASE("QIDI Box Max 4 dialect still rejects an out-of-range slot",
          "[ams][qidi_box][write_path][max4]") {
    // The slot-range guard must run before the dialect branch — a bad index must
    // never reach MULTI_COLOR_BOX_UNLOAD. With no unit configured, any index is
    // out of range.
    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"multi_color_controller", json::object()}});

    auto err = backend.eject_lane(99);
    REQUIRE_FALSE(err.success());
    REQUIRE(backend.sent.empty());
}

// =====================================================================
// Full-stack integration: on_started actually fires the bootstrap query
// =====================================================================
// Unit-style tests (above) cover what we DO with response data, but they
// pass nullptr for the Moonraker stack so they don't prove on_started()
// even dispatches the query. This test wires up the full MoonrakerClientMock
// stack and asserts the dispatch happened with the expected method.
//
// One integration test catches the wiring; the unit-style tests cover the
// dense behaviour. Both have a job.

TEST_CASE("QIDI Box on_started dispatches printer.objects.query (integration)",
          "[ams][qidi_box][integration]") {
    MockPrinter mock_printer;
    auto& client = mock_printer.client;
    auto& api = mock_printer.api;

    AmsBackendQidi backend(&api, &client);
    REQUIRE(client.last_send_method().empty());

    auto err = backend.start();
    REQUIRE(err.success());

    // start() calls on_started() which must dispatch printer.objects.query.
    // last_send_method() is captured synchronously inside the mock so we can
    // assert before draining the deferred response callback.
    REQUIRE(client.last_send_method() == "printer.objects.query");
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
}

TEST_CASE("QIDI Box write-path rejects out-of-range slot/tool indices",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;

    SECTION("load_filament: negative slot") {
        REQUIRE_FALSE(backend.load_filament(-1).success());
    }
    SECTION("load_filament: slot >= slot_count") {
        REQUIRE_FALSE(backend.load_filament(99).success());
    }
    SECTION("unload_filament: explicit out-of-range slot") {
        REQUIRE_FALSE(backend.unload_filament(99).success());
    }
    SECTION("change_tool: negative tool") {
        REQUIRE_FALSE(backend.change_tool(-1).success());
    }
    SECTION("set_tool_mapping: out-of-range") {
        REQUIRE_FALSE(backend.set_tool_mapping(-1, 0).success());
        REQUIRE_FALSE(backend.set_tool_mapping(0, 99).success());
    }
    REQUIRE(backend.sent.empty());
}

// =====================================================================
// apply_filas_list: parse officiall_filas_list.cfg (ConfigParser INI)
// =====================================================================
// box_extras.py looks up the printer-local file at
//   /home/mks/printer_data/config/officiall_filas_list.cfg
// using ConfigParser. Sections are `[fila<N>]` (N = filament_slot<N>
// index, 1-99) and each section carries min_temp / max_temp (nozzle)
// plus box_min_temp / box_max_temp (drying chamber). We fetch the file
// via Moonraker's file API and parse the same INI shape.

TEST_CASE("QIDI Box apply_filas_list parses sections into fila_profiles_", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    const std::string cfg = R"INI(
[fila1]
min_temp = 200
max_temp = 220
box_min_temp = 40
box_max_temp = 60

[fila2]
min_temp = 240
max_temp = 260
box_min_temp = 65
box_max_temp = 80
)INI";

    QidiBoxTestAccess::apply_filas_list(backend, cfg);

    auto p1 = QidiBoxTestAccess::get_profile(backend, 1);
    REQUIRE(p1.has_value());
    REQUIRE(p1->nozzle_min == 200);
    REQUIRE(p1->nozzle_max == 220);
    REQUIRE(p1->box_min == 40);
    REQUIRE(p1->box_max == 60);

    auto p2 = QidiBoxTestAccess::get_profile(backend, 2);
    REQUIRE(p2.has_value());
    REQUIRE(p2->nozzle_min == 240);
    REQUIRE(p2->nozzle_max == 260);
}

TEST_CASE("QIDI Box apply_filas_list tolerates whitespace, comments, blank lines",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    const std::string cfg = R"INI(
# leading comment
; semicolon-style comment

  [fila5]
    min_temp   =   195
   max_temp=215   ; inline tail (ignored)
box_min_temp = 35
box_max_temp = 55

# trailing comment
)INI";

    QidiBoxTestAccess::apply_filas_list(backend, cfg);
    auto p = QidiBoxTestAccess::get_profile(backend, 5);
    REQUIRE(p.has_value());
    REQUIRE(p->nozzle_min == 195);
    REQUIRE(p->nozzle_max == 215);
    REQUIRE(p->box_min == 35);
    REQUIRE(p->box_max == 55);
}

TEST_CASE("QIDI Box apply_filas_list ignores non-fila sections", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    const std::string cfg = R"INI(
[printer]
kinematics = corexy

[fila7]
min_temp = 230
max_temp = 250
box_min_temp = 0
box_max_temp = 0
)INI";

    QidiBoxTestAccess::apply_filas_list(backend, cfg);
    REQUIRE(QidiBoxTestAccess::get_profile(backend, 7).has_value());
    // No spurious profile from [printer] (parses as fila_id 0 only if we
    // mistakenly accept any section).
    REQUIRE_FALSE(QidiBoxTestAccess::get_profile(backend, 0).has_value());
}

// =====================================================================
// last_load_slot also drives current_slot / current_tool / filament_loaded
// =====================================================================
// The AmsSubscriptionBackend base exposes these via get_current_slot() /
// get_current_tool() / is_filament_loaded(), reading directly from
// system_info_. Mirroring last_load_slot onto slot.status alone left the
// rest of the system at -1 / false even when something was clearly loaded.

TEST_CASE("QIDI Box last_load_slot populates current_slot/current_tool", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"slot2", 2},
                                               {"last_load_slot", "slot2"},
                                           });

    REQUIRE(backend.get_current_slot() == 2);
    // Default tool=slot mapping, so current_tool == current_slot.
    REQUIRE(backend.get_current_tool() == 2);
    REQUIRE(backend.is_filament_loaded());
}

TEST_CASE("QIDI Box last_load_slot=slot-1 clears current_*", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    // Seed loaded first.
    QidiBoxTestAccess::parse_vars(backend, json{{"last_load_slot", "slot1"}});
    REQUIRE(backend.is_filament_loaded());

    QidiBoxTestAccess::parse_vars(backend, json{{"last_load_slot", "slot-1"}});

    REQUIRE_FALSE(backend.is_filament_loaded());
    REQUIRE(backend.get_current_slot() == -1);
    REQUIRE(backend.get_current_tool() == -1);
}

TEST_CASE("QIDI Box current_tool follows value_t mapping", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    // Map slot 3 to tool 0, then load it.
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"value_t0", "slot3"},
                                               {"last_load_slot", "slot3"},
                                           });

    REQUIRE(backend.get_current_slot() == 3);
    REQUIRE(backend.get_current_tool() == 0);
}

// =====================================================================
// is_tool_change reflects through to AmsAction
// =====================================================================
// box_extras.py sets save_variables.is_tool_change=1 while
// _BOX_CHANGE_FILAMENT is running, clears it on completion. Map this
// onto AmsAction so the UI shows an in-flight indicator.

TEST_CASE("QIDI Box is_tool_change=1 sets action to LOADING", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    REQUIRE(backend.get_system_info().action == AmsAction::IDLE);

    QidiBoxTestAccess::parse_vars(backend, json{{"is_tool_change", 1}});

    REQUIRE(backend.get_system_info().action == AmsAction::LOADING);
}

TEST_CASE("QIDI Box get_slot_info returns valid SlotInfo for expanded slots (box_count>1)",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    // Default backend is 4 slots; expand to 8 (box_count=2).
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"box_count", 2}, {"slot5", 2}, // mark slot 5 LOADED
                                           });

    auto info = backend.get_slot_info(5);
    REQUIRE(info.slot_index == 1);
    REQUIRE(info.global_index == 5);
    REQUIRE(info.status == SlotStatus::LOADED);
    // Index past the expanded count still rejects.
    REQUIRE(backend.get_slot_info(99).slot_index == -1);
}

TEST_CASE("QIDI Box is_tool_change=0 returns action to IDLE", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(backend, json{{"is_tool_change", 1}});
    REQUIRE(backend.get_system_info().action == AmsAction::LOADING);

    QidiBoxTestAccess::parse_vars(backend, json{{"is_tool_change", 0}});

    REQUIRE(backend.get_system_info().action == AmsAction::IDLE);
}

TEST_CASE("QIDI Box parse_save_variables applies cached profile to SlotInfo temps",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    // Cache one profile, then mirror a slot pointing to it.
    QidiBoxTestAccess::apply_filas_list(backend, "[fila3]\nmin_temp=205\nmax_temp=225\n"
                                                 "box_min_temp=45\nbox_max_temp=65\n");
    QidiBoxTestAccess::parse_vars(backend, json{{"filament_slot0", 3}});

    auto info = backend.get_system_info();
    REQUIRE(info.units[0].slots[0].nozzle_temp_min == 205);
    REQUIRE(info.units[0].slots[0].nozzle_temp_max == 225);
}

// =====================================================================
// Dryer capabilities (issue #1019)
// =====================================================================
// The QIDI Box has a PTC box heater that acts as a filament dryer.
// The backend must advertise dryer support with sane defaults so the
// UI shows the dryer control panel.

TEST_CASE("QIDI Box advertises dryer support with sane capability defaults",
          "[ams][qidi_box][dryer]") {
    AmsBackendQidi backend(nullptr, nullptr);
    DryerInfo d = backend.get_dryer_info();
    REQUIRE(d.supported);
    REQUIRE(d.min_temp_c == Catch::Approx(35.0f));
    REQUIRE(d.max_temp_c == Catch::Approx(90.0f)); // settable ceiling, pre-config-query
    REQUIRE(d.max_duration_min == 720);
}

TEST_CASE("QIDI Box heater status populates dryer current/target temp", "[ams][qidi_box][dryer]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::handle_status(
        backend,
        json{{"heater_generic heater_box1", json{{"temperature", 48.0}, {"target", 55.0}}}});

    DryerInfo d = QidiBoxTestAccess::get_dryer(backend);
    REQUIRE(d.current_temp_c == Catch::Approx(48.0f).epsilon(0.01));
    REQUIRE(d.target_temp_c == Catch::Approx(55.0f).epsilon(0.01));
}

TEST_CASE("QIDI Box drying_state end_time drives remaining minutes", "[ams][qidi_box][dryer]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::set_clock(backend, [] { return std::time_t{1000}; });
    QidiBoxTestAccess::apply_box_extras(
        backend,
        json{{"box_drying_state", json{{"box1", json{{"dry_state", 1}, {"end_time", 2800}}}}}});
    DryerInfo d = QidiBoxTestAccess::get_dryer(backend);
    REQUIRE(d.active);
    REQUIRE(d.remaining_min == 30);
}

TEST_CASE("QIDI Box drying_state past end_time means not drying", "[ams][qidi_box][dryer]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::set_clock(backend, [] { return std::time_t{5000}; });
    QidiBoxTestAccess::apply_box_extras(
        backend,
        json{{"box_drying_state", json{{"box1", json{{"dry_state", 0}, {"end_time", 2800}}}}}});
    DryerInfo d = QidiBoxTestAccess::get_dryer(backend);
    REQUIRE_FALSE(d.active);
    REQUIRE(d.remaining_min == 0);
}

TEST_CASE("QIDI Box derives duration for externally-started drying (progress ring)",
          "[ams][qidi_box][dryer]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::set_clock(backend, [] { return std::time_t{1000}; });
    // 60 min remaining, started outside HelixScreen (no commanded duration).
    QidiBoxTestAccess::apply_box_extras(
        backend,
        json{{"box_drying_state", json{{"box1", json{{"dry_state", 1}, {"end_time", 4600}}}}}});
    DryerInfo d = QidiBoxTestAccess::get_dryer(backend);
    REQUIRE(d.duration_min == 60);
    REQUIRE(d.get_progress_pct() == 0); // just started: 60/60 remaining
}

TEST_CASE("QIDI Box per-unit dryer: box1 drying, box2 idle -> distinct DryerInfo",
          "[ams][qidi_box][dryer][multi-unit]") {
    AmsBackendQidi backend(nullptr, nullptr);
    // Expand to 2 boxes.
    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 2}});

    // Deterministic clock so remaining_min is stable.
    QidiBoxTestAccess::set_clock(backend, [] { return std::time_t{1'000'000}; });
    QidiBoxTestAccess::set_drying_timer_supported(backend, true);

    // Box1 heating to 55C @ 48C now; box2 idle heater.
    QidiBoxTestAccess::handle_status(
        backend,
        json{{"heater_generic heater_box1", json{{"temperature", 48.0}, {"target", 55.0}}},
             {"heater_generic heater_box2", json{{"temperature", 24.0}, {"target", 0.0}}}});

    // Box1 has an active drying end_time 30 min out; box2 none.
    QidiBoxTestAccess::apply_box_extras(
        backend, json{{"box_drying_state", json{{"box1", json{{"end_time", 1'000'000 + 30 * 60}}},
                                                {"box2", json{{"end_time", 0}}}}}});

    DryerInfo d0 = QidiBoxTestAccess::get_dryer(backend, 0);
    DryerInfo d1 = QidiBoxTestAccess::get_dryer(backend, 1);

    REQUIRE(d0.active);
    REQUIRE(d0.target_temp_c == Catch::Approx(55.0f).epsilon(0.01));
    REQUIRE(d0.current_temp_c == Catch::Approx(48.0f).epsilon(0.01));
    REQUIRE(d0.remaining_min == 30);

    REQUIRE_FALSE(d1.active);
    REQUIRE(d1.target_temp_c == Catch::Approx(0.0f).epsilon(0.01));
    REQUIRE(d1.remaining_min == 0);
}

TEST_CASE("QIDI Box config query refines max temp (heater_generic section)",
          "[ams][qidi_box][dryer]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_config_settings(
        backend, json{{"heater_generic heater_box1", json{{"max_temp", 80.0}}}});
    REQUIRE(QidiBoxTestAccess::get_dryer(backend).max_temp_c == Catch::Approx(80.0f));
}

TEST_CASE("QIDI Box config query refines max temp (box_config section)", "[ams][qidi_box][dryer]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_config_settings(
        backend, json{{"box_config box0", json{{"target_max_temp_heater_generic", 90.0}}}});
    REQUIRE(QidiBoxTestAccess::get_dryer(backend).max_temp_c == Catch::Approx(90.0f));
}

// =====================================================================
// Dryer write-path: start_drying / stop_drying (issue #1019)
// =====================================================================

TEST_CASE("QIDI Box start_drying uses ENABLE_BOX_DRY when timer supported",
          "[ams][qidi_box][dryer][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::set_drying_timer_supported(backend, true);
    auto err = backend.start_drying(55.0f, 240);
    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] == "ENABLE_BOX_DRY BOX=1 TEMP=55 END_TIME=4");
}

TEST_CASE("QIDI Box start_drying falls back to SET_HEATER_TEMPERATURE",
          "[ams][qidi_box][dryer][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::set_drying_timer_supported(backend, false);
    auto err = backend.start_drying(55.0f, 240);
    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] == "SET_HEATER_TEMPERATURE HEATER=heater_box1 TARGET=55");
}

TEST_CASE("QIDI Box start_drying rejects out-of-range temp", "[ams][qidi_box][dryer][write_path]") {
    RecordingQidiBackend backend;
    auto err = backend.start_drying(150.0f, 240);
    REQUIRE_FALSE(err.success());
    REQUIRE(backend.sent.empty());
}

TEST_CASE("QIDI Box stop_drying uses DISABLE_BOX_DRY when timer supported",
          "[ams][qidi_box][dryer][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::set_drying_timer_supported(backend, true);
    auto err = backend.stop_drying(0);
    REQUIRE(err.success());
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] == "DISABLE_BOX_DRY BOX=1");
}

TEST_CASE("QIDI Box stop_drying falls back to TARGET=0", "[ams][qidi_box][dryer][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::set_drying_timer_supported(backend, false);
    REQUIRE(backend.start_drying(55.0f, 240).success());
    // Klipper refuses the stop, so the heat is still on and the box says so.
    backend.reject = true;
    REQUIRE(backend.stop_drying(0).success());
    CHECK(backend.get_dryer_info(0).active);
    backend.reject = false;
    REQUIRE(backend.stop_drying(0).success());
    CHECK_FALSE(backend.get_dryer_info(0).active);
    REQUIRE(backend.sent.back() == "SET_HEATER_TEMPERATURE HEATER=heater_box1 TARGET=0");
}

// =====================================================================
// apply_filas_list: extended parse — filament name + type, colordict,
// vendor_list (stock QIDI officiall_filas_list.cfg, real excerpts)
// =====================================================================

// A trimmed-but-real excerpt of the stock file: a few fila sections plus
// the colordict and vendor_list tail. Mirrors the real ConfigParser
// alignment (key/value separated by a run of spaces around `=`).
static const char* kStockFilasExcerpt = R"INI(
[fila1]
filament                       = PLA Rapido
min_temp                       = 190
max_temp                       = 240
box_min_temp                   = 0
box_max_temp                   = 0
type                           = PLA

[fila11]
filament                       = ABS Rapido
min_temp                       = 240
max_temp                       = 280
box_min_temp                   = 0
box_max_temp                   = 45
type                           = ABS

[fila42]
filament                       = PETG-CF
min_temp                       = 240
max_temp                       = 270
box_min_temp                   = 0
box_max_temp                   = 45
type                           = PETG-CF

[colordict]
1                              = #FAFAFA
2                              = #060606
18                             = #FF362D
24                             = #B87F2B

[vendor_list]
0                              = Generic
1                              = QIDI
2                              = eSUN
)INI";

TEST_CASE("QIDI Box apply_filas_list captures filament name and type", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    auto p1 = QidiBoxTestAccess::get_profile(backend, 1);
    REQUIRE(p1.has_value());
    REQUIRE(p1->name == "PLA Rapido");
    REQUIRE(p1->type == "PLA");
    REQUIRE(p1->nozzle_min == 190);
    REQUIRE(p1->nozzle_max == 240);

    auto p11 = QidiBoxTestAccess::get_profile(backend, 11);
    REQUIRE(p11.has_value());
    REQUIRE(p11->name == "ABS Rapido");
    REQUIRE(p11->type == "ABS");
    REQUIRE(p11->box_max == 45);

    auto p42 = QidiBoxTestAccess::get_profile(backend, 42);
    REQUIRE(p42.has_value());
    REQUIRE(p42->name == "PETG-CF");
    REQUIRE(p42->type == "PETG-CF");
}

TEST_CASE("QIDI Box apply_filas_list parses colordict to packed RGB", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    REQUIRE(QidiBoxTestAccess::get_color(backend, 1) == 0xFAFAFA);
    REQUIRE(QidiBoxTestAccess::get_color(backend, 2) == 0x060606);
    REQUIRE(QidiBoxTestAccess::get_color(backend, 18) == 0xFF362D);
    REQUIRE(QidiBoxTestAccess::get_color(backend, 24) == 0xB87F2B);
    REQUIRE_FALSE(QidiBoxTestAccess::get_color(backend, 99).has_value());
}

TEST_CASE("QIDI Box apply_filas_list parses vendor_list", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    REQUIRE(QidiBoxTestAccess::get_vendor(backend, 0) == "Generic");
    REQUIRE(QidiBoxTestAccess::get_vendor(backend, 1) == "QIDI");
    REQUIRE(QidiBoxTestAccess::get_vendor(backend, 2) == "eSUN");
    REQUIRE_FALSE(QidiBoxTestAccess::get_vendor(backend, 99).has_value());
}

TEST_CASE("QIDI Box apply_filas_list colordict accepts bare hex (no #)", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_filas_list(backend, "[colordict]\n1 = FAFAFA\n2 = #060606\n");
    REQUIRE(QidiBoxTestAccess::get_color(backend, 1) == 0xFAFAFA);
    REQUIRE(QidiBoxTestAccess::get_color(backend, 2) == 0x060606);
}

TEST_CASE("QIDI Box apply_filas_list ignores bad sections and atomically swaps",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    // First load populates all three maps.
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    REQUIRE(QidiBoxTestAccess::get_color(backend, 1).has_value());

    // Reload with only fila data + a typo'd section — colordict/vendor should
    // be cleared (atomic replace), not merged.
    QidiBoxTestAccess::apply_filas_list(backend, R"INI(
[colourdict]
1 = #112233

[fila3]
filament = PLA Metal
type = PLA
min_temp = 190
max_temp = 240
)INI");
    REQUIRE(QidiBoxTestAccess::get_profile(backend, 3).has_value());
    // Old fila1 gone (replaced).
    REQUIRE_FALSE(QidiBoxTestAccess::get_profile(backend, 1).has_value());
    // Typo'd [colourdict] not accepted, old palette wiped.
    REQUIRE(QidiBoxTestAccess::color_count(backend) == 0);
    REQUIRE(QidiBoxTestAccess::vendor_count(backend) == 0);
}

TEST_CASE("QIDI Box apply_filas_list still parses temps (regression)", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    auto p11 = QidiBoxTestAccess::get_profile(backend, 11);
    REQUIRE(p11.has_value());
    REQUIRE(p11->nozzle_min == 240);
    REQUIRE(p11->nozzle_max == 280);
    REQUIRE(p11->box_min == 0);
    REQUIRE(p11->box_max == 45);
}

// =====================================================================
// Read-path resolution: slot_rfid_ ids → SlotInfo material/color/brand
// =====================================================================
// Once the filas list is cached, parse_save_variables must resolve the raw
// filament_slot/color_slot/vendor_slot indices onto the SlotInfo fields the
// UI reads (material, color_rgb, brand) — in addition to the nozzle temps it
// already applied.

TEST_CASE("QIDI Box read-path resolves material/color/brand from filas list", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"filament_slot0", 11}, // ABS Rapido / ABS
                                               {"color_slot0", 18},    // #FF362D
                                               {"vendor_slot0", 2},    // eSUN
                                           });

    auto info = backend.get_system_info();
    const auto& s = info.units[0].slots[0];
    REQUIRE(s.material == "ABS");
    REQUIRE(s.color_rgb == 0xFF362D);
    REQUIRE(s.brand == "eSUN");
    // Temps still applied from the same profile.
    REQUIRE(s.nozzle_temp_min == 240);
    REQUIRE(s.nozzle_temp_max == 280);
}

TEST_CASE("QIDI Box read-path leaves fields unchanged when ids miss", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    // Unknown filament id (not in the cfg) + unknown color/vendor ids.
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"filament_slot0", 77},
                                               {"color_slot0", 99},
                                               {"vendor_slot0", 88},
                                           });

    auto info = backend.get_system_info();
    const auto& s = info.units[0].slots[0];
    // Material/brand untouched (empty defaults), color stays at default.
    REQUIRE(s.material.empty());
    REQUIRE(s.brand.empty());
    REQUIRE(s.color_rgb == kAmsDefaultSlotColor);
}

TEST_CASE("QIDI Box read-path resolution survives before filas list loads", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    // No filas list yet — ids captured but nothing resolved, no crash.
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"filament_slot0", 1},
                                               {"color_slot0", 1},
                                               {"vendor_slot0", 1},
                                           });
    auto info = backend.get_system_info();
    REQUIRE(info.units[0].slots[0].material.empty());
    REQUIRE(info.units[0].slots[0].color_rgb == kAmsDefaultSlotColor);
    REQUIRE(QidiBoxTestAccess::filament_id(backend, 0) == 1);
}

// =====================================================================
// Reverse lookups (pure) for apply_user_edit()
// =====================================================================

TEST_CASE("QIDI Box resolve_fila_id matches name then falls back to type", "[ams][qidi_box]") {
    std::map<int, AmsBackendQidi::FilaProfile> profiles;
    profiles[1] = {"PLA Rapido", "PLA", 190, 240, 0, 0};
    profiles[11] = {"ABS Rapido", "ABS", 240, 280, 0, 45};
    profiles[42] = {"PETG-CF", "PETG-CF", 240, 270, 0, 45};

    // Exact (case-insensitive) name match wins.
    REQUIRE(QidiBoxTestAccess::resolve_fila_id(profiles, "ABS", "abs rapido") == 11);
    // No name match → first profile whose type matches material.
    REQUIRE(QidiBoxTestAccess::resolve_fila_id(profiles, "pla", "") == 1);
    // Nothing matches → 0.
    REQUIRE(QidiBoxTestAccess::resolve_fila_id(profiles, "NYLON", "Whatever") == 0);
}

TEST_CASE("QIDI Box resolve_color_id picks nearest palette entry", "[ams][qidi_box]") {
    std::map<int, uint32_t> palette;
    palette[1] = 0xFAFAFA;  // near-white
    palette[2] = 0x060606;  // near-black
    palette[18] = 0xFF362D; // red

    // Pure white → near-white entry.
    REQUIRE(QidiBoxTestAccess::resolve_color_id(palette, 0xFFFFFF) == 1);
    // Pure black → near-black entry.
    REQUIRE(QidiBoxTestAccess::resolve_color_id(palette, 0x000000) == 2);
    // Reddish → red entry.
    REQUIRE(QidiBoxTestAccess::resolve_color_id(palette, 0xEE2020) == 18);
    // Empty palette → 0.
    REQUIRE(QidiBoxTestAccess::resolve_color_id(std::map<int, uint32_t>{}, 0x123456) == 0);
}

TEST_CASE("QIDI Box resolve_vendor_id matches name, falls back to Generic", "[ams][qidi_box]") {
    std::map<int, std::string> vendors;
    vendors[0] = "Generic";
    vendors[1] = "QIDI";
    vendors[2] = "eSUN";

    REQUIRE(QidiBoxTestAccess::resolve_vendor_id(vendors, "esun") == 2);
    REQUIRE(QidiBoxTestAccess::resolve_vendor_id(vendors, "QIDI") == 1);
    // Unknown brand → Generic id.
    REQUIRE(QidiBoxTestAccess::resolve_vendor_id(vendors, "Polymaker") == 0);
    // No Generic present and no match → 0.
    std::map<int, std::string> no_generic{{5, "QIDI"}};
    REQUIRE(QidiBoxTestAccess::resolve_vendor_id(no_generic, "Polymaker") == 0);
}

// =====================================================================
// apply_user_edit: write reverse-mapped ids back to save_variables
// =====================================================================

TEST_CASE("QIDI Box apply_user_edit emits SAVE_VARIABLE for all three ids",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    SlotInfo info;
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0xFF362D;

    auto err = helix::test::apply_edit(backend, 0, info);
    REQUIRE(err.success());

    // Three writes: filament_slot0 / color_slot0 / vendor_slot0 — integers
    // unquoted (matches Klipper SAVE_VARIABLE for numeric values).
    std::vector<std::string> sent = backend.sent;
    REQUIRE(sent.size() == 3);
    bool saw_fila = false, saw_color = false, saw_vendor = false;
    for (const auto& g : sent) {
        if (g == "SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=11")
            saw_fila = true;
        if (g == "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=18")
            saw_color = true;
        if (g == "SAVE_VARIABLE VARIABLE=vendor_slot0 VALUE=2")
            saw_vendor = true;
    }
    REQUIRE(saw_fila);
    REQUIRE(saw_color);
    REQUIRE(saw_vendor);
}

TEST_CASE("QIDI Box weight update writes none of the box's identity variables",
          "[ams][qidi_box][write_path][1652]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    // A loaded vendor table makes apply_user_edit write vendor_slot for any slot,
    // so a weight that reached it would show up in what was sent.
    REQUIRE(QidiBoxTestAccess::vendor_count(backend) > 0);

    // What the consumption meter's pause and completion flushes do.
    backend.update_slot_weight(0, 500.0f, -1.0f, /*persist=*/true);

    CHECK(backend.sent.empty());
}

TEST_CASE("QIDI Box refuses a material with no filament list row and writes nothing",
          "[ams][qidi_box][write_path]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot1", 1}, {"color_slot1", 18}, {"vendor_slot1", 1}});

    SlotInfo info = backend.get_slot_info(1);
    info.material = "NYLON-X";
    info.color_rgb = 0xFAFAFA;
    const auto err = backend.commit_user_edit(1, backend.get_slot_info(1), info);

    // The editor's inline line names the reason; the Box keeps what it held.
    REQUIRE_FALSE(err.success());
    CHECK(err.user_msg.find("NYLON-X") != std::string::npos);
    CHECK(backend.sent.empty());
    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 1).has_value());
    CHECK_FALSE(helix::ams::lane_sources(harness.lane(1)).pending.has_value());
    CHECK(backend.get_slot_info(1).material == "PLA");
}

TEST_CASE("QIDI Box refuses a material before its filament list loads",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    SlotInfo info;
    info.material = "PLA";
    const auto err = helix::test::apply_edit(backend, 0, info);
    REQUIRE_FALSE(err.success());
    CHECK(err.user_msg.find("not loaded") != std::string::npos);
    CHECK(backend.sent.empty());
}

TEST_CASE("QIDI Box shows and records the palette colour the Box holds, not the pick",
          "[ams][qidi_box][write_path]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    // 0x0A0B0C is nearest palette row 2 (#060606).
    SlotInfo info = backend.get_slot_info(0);
    info.color_rgb = 0x0A0B0Cu;
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), info).success());

    CHECK(std::find(backend.sent.begin(), backend.sent.end(),
                    "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=2") != backend.sent.end());
    // Shown at once, before any echo, and the record carries the same row.
    CHECK(backend.get_slot_info(0).color_rgb == 0x060606u);
    const auto record = QidiBoxTestAccess::get_override(backend, 0);
    REQUIRE(record.has_value());
    CHECK(record->color_rgb == 0x060606u);

    // The echo of row 2 ends the edit: nothing is left waiting on it.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 2}, {"vendor_slot0", 1}});
    CHECK_FALSE(helix::ams::lane_sources(harness.lane(0)).pending.has_value());
    CHECK(backend.get_slot_info(0).color_rgb == 0x060606u);
}

TEST_CASE("QIDI Box an edit that keeps the material leaves the Box's filament row",
          "[ams][qidi_box][write_path]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(
        backend, "[fila1]\nfilament = PLA Basic\ntype = PLA\n[fila7]\nfilament = PLA Rapido\n"
                 "type = PLA\n[colordict]\n18 = #FF362D\n[vendor_list]\n0 = Generic\n"
                 "1 = QIDI\n2 = eSUN\n");
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 7}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(backend.get_slot_info(0).material == "PLA");

    // Only the brand moves; row 7 is still the product the Box holds.
    SlotInfo info = backend.get_slot_info(0);
    info.brand = "eSUN";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), info).success());
    for (const auto& g : backend.sent) {
        CHECK(g.find("filament_slot0") == std::string::npos);
    }
    CHECK(std::find(backend.sent.begin(), backend.sent.end(),
                    "SAVE_VARIABLE VARIABLE=vendor_slot0 VALUE=2") != backend.sent.end());
}

TEST_CASE("QIDI Box a SAVE_VARIABLE Klipper rejects saves nothing", "[ams][qidi_box]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    backend.reject = true;

    SlotInfo info = backend.get_slot_info(0);
    info.material = "ABS";
    (void)backend.commit_user_edit(0, backend.get_slot_info(0), info);
    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK_FALSE(helix::ams::lane_sources(harness.lane(0)).pending.has_value());
    CHECK(backend.get_slot_info(0).material == "PLA");
}

TEST_CASE("QIDI Box Clear Spool zeroes each variable once", "[ams][qidi_box]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    SlotInfo cleared = backend.get_slot_info(0);
    cleared.material.clear();
    cleared.color_rgb = kAmsDefaultSlotColor;
    cleared.brand.clear();
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), cleared).success());
    static_cast<helix::AmsBackend&>(backend).clear_slot_override(0);
    for (const char* variable : {"filament_slot0", "color_slot0", "vendor_slot0"}) {
        CAPTURE(variable);
        CHECK(std::count_if(backend.sent.begin(), backend.sent.end(), [variable](const auto& g) {
                  return g.find(variable) != std::string::npos;
              }) == 1);
    }
}

TEST_CASE("QIDI Box Clear Spool erases the record only once Klipper runs the clear",
          "[ams][qidi_box][clear]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    SlotInfo branded = backend.get_slot_info(0);
    branded.brand = "eSUN";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), branded).success());
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    // Clear Spool: the cleared edit, then the record's erase, while Klipper
    // has not yet answered the clear.
    backend.hold = true;
    SlotInfo cleared = backend.get_slot_info(0);
    cleared.material.clear();
    cleared.color_rgb = kAmsDefaultSlotColor;
    cleared.brand.clear();
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), cleared).success());
    static_cast<helix::AmsBackend&>(backend).clear_slot_override(0);
    REQUIRE(backend.held_complete);
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    SECTION("Klipper rejects it: the record stays") {
        MoonrakerError err;
        err.message = "rejected";
        backend.held_error(err);
        const auto record = QidiBoxTestAccess::get_override(backend, 0);
        REQUIRE(record.has_value());
        CHECK(record->brand == "eSUN");
    }
    SECTION("Klipper runs it, or its answer times out and it may: the record goes") {
        if (GENERATE(false, true)) {
            backend.held_error(MoonrakerError::timeout("printer.gcode.script", 1000));
        } else {
            backend.held_complete();
        }
        CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    }
}

TEST_CASE("QIDI Box a relink Klipper rejects keeps the linked spool's Spoolman details",
          "[ams][qidi_box][spoolman]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    SlotInfo linked = backend.get_slot_info(0);
    linked.spoolman_id = 5;
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), linked).success());
    helix::ams::Observation spoolman(helix::ams::ObservationSource::Spoolman);
    spoolman.spoolman_id = 5;
    spoolman.brand = "Polymaker";
    helix::ams::ingest(harness.lane(0), spoolman);

    // The relink changes the Box's rows too, so it waits on Klipper.
    backend.hold = true;
    SlotInfo relinked = backend.get_slot_info(0);
    relinked.spoolman_id = 7;
    relinked.material = "ABS";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), relinked).success());
    REQUIRE(backend.held_error);
    MoonrakerError err;
    err.message = "rejected";
    backend.held_error(err);

    const auto sources = helix::ams::lane_sources(harness.lane(0));
    REQUIRE(sources.spoolman.has_value());
    CHECK(sources.spoolman->brand == std::string("Polymaker"));
}

TEST_CASE("QIDI Box a product name picks the row and becomes the spool's name",
          "[ams][qidi_box][write_path]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    SlotInfo info = backend.get_slot_info(0);
    info.material = "ABS Rapido";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), info).success());
    CHECK(std::find(backend.sent.begin(), backend.sent.end(),
                    "SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=11") != backend.sent.end());

    // The material line is what the Box holds; the pick is the spool's name.
    CHECK(backend.get_slot_info(0).material == "ABS");
    CHECK(backend.get_slot_info(0).spool_name == "ABS Rapido");
    const auto record = QidiBoxTestAccess::get_override(backend, 0);
    REQUIRE(record.has_value());
    CHECK(record->material == "ABS");
    CHECK(record->spool_name == "ABS Rapido");
}

TEST_CASE("QIDI Box a record's colour and material never fill what the Box states as unset",
          "[ams][qidi_box]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    // Another client zeroed the colour and filament rows; the record from an
    // earlier edit still names both.
    helix::ams::FilamentSlotOverride stale;
    stale.material = "ABS";
    stale.color_rgb = 0x060606u;
    stale.color_set = true;
    stale.brand = "eSUN";
    helix::ams::ingest(harness.lane(0), QidiBoxTestAccess::record_reading(backend, stale));
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 0}, {"color_slot0", 0}, {"vendor_slot0", 0}});

    const auto shown = backend.get_slot_info(0);
    CHECK(shown.material.empty());
    CHECK(shown.color_rgb == 0u);
    // The Box holds no brand of its own here, so the record's stands.
    CHECK(shown.brand == "eSUN");
}

TEST_CASE("QIDI Box a brand the vendor table lacks shows from the lane record", "[ams][qidi_box]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    // A brand the vendor table lacks is written as Generic (row 0).
    SlotInfo info = backend.get_slot_info(0);
    info.brand = "Polymaker";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), info).success());
    CHECK(std::find(backend.sent.begin(), backend.sent.end(),
                    "SAVE_VARIABLE VARIABLE=vendor_slot0 VALUE=0") != backend.sent.end());

    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 0}});
    CHECK(backend.get_slot_info(0).brand == "Polymaker");
}

TEST_CASE("QIDI Box apply_user_edit rejects out-of-range slot index",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    SlotInfo info;
    info.material = "PLA";
    REQUIRE_FALSE(helix::test::apply_edit(backend, -1, info).success());
    REQUIRE_FALSE(helix::test::apply_edit(backend, 99, info).success());
    REQUIRE(backend.sent.empty());
}

TEST_CASE("QIDI Box apply_user_edit accepts global slots from later boxes",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 2}});
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    SlotInfo info;
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0xFF362D;

    auto err = helix::test::apply_edit(backend, 5, info);
    REQUIRE(err.success());

    bool saw_fila = false;
    for (const auto& g : backend.sent) {
        saw_fila = saw_fila || g == "SAVE_VARIABLE VARIABLE=filament_slot5 VALUE=11";
    }
    REQUIRE(saw_fila);
}

TEST_CASE("QIDI Box apply_user_edit with no palette/vendor data still writes fila",
          "[ams][qidi_box][write_path]") {
    RecordingQidiBackend backend;
    // Only fila profiles loaded — no colordict / vendor_list.
    QidiBoxTestAccess::apply_filas_list(backend, "[fila1]\nfilament = PLA Rapido\ntype = PLA\n"
                                                 "min_temp = 190\nmax_temp = 240\n");
    SlotInfo info;
    info.material = "PLA";
    info.brand = "eSUN";
    info.color_rgb = 0x123456;

    auto err = helix::test::apply_edit(backend, 0, info);
    REQUIRE(err.success());
    // Only the filament_slot write — empty palette/vendor skip cleanly.
    REQUIRE(backend.sent.size() == 1);
    REQUIRE(backend.sent[0] == "SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=1");
}

TEST_CASE("QIDI Box apply_user_edit carries an explicit zero for a cleared field",
          "[ams][qidi_box][write_path][1633]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    // The Box states a full identity for slot 0, so the edit has an id to
    // clear and the fingerprint baseline the echo is judged against.
    QidiBoxTestAccess::parse_vars(
        backend,
        json{{"box_count", 1}, {"filament_slot0", 11}, {"color_slot0", 18}, {"vendor_slot0", 2}});

    auto sent_fila = [&backend] {
        for (const auto& g : backend.sent) {
            if (g.rfind("SAVE_VARIABLE VARIABLE=filament_slot0", 0) == 0) {
                return g;
            }
        }
        return std::string{};
    };
    auto sent_color = [&backend] {
        for (const auto& g : backend.sent) {
            if (g.rfind("SAVE_VARIABLE VARIABLE=color_slot0", 0) == 0) {
                return g;
            }
        }
        return std::string{};
    };

    SECTION("material cleared alone writes fila zero") {
        SlotInfo info = backend.get_slot_info(0);
        info.material.clear();

        helix::test::edit_slot_as_user(backend, 0, info);
        // The zero is the whole point: without it the Box keeps restating
        // fila 11 forever and the user's clear never reaches the variables.
        REQUIRE(sent_fila() == "SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=0");
        // The untouched colour still resolves to its row.
        REQUIRE(sent_color() == "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=18");

        // The zero echoes back as a fingerprint change while the edit is in
        // flight, which is ours, not a spool swap.
        QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 1},
                                                    {"filament_slot0", 0},
                                                    {"color_slot0", 18},
                                                    {"vendor_slot0", 2}});
        CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
    }

    SECTION("colour cleared alone writes color zero") {
        SlotInfo info = backend.get_slot_info(0);
        info.color_rgb = kAmsDefaultSlotColor;

        helix::test::edit_slot_as_user(backend, 0, info);
        REQUIRE(sent_color() == "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=0");
        // The untouched material keeps the row the Box holds: no rewrite.
        REQUIRE(sent_fila().empty());

        QidiBoxTestAccess::parse_vars(backend, json{{"box_count", 1},
                                                    {"filament_slot0", 11},
                                                    {"color_slot0", 0},
                                                    {"vendor_slot0", 2}});
        CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
    }

    SECTION("a cleared field the Box never held writes no zero") {
        // No fila was ever stated for slot 1, so an empty material has
        // nothing to clear and must not invent a write.
        SlotInfo info;
        info.material.clear();
        info.color_rgb = 0xFF362D;

        REQUIRE(helix::test::apply_edit(backend, 1, info).success());
        for (const auto& g : backend.sent) {
            CHECK(g.rfind("SAVE_VARIABLE VARIABLE=filament_slot1", 0) != 0);
        }
    }
}

// ---------------------------------------------------------------------------
// Error-center bridge: current_error()
// ---------------------------------------------------------------------------

TEST_CASE("QIDI Box current_error returns nullopt when no slots are blocked",
          "[ams][qidi_box][error-center]") {
    RecordingQidiBackend backend;
    // Default state: all slots UNKNOWN
    REQUIRE_FALSE(backend.current_error().has_value());

    // Slots with non-BLOCKED statuses also return nullopt
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"enable_box", 1},
                                               {"box_count", 1},
                                               {"slot0", 1}, // AVAILABLE
                                               {"slot1", 2}, // LOADED
                                               {"slot2", 0}, // EMPTY
                                               {"slot3", 1}, // AVAILABLE
                                           });
    REQUIRE_FALSE(backend.current_error().has_value());
}

TEST_CASE("QIDI Box current_error returns CRITICAL event for first blocked slot",
          "[ams][qidi_box][error-center]") {
    RecordingQidiBackend backend;
    // slot1 blocked (value -3 = runout-during-print)
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"enable_box", 1},
                                               {"box_count", 1},
                                               {"slot0", 1},  // AVAILABLE
                                               {"slot1", -3}, // BLOCKED
                                               {"slot2", 1},  // AVAILABLE
                                               {"slot3", 1},  // AVAILABLE
                                           });

    auto ev = backend.current_error();
    REQUIRE(ev.has_value());
    CHECK(ev->source == helix::ErrorSource::QIDI);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK_FALSE(ev->title.empty());
    // The whole label, not just the digit: the noun comes from the backend's
    // lane_noun() and the number from lane_number(), and a user reads both.
    CHECK(ev->detail.find("Slot 2") != std::string::npos);
    CHECK(ev->sticky);
    // Recovery has one dismiss affordance — a button-less modal is a non-dismissible
    // UI trap (RecoveryModalPresenter with 0 buttons hides the button container).
    CHECK(ev->recovery_actions.size() == 1);
    // Empty gcode == dismiss: closes the modal, sends nothing. Previously this
    // had to be a Klipper comment because a blank gcode was sent as the LABEL
    // ("OK" to Klipper); that fallback is gone (#1172).
    CHECK(ev->recovery_actions[0].gcode.empty());
}

TEST_CASE("QIDI Box current_error scans slots from later boxes", "[ams][qidi_box][error-center]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend,
                                  json{
                                      {"enable_box", 1}, {"box_count", 2}, {"slot5", -3}, // BLOCKED
                                  });

    auto ev = backend.current_error();
    REQUIRE(ev.has_value());
    CHECK(ev->detail.find("Slot 6") != std::string::npos); // 1-based: global slot 5
}

TEST_CASE("QIDI Box current_error picks the first blocked slot when multiple blocked",
          "[ams][qidi_box][error-center]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"enable_box", 1},
                                               {"box_count", 1},
                                               {"slot0", -1}, // BLOCKED (slot-load-fail)
                                               {"slot1", -2}, // BLOCKED (extruder-load-fail)
                                               {"slot2", 1},
                                               {"slot3", 1},
                                           });

    auto ev = backend.current_error();
    REQUIRE(ev.has_value());
    // First blocked slot is index 0 → lane 1
    CHECK(ev->detail.find("Slot 1") != std::string::npos);
}

TEST_CASE("QIDI Box current_error clears when slot unblocks", "[ams][qidi_box][error-center]") {
    RecordingQidiBackend backend;
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"enable_box", 1},
                                               {"box_count", 1},
                                               {"slot0", -1}, // BLOCKED
                                               {"slot1", 1},
                                               {"slot2", 1},
                                               {"slot3", 1},
                                           });
    REQUIRE(backend.current_error().has_value());

    // Slot recovers (positive value = AVAILABLE)
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"enable_box", 1},
                                               {"box_count", 1},
                                               {"slot0", 1}, // was BLOCKED, now AVAILABLE
                                               {"slot1", 1},
                                               {"slot2", 1},
                                               {"slot3", 1},
                                           });
    REQUIRE_FALSE(backend.current_error().has_value());
}

// =====================================================================
// AmsAction::ERROR from BLOCKED lane (AmsErrorBridge hook)
// =====================================================================
// AmsErrorBridge fires when a backend's action transitions INTO ERROR and
// current_error() returns an event. QIDI's parser never set ERROR — it only
// ever wrote LOADING or IDLE — so the bridge was unreachable in production.
// Fix: any BLOCKED slot forces action = ERROR with higher precedence than
// is_tool_change (a mid-flight change on a broken lane is still ERROR).

TEST_CASE("QIDI Box blocked lane sets action to ERROR so AmsErrorBridge fires",
          "[ams][qidi_box][error-center]") {
    RecordingQidiBackend backend;
    REQUIRE(backend.get_system_info().action == AmsAction::IDLE);

    // Feed a negative slot (runout-during-print = -3). action must become ERROR.
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"enable_box", 1},
                                               {"slot0", 1},
                                               {"slot1", -3},
                                               {"slot2", 1},
                                               {"slot3", 1},
                                           });
    REQUIRE(backend.get_system_info().action == AmsAction::ERROR);

    // Feed all-valid slots. action must leave ERROR.
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"enable_box", 1},
                                               {"slot0", 1},
                                               {"slot1", 1},
                                               {"slot2", 1},
                                               {"slot3", 1},
                                           });
    REQUIRE(backend.get_system_info().action != AmsAction::ERROR);
}

// =====================================================================
// Homing guard (Layer 2): refuse toolhead-motion filament ops while a
// print is active. QIDI gates via refuse_if_printing() directly (it does
// NOT use check_preconditions()'s running_/busy checks). A mid-print
// load/unload moves the toolhead and can collide with the part.
// =====================================================================

namespace {

// RecordingQidiBackend variant that keeps a real (mock) api_ so
// refuse_if_printing() can read the live print-job state, while still capturing
// emitted gcode so "sent nothing" is verifiable.
class RecordingQidiWithApi : public AmsBackendQidi {
  public:
    RecordingQidiWithApi(MoonrakerAPI* api, helix::MoonrakerClient* client)
        : AmsBackendQidi(api, client) {}
    helix::AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode,
                                  helix::SharedCallback<void()> on_complete) override {
        sent.push_back(gcode);
        (void)on_complete;
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()>,
                                  helix::SharedCallback<void(const MoonrakerError&)> on_error,
                                  bool /*silent*/) override {
        sent.push_back(gcode);
        last_error = std::move(on_error);
        return helix::AmsErrorHelper::success();
    }
    /// Answers the last script sent with an error callback.
    helix::SharedCallback<void(const MoonrakerError&)> last_error;
    std::vector<std::string> sent;
};

struct QidiHomingGuardFixture : public LVGLTestFixture {
    QidiHomingGuardFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
        backend = std::make_unique<RecordingQidiWithApi>(api.get(), &mock_client);
        // Force the synchronous execute_gcode() path (no CLEAR_NOZZLE wipe →
        // no ensure_homed_then() async query), so a STANDBY load emits gcode
        // synchronously and `sent` is deterministic. M603 keeps unload one-line.
        QidiBoxTestAccess::set_fw_caps(*backend, /*m603=*/true, /*clear_nozzle=*/false);
    }
    void set_print_state(helix::PrintJobState s) {
        helix::test::set_wire_state(state, s);
    }
    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<RecordingQidiWithApi> backend;
};

} // namespace

TEST_CASE_METHOD(QidiHomingGuardFixture,
                 "QIDI load/unload/change_tool refuse while PRINTING, proceed while PAUSED",
                 "[ams][qidi_box][homing_guard]") {
    auto check_refused = [](helix::AmsError err, const std::vector<std::string>& sent,
                            const std::string& expected_msg) {
        CHECK_FALSE(err.success());
        CHECK(err.result == helix::AmsResult::WRONG_STATE);
        CHECK(err.user_msg == expected_msg);
        CHECK(sent.empty());
    };

    SECTION("PRINTING blocks all three ops") {
        const std::string msg = "Cannot run filament operation while printing";
        set_print_state(helix::PrintJobState::PRINTING);
        check_refused(backend->load_filament(2), backend->sent, msg);
        check_refused(backend->unload_filament(1), backend->sent, msg);
        check_refused(backend->change_tool(0), backend->sent, msg);
        // QIDI does not self-home, so pausing is a recovery it can honour —
        // the copy says so rather than "finish or cancel the print".
        CHECK(backend->load_filament(2).suggestion.find("Pause the print") != std::string::npos);
    }

    SECTION("PAUSED permits all three ops — QIDI does not self-home") {
        // Pause-then-swap is the runout / colour-change recovery workflow, and
        // nothing QIDI dispatches homes on its own: the unload is M603, and the
        // only toolhead move in the load path (CLEAR_NOZZLE) is routed through
        // ensure_homed_then() precisely BECAUSE the stock macro has no homing
        // guard of its own. ensure_homed_then() emits G28 only when
        // toolhead.homed_axes lacks "xyz", which a paused print never does, and
        // Layer 1 (reject_homing_during_active_print) would refuse it anyway.
        // Only AmsBackend::filament_ops_self_home() backends (AD5X IFS) still
        // refuse here — see test_ams_paused_filament_ops.cpp.
        set_print_state(helix::PrintJobState::PAUSED);
        REQUIRE(backend->load_filament(2).success());
        CHECK_FALSE(backend->sent.empty());
        backend->sent.clear();
        REQUIRE(backend->unload_filament(1).success());
        CHECK_FALSE(backend->sent.empty());
        backend->sent.clear();
        REQUIRE(backend->change_tool(0).success());
        CHECK_FALSE(backend->sent.empty());
    }
}

TEST_CASE_METHOD(QidiHomingGuardFixture,
                 "QIDI load/unload/change_tool proceed to gcode-emit when not printing",
                 "[ams][qidi_box][homing_guard]") {
    SECTION("STANDBY: load_filament emits gcode") {
        set_print_state(helix::PrintJobState::STANDBY);
        REQUIRE(backend->load_filament(2).success());
        CHECK_FALSE(backend->sent.empty());
    }

    SECTION("STANDBY: unload_filament emits gcode") {
        set_print_state(helix::PrintJobState::STANDBY);
        REQUIRE(backend->unload_filament(1).success());
        CHECK_FALSE(backend->sent.empty());
    }

    SECTION("STANDBY: change_tool emits gcode (delegates to load)") {
        set_print_state(helix::PrintJobState::STANDBY);
        REQUIRE(backend->change_tool(0).success());
        CHECK_FALSE(backend->sent.empty());
    }

    SECTION("COMPLETE: load_filament emits gcode") {
        set_print_state(helix::PrintJobState::COMPLETE);
        REQUIRE(backend->load_filament(2).success());
        CHECK_FALSE(backend->sent.empty());
    }
}

TEST_CASE_METHOD(QidiHomingGuardFixture,
                 "QIDI turns the nozzle off after a load or unload Klipper fails, not in a print",
                 "[ams][qidi_box][homing_guard]") {
    using E = MoonrakerErrorType;
    using P = helix::PrintJobState;
    struct Row {
        E error;
        P state;
        bool cools;
    };
    for (const Row& row :
         {Row{E::JSON_RPC_ERROR, P::STANDBY, true}, Row{E::TIMEOUT, P::STANDBY, false},
          Row{E::JSON_RPC_ERROR, P::PRINTING, false}, Row{E::JSON_RPC_ERROR, P::PAUSED, false}}) {
        for (const bool load : {true, false}) {
            CAPTURE(static_cast<int>(row.error), static_cast<int>(row.state), load);
            set_print_state(P::STANDBY);
            REQUIRE((load ? backend->load_filament(2) : backend->unload_filament(1)).success());
            backend->sent.clear();
            set_print_state(row.state);
            MoonrakerError err;
            err.type = row.error;
            REQUIRE(backend->last_error);
            backend->last_error(err);
            CHECK(backend->sent ==
                  (row.cools ? std::vector<std::string>{"M104 S0"} : std::vector<std::string>{}));
        }
    }
}

TEST_CASE("QIDI adjusts live on a plain heater and not once the box owns the timer",
          "[ams][qidi][dryer][capability]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(backend, nlohmann::json{{"box_count", 1}});

    SECTION("plain heater_generic: SET_HEATER_TEMPERATURE retargets, we own the clock") {
        auto d = backend.get_dryer_info(0);
        REQUIRE(d.supported);
        CHECK(d.supports_live_temp);
        CHECK(d.supports_live_duration);
    }

    SECTION("box_extras timer: ENABLE_BOX_DRY owns the cycle, END_TIME is whole hours") {
        QidiBoxTestAccess::apply_box_extras(
            backend, nlohmann::json{{"box_drying_state", {{"box1", {{"end_time", 0}}}}}});
        auto d = backend.get_dryer_info(0);
        CHECK_FALSE(d.supports_live_temp);
        CHECK_FALSE(d.supports_live_duration);
    }
}

// =====================================================================
// Spool-swap detection: a changed RFID fingerprint outranks edits made
// for the previous spool, the same contract CFS and Snapmaker enforce
// through the shared SlotFingerprintTracker.
// =====================================================================

namespace {
// Per-test tmp cache dir, same idiom as test_ams_backend_cfs.cpp.
struct QidiTmpCacheDir {
    std::filesystem::path path;
    explicit QidiTmpCacheDir(const std::string& suffix) {
        path = std::filesystem::temp_directory_path() /
               ("qidi_cache_" + suffix + "_" + std::to_string(::getpid()));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~QidiTmpCacheDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
} // namespace

TEST_CASE("QIDI Box tag fingerprint change clears a prior user edit", "[ams][qidi_box]") {
    QidiTmpCacheDir tmp("swap_clears");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendQidi> harness(&api, nullptr);
    AmsBackendQidi& backend = *harness;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "qidi");
    QidiBoxTestAccess::inject_override_store(backend, std::move(store));

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF362D"}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spool_name = "PolyLite Red";
    ovr.spoolman_id = 42;
    QidiBoxTestAccess::seed_override(backend, 0, ovr);

    // First observation establishes the baseline whatever the override says.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    // A different spool's tag: new ids on all three fields.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 11}, {"color_slot0", 2}, {"vendor_slot0", 2}});

    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    const auto lane = helix::ams::lane_sources(harness.lane(0));
    CHECK_FALSE(lane.pending.has_value());
    CHECK_FALSE(lane.record.has_value());

    // The new tag's identity is what the slot shows now.
    const auto info = backend.get_slot_info(0);
    CHECK(info.material == "ABS");
    CHECK(info.brand == "eSUN");
    REQUIRE(helix::QidiBoxTestAccess::get_color(backend, 2).has_value());
    CHECK(info.color_rgb == *helix::QidiBoxTestAccess::get_color(backend, 2));
}

TEST_CASE("QIDI Box unchanged tag fingerprint keeps a user edit", "[ams][qidi_box]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendQidi> harness(&api, nullptr);
    AmsBackendQidi& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    QidiBoxTestAccess::seed_override(backend, 0, ovr);

    const json tag{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}};
    QidiBoxTestAccess::parse_vars(backend, tag);
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");

    // The same spool re-observed on a later poll.
    QidiBoxTestAccess::parse_vars(backend, tag);

    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
}

TEST_CASE("QIDI Box first tag observation is a baseline, not a clear", "[ams][qidi_box]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendQidi> harness(&api, nullptr);
    AmsBackendQidi& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    QidiBoxTestAccess::seed_override(backend, 0, ovr);

    // The very first fingerprint the Box reports disagrees with the restored
    // override, and still must not clear it: nothing was swapped, the screen
    // just started watching.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");
    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
}

TEST_CASE("QIDI Box own identity push echo does not clear the edit", "[ams][qidi_box]") {
    // execute_gcode must succeed for the echo to be expected at all, and the
    // null-API backend refuses it, so the recording subclass stands in.
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");

    // The user's edit resolves to fila 11 (ABS), palette row 2 (the exact
    // 0x060606 entry), vendor 2 (eSUN).
    auto info = backend.get_slot_info(0);
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0x060606u;
    helix::test::edit_slot_as_user(backend, 0, info);

    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    bool wrote_fila = false, wrote_color = false, wrote_vendor = false;
    for (const auto& g : backend.sent) {
        wrote_fila |= g.find("VARIABLE=filament_slot0 VALUE=11") != std::string::npos;
        wrote_color |= g.find("VARIABLE=color_slot0 VALUE=2") != std::string::npos;
        wrote_vendor |= g.find("VARIABLE=vendor_slot0 VALUE=2") != std::string::npos;
    }
    REQUIRE(wrote_fila);
    REQUIRE(wrote_color);
    REQUIRE(wrote_vendor);

    // Firmware echoes the written ids back: same composite the edit just
    // pushed, which must read as our own echo rather than a swap.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 11}, {"color_slot0", 2}, {"vendor_slot0", 2}});

    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
}

TEST_CASE("QIDI Box a write that never dispatched is refused and saves nothing",
          "[ams][qidi_box]") {
    // No API connection: every SAVE_VARIABLE dispatch fails.
    helix::test::RegisteredBackend<AmsBackendQidi> harness(nullptr, nullptr);
    AmsBackendQidi& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    auto info = backend.get_slot_info(0);
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0x060606u;
    const auto err = backend.commit_user_edit(0, backend.get_slot_info(0), info);

    CHECK_FALSE(err.success());
    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK_FALSE(helix::ams::lane_sources(harness.lane(0)).pending.has_value());
    CHECK(backend.get_slot_info(0).material == "PLA");

    // The ids the failed write would have written, arriving from outside,
    // are another client's edit and show as the Box states them.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 11}, {"color_slot0", 2}, {"vendor_slot0", 2}});
    CHECK(backend.get_slot_info(0).material == "ABS");
}

TEST_CASE("QIDI Box a user edit persists its override to the lane_data record", "[ams][qidi_box]") {
    QidiTmpCacheDir tmp("edit_persists");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendQidi> harness(&api, nullptr);
    AmsBackendQidi& backend = *harness;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "qidi");
    QidiBoxTestAccess::inject_override_store(backend, std::move(store));

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    auto info = backend.get_slot_info(0);
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0x060606u;
    helix::test::edit_slot_as_user(backend, 0, info);
    // Klipper's answer to the SAVE_VARIABLEs lands through the update queue.
    helix::ui::UpdateQueue::instance().drain();

    // Round-trip through the wire format rather than asserting field spellings.
    const auto rec = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE_FALSE(rec.is_null());
    const auto parsed = helix::ams::from_lane_data_record(rec);
    REQUIRE(parsed.has_value());
    CHECK(parsed->first == 0);
    CHECK(parsed->second.brand == "eSUN");
}

TEST_CASE("QIDI Box startup loads persisted overrides from the database", "[ams][qidi_box]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendQidi> harness(&api, nullptr);
    AmsBackendQidi& backend = *harness;

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    mock_printer.client.mock_db_set("lane_data", "lane1", helix::ams::to_lane_data_record(0, ovr));

    QidiBoxTestAccess::start_load(backend);

    const auto loaded = QidiBoxTestAccess::get_override(backend, 0);
    REQUIRE(loaded.has_value());
    CHECK(loaded->brand == "Polymaker");
    CHECK(loaded->spoolman_id == 42);
}

TEST_CASE("QIDI Box clear_slot_override erases the edit, its lane record and the persisted copy",
          "[ams][qidi_box]") {
    QidiTmpCacheDir tmp("clear_request");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendQidi> harness(&api, nullptr);
    AmsBackendQidi& backend = *harness;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "qidi");
    QidiBoxTestAccess::inject_override_store(backend, std::move(store));

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(backend, json{{"vendor_slot0", 2}});
    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    json{{"vendor", "Polymaker"}, {"spool_id", 42}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    QidiBoxTestAccess::seed_override(backend, 0, ovr);
    REQUIRE(backend.get_slot_info(0).brand == "eSUN");

    backend.clear_slot_override(0);

    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    const auto lane = helix::ams::lane_sources(harness.lane(0));
    CHECK_FALSE(lane.pending.has_value());
    CHECK_FALSE(lane.record.has_value());
    // The clear resets what the slot showed from the tag too; the next parse
    // re-states it.
    CHECK(backend.get_slot_info(0).brand.empty());
}

TEST_CASE("QIDI Box a poll between the edit and its echo keeps the edit on screen",
          "[ams][qidi_box]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");

    auto info = backend.get_slot_info(0);
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0x060606u;
    helix::test::edit_slot_as_user(backend, 0, info);
    REQUIRE(backend.get_slot_info(0).material == "ABS");

    // The poll races the SAVE_VARIABLE echo: the Box still reports the old
    // ids, which the fingerprint reads as the same spool. The frame's tag
    // paint must not overwrite the fields the user just declared.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    const auto shown = backend.get_slot_info(0);
    CHECK(shown.material == "ABS");
    CHECK(shown.brand == "eSUN");
    CHECK(shown.color_rgb == 0x060606u);
}

// =====================================================================
// Clear Spool: the Box has no clear command, so erasing what the firmware
// remembers is three bare-int SAVE_VARIABLEs (row ids start at 1, so 0
// names no row and reads as unset).
// =====================================================================

TEST_CASE("QIDI Box clearing a spool writes the three identity zeros", "[ams][qidi_box]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");

    clear_as_the_menu_does(backend, 0);

    for (const char* gcode : {"SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=0",
                              "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=0",
                              "SAVE_VARIABLE VARIABLE=vendor_slot0 VALUE=0"}) {
        CAPTURE(gcode);
        REQUIRE(std::find(backend.sent.begin(), backend.sent.end(), std::string(gcode)) !=
                backend.sent.end());
    }
}

TEST_CASE("QIDI Box a cleared slot reads as no identity once the zero echo lands",
          "[ams][qidi_box]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(backend.get_slot_info(0).material == "PLA");
    REQUIRE(backend.get_slot_info(0).brand == "QIDI");
    REQUIRE(backend.get_slot_info(0).color_rgb == 0xFF362Du);

    clear_as_the_menu_does(backend, 0);
    // The request blanks the slot immediately; the Box still remembers until
    // the zero writes land.
    CHECK(backend.get_slot_info(0).material.empty());
    CHECK(backend.get_slot_info(0).brand.empty());
    CHECK(backend.get_slot_info(0).color_rgb == 0);

    // The zero writes race the polls: the next poll still carries the old ids
    // and repaints the tag.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(backend.get_slot_info(0).material == "PLA");

    // The echo: all three ids read back as unset, and the slot must not keep
    // the last paint.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 0}, {"color_slot0", 0}, {"vendor_slot0", 0}});
    const auto shown = backend.get_slot_info(0);
    CHECK(shown.material.empty());
    CHECK(shown.brand.empty());
    CHECK(shown.color_rgb == 0);
}

TEST_CASE("QIDI Box an edit racing the clear's zero echoes survives them", "[ams][qidi_box]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");

    clear_as_the_menu_does(backend, 0);

    // The user re-edits before the zero writes land: the edit stages a fresh
    // override and queues its own SAVE_VARIABLEs behind the clear's.
    auto info = backend.get_slot_info(0);
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0x060606u;
    helix::test::edit_slot_as_user(backend, 0, info);
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    // A mixed echo: the clear's filament write landed, its colour and vendor
    // writes have not. Reading that as a spool swap would erase an edit the
    // user made moments ago.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 0}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK(backend.get_slot_info(0).material == "ABS");
}

TEST_CASE("QIDI Box clear writes the firmware zeros while a print is active", "[ams][qidi_box]") {
    MockPrinter mock_printer;
    auto& state = mock_printer.state;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<RecordingQidiBackend> harness(&api);
    RecordingQidiBackend& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    QidiBoxTestAccess::seed_override(backend, 0, ovr);
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    helix::test::set_wire_state(state, helix::PrintJobState::PRINTING);
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Printing);

    clear_as_the_menu_does(backend, 0);

    // SAVE_VARIABLE moves nothing, so the print does not hold the writes back;
    // without them the next poll repaints the old ids over the clear.
    for (const char* gcode : {"SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=0",
                              "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=0",
                              "SAVE_VARIABLE VARIABLE=vendor_slot0 VALUE=0"}) {
        CAPTURE(gcode);
        CHECK(std::find(backend.sent.begin(), backend.sent.end(), std::string(gcode)) !=
              backend.sent.end());
    }
    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK(backend.get_slot_info(0).material.empty());
}

TEST_CASE("QIDI Box a quoted SAVE_VARIABLE value paints the slot", "[ams][qidi_box]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    // Qidi Studio writes VALUE="5"; save_variables.py evaluates the literal,
    // so the id arrives as a JSON string rather than an int.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", "1"}, {"color_slot0", "18"}, {"vendor_slot0", "1"}});

    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");
    REQUIRE(backend.get_slot_info(0).material == "PLA");
    REQUIRE(backend.get_slot_info(0).brand == "QIDI");
    REQUIRE(backend.get_slot_info(0).color_rgb == 0xFF362Du);
}

TEST_CASE("QIDI Box a non-integer slot id keeps the last stated id", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);

    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"filament_slot0", 42},
                                               {"color_slot1", 3},
                                           });
    // A value that is neither an int nor digits is ignored - the previously
    // stated id stays. Whitespace around the digits is still digits.
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"filament_slot0", "PLA"},
                                               {"color_slot1", " 4 "},
                                           });
    CHECK(QidiBoxTestAccess::filament_id(backend, 0) == 42);
    CHECK(QidiBoxTestAccess::color_id(backend, 1) == 4);
    // A negative id names no palette row, in either spelling.
    QidiBoxTestAccess::parse_vars(backend, json{
                                               {"filament_slot0", -7},
                                               {"color_slot1", "-7"},
                                           });
    CHECK(QidiBoxTestAccess::filament_id(backend, 0) == 42);
    CHECK(QidiBoxTestAccess::color_id(backend, 1) == 4);
}
TEST_CASE("QIDI Box a restart compares against the fingerprint the record carried",
          "[ams][qidi_box]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    // A record as a session running older code left it: a user override with
    // no fingerprint. Session 1 boots on it, observes the tag, and the
    // observation must persist into the record - two backends over one mock
    // DB stand in for two app lifetimes.
    helix::ams::FilamentSlotOverride saved;
    saved.brand = "Polymaker";
    saved.spoolman_id = 42;
    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    helix::ams::to_lane_data_record(0, saved));
    {
        helix::test::RegisteredBackend<AmsBackendQidi> session1(&api, nullptr);
        QidiBoxTestAccess::apply_filas_list(*session1, kStockFilasExcerpt);
        QidiBoxTestAccess::start_load(*session1);
        REQUIRE(QidiBoxTestAccess::get_override(*session1, 0).has_value());
        QidiBoxTestAccess::parse_vars(
            *session1, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
        const auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
        REQUIRE(!stored.is_null());
        REQUIRE(stored.contains("helix_fingerprint"));
        CHECK(stored.at("helix_fingerprint") == "1|18");
    }

    SECTION("a swap made while the app was down clears the override") {
        helix::test::RegisteredBackend<AmsBackendQidi> session2(&api, nullptr);
        QidiBoxTestAccess::apply_filas_list(*session2, kStockFilasExcerpt);
        QidiBoxTestAccess::start_load(*session2);
        // The loaded record's fingerprint is the baseline, so the first frame
        // after restart is a comparison, not a first observation.
        REQUIRE(QidiBoxTestAccess::get_override(*session2, 0).has_value());
        QidiBoxTestAccess::parse_vars(
            *session2, json{{"filament_slot0", 11}, {"color_slot0", 2}, {"vendor_slot0", 2}});
        CHECK_FALSE(QidiBoxTestAccess::get_override(*session2, 0).has_value());
        CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
        // The new tag's identity is what the slot shows.
        CHECK(session2->get_slot_info(0).material == "ABS");
        CHECK(session2->get_slot_info(0).brand == "eSUN");
    }

    SECTION("the same spool across a restart keeps the override") {
        helix::test::RegisteredBackend<AmsBackendQidi> session2(&api, nullptr);
        QidiBoxTestAccess::apply_filas_list(*session2, kStockFilasExcerpt);
        QidiBoxTestAccess::start_load(*session2);
        QidiBoxTestAccess::parse_vars(
            *session2, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
        const auto ovr = QidiBoxTestAccess::get_override(*session2, 0);
        REQUIRE(ovr.has_value());
        CHECK(ovr->brand == "Polymaker");
        CHECK(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    }
}

TEST_CASE("clearing a QIDI Box slot takes the linked spool's brand off it",
          "[ams][qidi_box][lane]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<RecordingQidiBackend> harness(&api);
    RecordingQidiBackend& backend = *harness;

    // A linked Spoolman spool states brand and spool name as lane records.
    SpoolInfo spool;
    spool.id = 1;
    spool.vendor = "Polymaker";
    spool.filament_name = "PolyLite Red";
    helix::test::spool_states(backend, 0, spool);
    backend.repaint_slot_from_lane(0);
    REQUIRE(backend.get_slot_info(0).brand == "Polymaker");
    REQUIRE(backend.get_slot_info(0).spool_name == "PolyLite Red");

    // Field for field what ui_ams_detail does on CLEAR_SPOOL: blank the
    // identity fields, drop the Spoolman handles, commit as a user edit. The
    // lane no longer states brand or spool name and apply_resolved() cannot
    // retire a field no source observes - and nothing on this Box ever
    // restates either - so only the repaint's clear takes them off.
    SlotInfo cleared = backend.get_slot_info(0);
    cleared.material.clear();
    cleared.color_rgb = kAmsDefaultSlotColor;
    cleared.color_name.clear();
    cleared.multi_color_hexes.clear();
    cleared.brand.clear();
    cleared.catalog_id.clear();
    cleared.product_name.clear();
    cleared.clear_spoolman_link();
    cleared.remaining_weight_g = -1;
    cleared.total_weight_g = -1;
    helix::test::edit_slot_as_user(backend, 0, cleared);

    CHECK(backend.get_slot_info(0).brand.empty());
    CHECK(backend.get_slot_info(0).spool_name.empty());
}

TEST_CASE("QIDI Box explains an unavailable eject", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(backend, json{{"slot0", 0}, {"slot1", 1}});

    SECTION("force_move off with filament in the lane") {
        QidiBoxTestAccess::set_force_move(backend, false);
        REQUIRE_FALSE(backend.supports_lane_eject());
        CHECK_FALSE(backend.eject_unavailable_reason(1).empty());
        // An empty lane has nothing to eject, so there is nothing to explain.
        CHECK(backend.eject_unavailable_reason(0).empty());
    }

    SECTION("force_move on") {
        QidiBoxTestAccess::set_force_move(backend, true);
        REQUIRE(backend.supports_lane_eject());
        CHECK(backend.eject_unavailable_reason(1).empty());
    }

    SECTION("an out-of-range slot") {
        QidiBoxTestAccess::set_force_move(backend, false);
        CHECK(backend.eject_unavailable_reason(-1).empty());
        CHECK(backend.eject_unavailable_reason(99).empty());
    }

    SECTION("the base backend has no reason") {
        helix::AmsBackendMock mock(4);
        CHECK(mock.eject_unavailable_reason(1).empty());
    }
}

// =====================================================================
// String filament ids and colour lists (Box firmware 02.03.01.21 and later)
// =====================================================================
//
// The stock screen saves `filament_slot<N> = 'QFA90'` and
// `color_slot<N> = ['228332']`, and multi_color_controller publishes each
// slot already resolved under `box.box<B>_filament_info_<I>_*`.

static json make_controller_slot_notification(int box, int slot_in_box, const json& fields) {
    json box_obj = json::object();
    const std::string prefix =
        "box" + std::to_string(box) + "_filament_info_" + std::to_string(slot_in_box) + "_";
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        box_obj[prefix + it.key()] = it.value();
    }
    return json{{"multi_color_controller", json{{"box", box_obj}}}};
}

static const json kControllerGenericPla{
    {"filament_id", "QFA90"},  {"filament_type", "PLA"},
    {"vendor_str", "Generic"}, {"color_rgb_str", json::array({"228332"})},
    {"min_temp", 190},         {"max_temp", 240}};

TEST_CASE("QIDI Box a colour list paints its RGB without the palette",
          "[ams][qidi_box][qidi_string_ids]") {
    AmsBackendQidi backend(nullptr, nullptr);
    // No officiall_filas_list yet: the list spells the colour itself.
    QidiBoxTestAccess::parse_vars(backend, json{{"color_slot0", json::array({"228332"})}});
    CHECK(backend.get_slot_info(0).color_rgb == 0x228332u);

    QidiBoxTestAccess::parse_vars(backend, json{{"color_slot0", json::array({"#fafafa"})}});
    CHECK(backend.get_slot_info(0).color_rgb == 0xFAFAFAu);

    // An empty list states no colour, the same as a zero row id.
    AmsBackendQidi zero_row(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(zero_row, json{{"color_slot0", 0}});
    QidiBoxTestAccess::parse_vars(backend, json{{"color_slot0", json::array()}});
    CHECK(backend.get_slot_info(0).color_rgb != 0xFAFAFAu);
    CHECK(backend.get_slot_info(0).color_rgb == zero_row.get_slot_info(0).color_rgb);
}

TEST_CASE("QIDI Box a string filament id resolves from the controller's slot info",
          "[ams][qidi_box][qidi_string_ids]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    SECTION("controller info and save_variables in one notification") {
        json status = make_controller_slot_notification(0, 1, kControllerGenericPla);
        status["save_variables"] =
            json{{"variables",
                  json{{"filament_slot1", "QFA90"}, {"color_slot1", json::array({"228332"})}}}};
        QidiBoxTestAccess::handle_status(backend, status);
    }
    SECTION("controller info after save_variables") {
        QidiBoxTestAccess::parse_vars(
            backend, json{{"filament_slot1", "QFA90"}, {"color_slot1", json::array({"228332"})}});
        CHECK(backend.get_slot_info(1).material.empty());
        QidiBoxTestAccess::handle_status(
            backend, make_controller_slot_notification(0, 1, kControllerGenericPla));
    }

    const auto s = backend.get_slot_info(1);
    CHECK(s.material == "PLA");
    CHECK(s.brand == "Generic");
    CHECK(s.color_rgb == 0x228332u);
    CHECK(s.nozzle_temp_min == 190);
    CHECK(s.nozzle_temp_max == 240);
}

TEST_CASE("QIDI Box a partial controller update keeps the slot's other fields",
          "[ams][qidi_box][qidi_string_ids]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::parse_vars(backend, json{{"filament_slot2", "QFA90"}});
    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(0, 2, kControllerGenericPla));
    REQUIRE(backend.get_slot_info(2).material == "PLA");

    // Subscription updates carry only the keys that changed.
    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(0, 2, json{{"max_temp", 230}}));
    const auto s = backend.get_slot_info(2);
    CHECK(s.material == "PLA");
    CHECK(s.brand == "Generic");
    CHECK(s.nozzle_temp_max == 230);
}

TEST_CASE("QIDI Box a numeric id keeps the Box tables over controller info",
          "[ams][qidi_box][qidi_string_ids]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    json status = make_controller_slot_notification(0, 0, kControllerGenericPla);
    status["save_variables"] =
        json{{"variables", json{{"filament_slot0", 11}, {"color_slot0", 18}, {"vendor_slot0", 2}}}};
    QidiBoxTestAccess::handle_status(backend, status);

    const auto s = backend.get_slot_info(0);
    CHECK(s.material == "ABS");
    CHECK(s.brand == "eSUN");
    CHECK(s.color_rgb == 0xFF362Du);
}

TEST_CASE("QIDI Box string ids and colour lists fingerprint the spool",
          "[ams][qidi_box][qidi_string_ids]") {
    MockPrinter mock_printer;
    helix::test::RegisteredBackend<AmsBackendQidi> harness(&mock_printer.api, nullptr);
    AmsBackendQidi& backend = *harness;

    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(0, 0, kControllerGenericPla));
    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(
                     0, 3, json{{"filament_id", "QFB10"}, {"filament_type", "ABS"}}));

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    QidiBoxTestAccess::seed_override(backend, 0, ovr);

    const json tag{{"filament_slot0", "QFA90"}, {"color_slot0", json::array({"228332"})}};
    QidiBoxTestAccess::parse_vars(backend, tag);
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#228332");

    // The same spool re-observed keeps the edit.
    QidiBoxTestAccess::parse_vars(backend, tag);
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    // A different spool clears it.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", "QFB10"}, {"color_slot0", json::array({"228332"})}});
    CHECK(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFB10|#228332");
    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
}

TEST_CASE("QIDI Box our edit's echo over string ids is not a swap",
          "[ams][qidi_box][qidi_string_ids]") {
    helix::test::RegisteredBackend<RecordingQidiBackend> harness;
    RecordingQidiBackend& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(0, 0, kControllerGenericPla));
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", "QFA90"}, {"color_slot0", json::array({"228332"})}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#228332");

    auto info = backend.get_slot_info(0);
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0x060606u;
    helix::test::edit_slot_as_user(backend, 0, info);
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    // The filament write lands before the colour write.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", 11}, {"color_slot0", json::array({"228332"})}});
    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());

    QidiBoxTestAccess::parse_vars(backend, json{{"filament_slot0", 11}, {"color_slot0", 2}});
    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK(backend.get_slot_info(0).material == "ABS");
}

TEST_CASE("QIDI Box the same spool restated as a product id keeps the edit",
          "[ams][qidi_box][qidi_string_ids]") {
    MockPrinter mock_printer;
    helix::test::RegisteredBackend<AmsBackendQidi> harness(&mock_printer.api, nullptr);
    AmsBackendQidi& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    // The firmware has told us QFA90 is PLA.
    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(
                     0, 3, json{{"filament_id", "QFA90"}, {"filament_type", "PLA"}}));

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    QidiBoxTestAccess::seed_override(backend, 0, ovr);

    // fila row 1 is PLA, palette row 1 is #FAFAFA.
    QidiBoxTestAccess::parse_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 1}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|1");

    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", "QFA90"}, {"color_slot0", json::array({"FAFAFA"})}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#FAFAFA");
    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());

    // A product id of a different material is a different spool.
    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(
                     0, 3, json{{"filament_id", "QFB10"}, {"filament_type", "ABS"}}));
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", "QFB10"}, {"color_slot0", json::array({"FAFAFA"})}});
    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
}

TEST_CASE("QIDI Box controller info for another product id paints nothing",
          "[ams][qidi_box][qidi_string_ids]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(0, 0, kControllerGenericPla));
    QidiBoxTestAccess::parse_vars(backend, json{{"filament_slot0", "QFA90"}});
    REQUIRE(backend.get_slot_info(0).material == "PLA");

    // The new id lands before the controller restates the slot.
    QidiBoxTestAccess::parse_vars(backend, json{{"filament_slot0", "QFL30"}});
    CHECK(backend.get_slot_info(0).material.empty());
    CHECK(backend.get_slot_info(0).brand.empty());

    QidiBoxTestAccess::handle_status(
        backend,
        make_controller_slot_notification(
            0, 0,
            json{{"filament_id", "QFL30"}, {"filament_type", "PLA"}, {"vendor_str", "Bambu"}}));
    CHECK(backend.get_slot_info(0).material == "PLA");
    CHECK(backend.get_slot_info(0).brand == "Bambu");
}

TEST_CASE("QIDI Box a product id the controller has not described defers the swap check",
          "[ams][qidi_box][qidi_string_ids]") {
    MockPrinter mock_printer;
    helix::test::RegisteredBackend<AmsBackendQidi> harness(&mock_printer.api, nullptr);
    AmsBackendQidi& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    QidiBoxTestAccess::seed_override(backend, 0, ovr);
    QidiBoxTestAccess::parse_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 1}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|1");

    // QFA90 arrives before anything has said what it is.
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", "QFA90"}, {"color_slot0", json::array({"FAFAFA"})}});
    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());

    SECTION("the same material: the same spool") {
        QidiBoxTestAccess::handle_status(
            backend, make_controller_slot_notification(
                         0, 0, json{{"filament_id", "QFA90"}, {"filament_type", "PLA"}}));
        CHECK(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#FAFAFA");
        CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
    }
    SECTION("another material: a different spool") {
        QidiBoxTestAccess::handle_status(
            backend, make_controller_slot_notification(
                         0, 0, json{{"filament_id", "QFA90"}, {"filament_type", "PETG"}}));
        CHECK(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#FAFAFA");
        CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    }
}

TEST_CASE("QIDI Box a controller delta without both id and type pairs nothing",
          "[ams][qidi_box][qidi_string_ids]") {
    MockPrinter mock_printer;
    helix::test::RegisteredBackend<AmsBackendQidi> harness(&mock_printer.api, nullptr);
    AmsBackendQidi& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(
                     0, 3, json{{"filament_id", " QFA90 "}, {"filament_type", "PLA"}}));
    // A type-only delta names no id: it must not re-pair QFA90.
    QidiBoxTestAccess::handle_status(
        backend, make_controller_slot_notification(0, 3, json{{"filament_type", "PETG"}}));

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    QidiBoxTestAccess::seed_override(backend, 0, ovr);
    QidiBoxTestAccess::parse_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 1}});
    QidiBoxTestAccess::parse_vars(
        backend, json{{"filament_slot0", "QFA90"}, {"color_slot0", json::array({"FAFAFA"})}});
    CHECK(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#FAFAFA");
    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
}

namespace {

/// A QIDI box whose unit reports its link: the gate it runs (print-active only)
/// still asks it.
class LinkedQidi : public RecordingQidiWithApi {
  public:
    using RecordingQidiWithApi::RecordingQidiWithApi;
    [[nodiscard]] helix::AmsError link_refusal() const override {
        return offline ? helix::AmsErrorHelper::unit_offline("test unit offline")
                       : helix::AmsErrorHelper::success();
    }
    bool offline = false;
};

} // namespace

TEST_CASE_METHOD(QidiHomingGuardFixture, "QIDI filament ops refuse while the unit reports no link",
                 "[ams][qidi_box][2240]") {
    LinkedQidi qidi(api.get(), &mock_client);
    QidiBoxTestAccess::set_fw_caps(qidi, /*m603=*/true, /*clear_nozzle=*/false);
    set_print_state(helix::PrintJobState::STANDBY);

    qidi.offline = true;
    CHECK(qidi.load_filament(2).result == helix::AmsResult::NOT_CONNECTED);
    CHECK(qidi.sent.empty());

    qidi.offline = false;
    CHECK(qidi.load_filament(2).success());
    CHECK_FALSE(qidi.sent.empty());
}
