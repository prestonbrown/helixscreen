# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""What stays on the MoonrakerClientMock hub and what moves into its Impl.

The slim list is the hub's public surface: construction and lifecycle, the RPC
transport and its test seams, generic printer-state knobs, and every member a
production file calls. Every other member, every data member and every private
function lives on MoonrakerClientMock::Impl, reached through impl().
"""

CLASS = "MoonrakerClientMock"
HEADER = "include/moonraker_client_mock.h"
IMPL_HEADER = "include/mock/moonraker_client_mock_impl.h"
IMPL_INCLUDE = "mock/moonraker_client_mock_impl.h"
HUB_CPP = "src/mock/moonraker_client_mock_hub.cpp"

# Nested types the hub's own declarations name.
SLIM_TYPES = {"PrinterType", "MockPrintPhase", "KlippyState", "MockPrintMetadata"}

SLIM_FUNCS = set(
    """
    connect disconnect discover_printer send_jsonrpc gcode_script on_status_delivered
    toggle_filament_runout_simulation simulate_config_file_written
    set_simulation_speedup get_simulation_speedup sim_speed set_connect_delay_ms connect_delay_ms
    start_temperature_simulation stop_temperature_simulation set_simulation_paused arm_event_replay
    dispatch_method_callback dispatch_gcode_response
    gcode_script_history clear_gcode_script_history get_last_gcode_error last_send_method
    last_send_script last_send_silent last_send_timeout_ms current_send_intent
    fail_next defer_next fire_deferred fire_deferred_error call_count
    force_next_gcode_error force_next_gcode_error_after_send force_next_gcode_dropped_response
    force_next_gcode_console_reply
    mock_db mock_db_get mock_db_set spoolman_mock set_mock_spoolman_enabled set_mock_state
    get_mock_state set_mock_file_analysis set_mock_server_info_extra
    get_print_phase get_klippy_state set_klippy_state set_restart_outcome set_klippy_error_message
    get_printer_type set_printer_type kinematics
    set_heaters set_fans set_leds set_sensors set_filament_sensors set_additional_objects
    set_mmu_enabled
    set_extruder_target set_bed_target set_chamber_target extruder_target
    get_excluded_objects start_print_internal cancel_print_internal get_current_layer
    get_total_layers add_active_gcode_tool_observer get_active_gcode_tool toolchanger_tool
    set_object_status set_config_settings_section set_config_bed_mesh_probe_count
    get_active_bed_mesh get_bed_mesh_profiles has_bed_mesh
    set_extruder_max_temp set_extruder_min_temp set_extruder_min_extrude_temp
    set_extruder_cooling_fan set_extruder_control set_stepper_z_endstop_null
    set_gcode_command_unregistered
    set_input_shaper_configured set_accelerometer_available set_shaper_sweep_realtime
    make_accel_batch_source
    seed_update_manager_demo set_update_manager_busy set_update_manager_entries
    shaper_csv_path remove_shaper_csvs belt_csv_path remove_belt_csvs
    set_openams_spoolman
    """.split()
)

# Members whose bodies stay on the hub: base-state choreography, or a static
# with no instance to forward to.
HUB_BODY_FUNCS = {
    "dispatch_method_callback",
    "on_status_delivered",
    "set_connect_delay_ms",
    "connect_delay_ms",
    "shaper_csv_path",
    "remove_shaper_csvs",
    "belt_csv_path",
    "remove_belt_csvs",
}
# send_jsonrpc overloads (by parameter count) whose bodies stay on the hub:
# they only route to the full overload, virtually.
HUB_BODY_OVERLOADS = {("send_jsonrpc", 1), ("send_jsonrpc", 2), ("send_jsonrpc", 3)}

# A virtual override with a stateful body: the body moves to Impl under this
# name, the hub's override forwards to it, and an Impl shim under the virtual's
# own name dispatches through the hub so a test subclass's override still sees
# the mock's internal calls.
BODY_SUFFIX = "_body"

# Base-class members the moved bodies call unqualified. Impl declares these
# shims under the same names so the bodies compile unchanged; each one goes
# through hub_, which is how a virtual keeps dispatching to a test subclass.
BASE_SHIMS = """
    void dispatch_status_update(const json& status, bool from_cached_snapshot = false,
                                bool whole_objects = false) {
        hub_.dispatch_status_update(status, from_cached_snapshot, whole_objects);
    }
    [[nodiscard]] helix::PrinterDiscovery hardware() const {
        return hub_.hardware();
    }
    void parse_objects(const json& objects) {
        hub_.parse_objects(objects);
    }
    void set_bed_mesh_callback(helix::SharedCallback<void(const json&)> callback) {
        hub_.set_bed_mesh_callback(std::move(callback));
    }
    void set_connection_state(helix::ConnectionState new_state) {
        hub_.set_connection_state(new_state);
    }
    void dispatch_method_callback(const std::string& method, const json& msg) {
        hub_.dispatch_method_callback(method, msg);
    }
    void set_last_url(const std::string& url) {
        hub_.set_last_url(url);
    }
"""

# Base-class data members the moved bodies name. Impl holds a reference to each
# under the same name, bound to the hub's in the Impl constructor.
BASE_REFS = ["discovery_", "callbacks_mutex_", "notify_callbacks_", "method_callbacks_"]

# Exact edits the moved bodies need, as (file, regex, replacement). Each pattern
# stops matching once applied, so a rerun is a no-op.
SPECIAL_EDITS = [
    # A registered handler takes the hub: it may call a virtual on it.
    ("src/mock/moonraker_client_mock.cpp", r"\bit->second\(this,", "it->second(&hub_,"),
    # The replay timer's user data is the Impl that armed it (start_replay_timer passes
    # `this`), so the callback casts back to Impl, not to the hub. The rename of
    # `self->` above does not know this `self` came from a void*.
    ("src/mock/moonraker_client_mock.cpp",
     r"static_cast<(?:MoonrakerClientMock|Impl)\*>\(lv_timer_get_user_data\(t\)\);(\s*)self->impl\(\)\.pump_replay\(\);",
     r"static_cast<Impl*>(lv_timer_get_user_data(t));\1self->pump_replay();"),
    # shutdown() and ~Impl cancel the replay timer through one helper.
    ("src/mock/moonraker_client_mock.cpp",
     r"if \(replay_timer_ != nullptr\) \{\s*lv_timer_delete\(replay_timer_\);\s*replay_timer_ = nullptr;\s*\}",
     "cancel_replay_timer();"),
    # The console-step player's timer state points back at the Impl that owns the timers.
    ("src/mock/moonraker_client_mock.cpp", r"(struct PlaybackState \{\s*)MoonrakerClientMock\* mock;",
     r"\1Impl* mock;"),
    # Non-virtual calls into the hub's base, kept non-virtual.
    ("src/mock/moonraker_client_mock.cpp", r"(?<![.\w])MoonrakerClientMock::dispatch_status_update\(",
     "hub_.MoonrakerClientMock::dispatch_status_update("),
    ("src/mock/moonraker_client_mock_discovery.cpp", r"(?<![.\w])MoonrakerClient::discover_printer\(",
     "hub_.MoonrakerClient::discover_printer("),
    # Member-function pointers to moved members.
    ("src/mock/moonraker_client_mock_gcode.cpp", r"\(MoonrakerClientMock::\*", "(MoonrakerClientMock::Impl::*"),
    ("include/mock/moonraker_client_mock_impl.h", r"\(MoonrakerClientMock::\*", "(MoonrakerClientMock::Impl::*"),
    # A test names the class through an alias to call an Impl static.
    ("tests/unit/test_moonraker_mock_behavior.cpp",
     r"using Mock = MoonrakerClientMock;(\s*CHECK\(std::string\(Mock::print_start_display_message)",
     r"using Mock = MoonrakerClientMock::Impl;\1"),
]

# Calls the stage-3 caller rewrite must leave alone: (file, member name) where
# the receiver is some other class with a member of the same name.
CALLER_SKIPS: set = set()

# Stage 4: the hub header's includes, cut to what its own declarations name.
# Impl's header keeps the full set, so src/mock and the internal tests see no change.
SLIM_INCLUDES = """#include "helix_shared_callback.h"
#include "json_fwd.h"
#include "mock_printer_type.h"
#include "moonraker_client.h"
#include "moonraker_types.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>
"""

SLIM_FORWARDS = """
// Named by the hub's declarations only; their headers come with the Impl header.
class MockSpoolmanServer; // NAMESPACE_OK: the global spoolman mock's own declaration
namespace helix::calibration {
class IAccelBatchSource;
struct SweepPlan;
} // namespace helix::calibration
"""

# Stage 4: a file that names something the hub header no longer carries
# includes it itself. (header, pattern the file's code matches)
INCLUDE_ADDS = [
    ("moonraker_client_mock_spoolman.h", r"\bspoolman_mock\(\)|\bMockSpoolmanServer\b"),
    ("mock_persona.h",
     r"\b(?:helix::mock::)?(?:descriptor|inherits_default|persona_ids|effective_mock_ams|"
     r"toolchanger_start_tool|mock_real_lane_count|medusa_variant|is_hardware_persona|"
     r"mock_backend_knob_set)\(|\b(?:PersonaDescriptor|PersonaHardware|PersonaEntry|"
     r"HappyHareMockUnit|MedusaVariant|DefaultObjects|AxisMax)\b|\bdefault_object::"),
]
