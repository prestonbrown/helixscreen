// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "helix_shared_callback.h"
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

// Named by the hub's declarations only; their headers come with the Impl header.
class MockSpoolmanServer; // NAMESPACE_OK: the global spoolman mock's own declaration
namespace helix::calibration {
class IAccelBatchSource;
struct SweepPlan;
} // namespace helix::calibration

// Forward declaration for shared state
class MockPrinterState;

// Forward declaration for MoonrakerClientMock (needed for internal handler registry)
class MoonrakerClientMock;

// Forward declaration for the test-access friend (tests/test_helpers/)
namespace helix {
class MoonrakerClientMockTestAccess;
} // namespace helix

// sim_speed() returns this by value, which a declaration may do with an
// incomplete type. Forward-declaring rather than including keeps
// simulated_clock.h off the ~140 translation units that pull this header in
// for the mock and never touch the speed scale; sim_speed()'s definition and
// its callers include it themselves.
namespace helix::sim {
class SimSpeed;
} // namespace helix::sim

// Forward declaration for internal handler registry
namespace mock_internal {
using MethodHandler =
    std::function<bool(MoonrakerClientMock*, const json&, helix::SharedCallback<void(const json&)>,
                       helix::SharedCallback<void(const MoonrakerError&)>)>;
} // namespace mock_internal

/**
 * @brief Mock Moonraker client for testing without real printer connection
 *
 * Simulates printer hardware discovery with configurable test data.
 * Useful for UI development and testing without physical hardware.
 *
 * Inherits from MoonrakerClient to provide drop-in replacement compatibility.
 */
class MoonrakerClientMock : public helix::MoonrakerClient {
  public:
    /// Everything behind the hub's slim surface: state, handlers, simulation.
    /// Defined in mock/moonraker_client_mock_impl.h; only src/mock and the tests
    /// that drive mock internals include it.
    class Impl;
    Impl& impl() {
        return *impl_;
    }
    const Impl& impl() const {
        return *impl_;
    }
    using PrinterType = helix::mock::PrinterType;

    /**
     * @brief Print simulation phase state machine
     *
     * Tracks the current phase of a simulated print job, including
     * thermal preheating and cooldown after completion.
     */
    enum class MockPrintPhase {
        IDLE,      ///< No print, room temperature
        PREHEAT,   ///< Heating to target temps before print starts
        PRINTING,  ///< Active printing, progress advancing
        PAUSED,    ///< Print paused, temps maintained
        COMPLETE,  ///< Print finished, cooling down
        CANCELLED, ///< Print cancelled, cooling down
        ERROR      ///< Emergency stop or failure
    };

    /**
     * @brief Klipper service state (matches Moonraker webhooks.state)
     *
     * Tracks the state of the Klipper firmware service, used during
     * RESTART/FIRMWARE_RESTART simulation.
     */
    enum class KlippyState {
        READY,    ///< Normal operation, printer ready
        STARTUP,  ///< Restarting (during RESTART/FIRMWARE_RESTART)
        SHUTDOWN, ///< Emergency shutdown (M112)
        ERROR     ///< Klipper error state
    };

    /**
     * @brief Metadata extracted from G-code for print simulation
     *
     * Stores print parameters extracted from G-code file metadata
     * to drive realistic simulation timing and thermal behavior.
     */
    struct MockPrintMetadata {
        double estimated_time_seconds = 300.0;  ///< Default 5 min if not in file
        uint32_t layer_count = 100;             ///< Default 100 layers
        double target_bed_temp = 60.0;          ///< First layer bed temp
        double target_nozzle_temp = 210.0;      ///< First layer nozzle temp
        double filament_mm = 0.0;               ///< Total filament length
        std::vector<double> filament_weights_g; ///< Per-tool grams (empty when slicer didn't emit)

        void reset() {
            estimated_time_seconds = 300.0;
            layer_count = 100;
            target_bed_temp = 60.0;
            target_nozzle_temp = 210.0;
            filament_mm = 0.0;
            filament_weights_g.clear();
        }
    };

    /**
     * @brief Construct mock client with default real-time simulation speed
     * @param type Printer type to simulate
     */
    MoonrakerClientMock(PrinterType type = PrinterType::VORON_24);

    /**
     * @brief Construct mock client with custom simulation speedup
     * @param type Printer type to simulate
     * @param speedup_factor Simulation speed multiplier (e.g., 10.0 = 10x faster)
     */
    MoonrakerClientMock(PrinterType type, double speedup_factor);

    ~MoonrakerClientMock();

    // Prevent copying (has thread state)
    MoonrakerClientMock(const MoonrakerClientMock&) = delete;
    MoonrakerClientMock& operator=(const MoonrakerClientMock&) = delete;

    /**
     * @brief Set simulation speedup factor at runtime
     *
     * Affects both thermal simulation and print progress rates.
     * A factor of 10.0 means a 30-minute print completes in 3 minutes wall-clock.
     *
     * @param factor Speed multiplier (clamped to the one range every
     *               simulated-time consumer shares, helix::sim::clamp_speed())
     */
    void set_simulation_speedup(double factor);

    /**
     * @brief Set the pause connect() takes before reporting CONNECTED
     *
     * Process-wide, in simulated milliseconds (scaled by sim_speed()). The
     * --test app keeps the default; the unit-test binary sets 0, because
     * connect() blocks its caller for the whole pause and no test waits on it.
     */
    static void set_connect_delay_ms(int ms);
    static int connect_delay_ms();

    /**
     * @brief Get current simulation speedup factor
     * @return Current speedup multiplier (1.0 = real-time)
     */
    double get_simulation_speedup() const;

    /**
     * @brief This instance's speedup as the shared simulated-time scale.
     *
     * Per-instance rather than helix::sim::SimSpeed::global(): two mocks in one
     * test process each carry their own factor, and set_simulation_speedup()
     * changes one of them mid-run.
     */
    [[nodiscard]] helix::sim::SimSpeed sim_speed() const;

    /**
     * @brief Arm a capture replay through the real dispatch paths
     *
     * Parses a replay script (see tests/fixtures/k1c_flowrate_replay.json for
     * the format and the extractor that produced it) and, once connect()
     * completes its initial state, walks its timed events through
     * dispatch_method_callback("notify_gcode_response") and
     * dispatch_status_update() — the same entry points the live WebSocket
     * uses. Bed-mesh payloads traverse parse_incoming_bed_mesh and the real
     * MoonrakerAPI callback chain, so manager wiring and observers are
     * exercised exactly as on a printer. Event times are divided by the
     * simulation speedup.
     *
     * @param json_path Path to the replay script; parsed immediately so a
     *                  malformed script fails fast. Returns false and logs
     *                  if it cannot be read or parsed.
     */
    bool arm_event_replay(const std::string& json_path);

    MockPrintPhase get_print_phase() const;

    KlippyState get_klippy_state() const;

    /**
     * @brief Set Klipper service state (for testing)
     * @param state New state to set
     */
    void set_klippy_state(KlippyState state);

    /// The state a FIRMWARE_RESTART or RESTART ends in: READY, or ERROR for a
    /// restart whose config Klipper refuses (with set_klippy_error_message()).
    void set_restart_outcome(KlippyState state);

    /// The state_message printer.info reports while Klippy is in ERROR. Empty
    /// keeps the generic text. Set before connecting: not synchronised.
    void set_klippy_error_message(std::string message);

    /**
     * @brief Get current layer number in simulated print
     * @return Current layer (0-based), or 0 if not printing
     */
    int get_current_layer() const;

    /**
     * @brief Get total layer count for current print
     * @return Total layers from G-code metadata, or 0 if not printing
     */
    int get_total_layers() const;

    /**
     * @brief Get set of excluded object names
     *
     * Returns the names of objects that have been excluded via
     * EXCLUDE_OBJECT G-code commands during the current print.
     *
     * If a shared MockPrinterState is set, returns from shared state.
     * Otherwise falls back to local excluded_objects_ member.
     *
     * @return Set of excluded object names (thread-safe copy)
     */
    std::set<std::string> get_excluded_objects() const;

    /**
     * @brief Set shared mock state for coordination with MoonrakerAPIMock
     *
     * When set, excluded objects and other state changes are propagated
     * to the shared state, allowing MoonrakerAPIMock to return consistent
     * values when queried.
     *
     * @param state Shared state pointer (can be nullptr to disable)
     */
    void set_mock_state(std::shared_ptr<MockPrinterState> state);

    /**
     * @brief Get shared mock state (may be nullptr)
     *
     * @return Shared state pointer, or nullptr if not set
     */
    std::shared_ptr<MockPrinterState> get_mock_state() const;

    /**
     * @brief Simulate WebSocket connection (no real network I/O)
     *
     * Overrides base class to simulate successful connection without
     * actual WebSocket establishment. Blocks for connect_delay_ms() (shortened
     * by --sim-speed), then
     * invokes on_connected; with --disconnected it reports DISCONNECTED and
     * invokes nothing.
     *
     * @param url WebSocket URL (recorded as the real connect() records it)
     * @param on_connected Callback invoked after the connect delay
     * @param on_disconnected Unused in the mock
     * @return Always returns 0 (success)
     */
    int connect(const char* url, helix::SharedCallback<void()> on_connected,
                helix::SharedCallback<void()> on_disconnected) override;

    void set_connection_callbacks(helix::SharedCallback<void()> on_connected,
                                  helix::SharedCallback<void()> on_disconnected) override;

    /**
     * @brief Run the real discovery sequence under discovery_mutex_
     *
     * Every RPC the sequence sends is answered synchronously by the method
     * registry, so the whole sequence completes inside this call, rewriting
     * discovery_'s name lists that the simulation thread reads under the lock.
     * The callbacks run after the lock is released.
     */
    void discover_printer(
        helix::SharedCallback<void()> on_complete,
        helix::SharedCallback<void(const std::string& reason)> on_error = nullptr) override;

    /**
     * @brief Simulate WebSocket disconnection (no real network I/O)
     *
     * Overrides base class to simulate disconnection without actual WebSocket teardown.
     */
    void disconnect() override;

    /**
     * @brief Simulate JSON-RPC request without parameters
     *
     * Overrides base class to log and return success without network I/O.
     *
     * @param method RPC method name
     * @return Always returns 0 (success)
     */
    int send_jsonrpc(const std::string& method) override;

    /**
     * @brief Simulate JSON-RPC request with parameters
     *
     * Overrides base class to log and return success without network I/O.
     *
     * @param method RPC method name
     * @param params JSON parameters object (ignored in mock)
     * @return Always returns 0 (success)
     */
    int send_jsonrpc(const std::string& method, const json& params) override;

    /**
     * @brief Simulate JSON-RPC request with callback
     *
     * Forwards to the success/error overload with a no-op error callback.
     *
     * @param method RPC method name
     * @param params JSON parameters object, passed to the method handler
     * @param cb Success callback, invoked by the method handler
     * @return A mock request ID, or kInvalidRequestId while the simulated link is down
     */
    helix::RequestId send_jsonrpc(const std::string& method, const json& params,
                                  helix::SharedCallback<void(const json&)> cb) override;

    /**
     * @brief Simulate JSON-RPC request with success/error callbacks
     *
     * Dispatches to the method handler registry, which answers the callbacks
     * inline. While the simulated link is down (after disconnect()) the error
     * callback gets CONNECTION_LOST; fail_next()/defer_next() intercept first;
     * a method with no handler invokes neither callback.
     *
     * @param method RPC method name
     * @param params JSON parameters object, passed to the method handler
     * @param success_cb Success callback, invoked by the method handler
     * @param error_cb Error callback, invoked by the handler or on an injected failure
     * @param timeout_ms Timeout (recorded for last_send_timeout_ms(), otherwise unused)
     * @param silent Silent mode (recorded for last_send_silent() and folded into the
     *        inferred intent)
     * @param intent Explicit error-reporting intent (include/rpc_error_policy.h).
     *        Omitted, it is inferred from @p silent and the presence of
     *        @p error_cb, exactly as MoonrakerRequestTracker::send() does.
     * @return Always returns 0 (success)
     */
    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override;

    /**
     * @brief Simulate G-code script command
     *
     * Overrides base class to run the script without network I/O. Returns
     * errors for out-of-range moves, as real Klipper does.
     *
     * @param gcode G-code string
     * @return 0 on success, non-zero on error (call get_last_gcode_error() for message)
     */
    int gcode_script(const std::string& gcode) override;

    /**
     * @brief Get the last G-code error message
     *
     * After gcode_script() returns non-zero, call this to get the error message.
     * Used by the RPC handler to return proper error responses.
     *
     * @return Error message, or empty string if no error
     */
    [[nodiscard]] std::string get_last_gcode_error() const;

    void set_printer_type(PrinterType type);

    /**
     * @brief Get the simulated printer type.
     *
     * Used by mock RPC handlers (e.g. printer.info) to report a printer-type
     * specific identity so PrinterDetector's fingerprint heuristics resolve the
     * mock to the matching printer_database.json entry.
     */
    PrinterType get_printer_type() const;

    /**
     * @brief Kinematics the mock reports, in configfile and toolhead status
     * alike, so every consumer that asks sees the same machine.
     *
     * HELIX_MOCK_KINEMATICS overrides the printer type's default, so a test can
     * flip the persona without a new printer type. It is read once, at
     * construction: the simulation thread reports kinematics every tick, and a
     * getenv() there races a test's setenv() on the main thread.
     */
    std::string kinematics() const;

    /**
     * @brief Start temperature simulation loop
     *
     * Begins a background thread that simulates temperature changes
     * and pushes updates via notify_status_update callback.
     * Called automatically on connect().
     */
    void start_temperature_simulation();

    /**
     * @brief Stop temperature simulation loop
     *
     * Stops the background simulation thread.
     * Called automatically on disconnect() and destructor.
     *
     * @param during_destruction If true, skip logging (spdlog may be destroyed)
     */
    void stop_temperature_simulation(bool during_destruction = false);

    /**
     * @brief Set simulated extruder target temperature
     *
     * Starts heating/cooling simulation toward target.
     *
     * @param target Target temperature in Celsius
     */
    void set_extruder_target(double target);

    /**
     * @brief Set simulated bed target temperature
     *
     * Starts heating/cooling simulation toward target.
     *
     * @param target Target temperature in Celsius
     */
    void set_bed_target(double target);

    /**
     * @brief Set simulated chamber target temperature
     *
     * Starts heating/cooling simulation toward target.
     *
     * @param target Target temperature in Celsius
     */
    void set_chamber_target(double target);

    // ========== Test Helpers ==========

    /**
     * @brief Dispatch a method callback to registered handlers
     *
     * FOR TESTING ONLY. Invokes all registered callbacks for the given method
     * with the provided message. Used by unit tests to simulate WebSocket
     * notifications without actual network I/O.
     *
     * @param method Method name (e.g., "notify_gcode_response")
     * @param msg JSON message to pass to callbacks
     */
    void dispatch_method_callback(const std::string& method, const json& msg);

  protected:
    /**
     * @brief Hand each delivered status to method-callback registrants too
     *
     * The live WebSocket path delivers notify_status_update to method-callback
     * registrants too (plugin subscriptions among them), so the mock's
     * synthetic status updates must reach those listeners as well.
     */
    void on_status_delivered(const json& notification) override;

  public:
    /**
     * @brief Set heaters list for testing
     * @param heaters List of heater names (e.g., "extruder", "heater_bed")
     */
    void set_heaters(std::vector<std::string> heaters);

    /**
     * @brief Set fans list for testing
     * @param fans List of fan names (e.g., "fan", "heater_fan hotend_fan")
     */
    void set_fans(std::vector<std::string> fans);

    /**
     * @brief Set LEDs list for testing
     * @param leds List of LED names (e.g., "neopixel chamber_light")
     */
    void set_leds(std::vector<std::string> leds);

    /**
     * @brief Set sensors list for testing
     * @param sensors List of sensor names (e.g., "temperature_sensor chamber")
     */
    void set_sensors(std::vector<std::string> sensors);

    /**
     * @brief Set filament sensors list for testing
     * @param sensors List of filament sensor names (e.g., "filament_switch_sensor fsensor")
     */
    void set_filament_sensors(std::vector<std::string> sensors);

    /**
     * @brief Set additional printer objects for testing (e.g., "mmu", "AFC", "toolchanger")
     *
     * These objects are included when populate_capabilities() is called, allowing
     * tests to configure capability flags like has_mmu() and has_tool_changer().
     *
     * @param objects List of additional Klipper object names to include
     */
    void set_additional_objects(std::vector<std::string> objects);

    /**
     * @brief Set MMU availability for testing
     *
     * Controls whether the mock includes "mmu" in its printer objects,
     * which affects has_mmu() capability detection.
     *
     * @param enabled True to include MMU (default: true)
     */
    void set_mmu_enabled(bool enabled);

    /**
     * @brief Set accelerometer availability for testing
     *
     * When false, MEASURE_AXES_NOISE will dispatch an error response
     * simulating missing accelerometer configuration.
     *
     * @param available True if accelerometer should be available (default: true)
     */
    void set_accelerometer_available(bool available);

    /**
     * @brief Set input shaper configuration state for testing
     *
     * When false, get_input_shaper_config will return unconfigured state
     * (empty shaper types and zero frequencies).
     *
     * @param configured True if input shaper is configured (default: true)
     */
    void set_input_shaper_configured(bool configured);

    /**
     * @brief Path the mock writes SHAPER_CALIBRATE data to, for @p axis_lower
     *
     * Per-process, because `make test-run` shards the suite across as many
     * helix-tests PROCESSES as the box has jobs, and three test files touch this
     * file: the panel integration and calibrator fixtures both std::remove() it
     * between cases, and the API test asserts on it. On a fixed path those land
     * in different shards and delete each other's fixture mid-run - the writer
     * then parses an absent CSV, freq_response comes back empty, and the verdict
     * row silently never populates. Embedding the PID makes concurrent shards
     * disjoint. Tests MUST use this rather than rebuilding the literal.
     */
    static std::string shaper_csv_path(char axis_lower);

    /**
     * @brief Delete both axes' CSVs for THIS process
     *
     * Fixtures call it on the way in (so a previous case in this process cannot
     * leak a stale file into the next) and on the way out (so a shard does not
     * strand its files in /tmp, since each process writes its own path).
     */
    static void remove_shaper_csvs();

    /// SHAPER_CALIBRATE plays whole-Hz sweep lines at the cadence
    /// TEST_RESONANCES uses (hz_per_sec and the sim speed) instead of the
    /// compact 20-line transcript, so the live preview has a sweep to follow.
    /// MoonrakerManager turns it on for the app; unit tests keep the compact one.
    void set_shaper_sweep_realtime(bool realtime);

    /// The live preview's stream for a sweep of this mock: MockAccelBatchSource
    /// over active_sweep_response() at this mock's sim speed.
    [[nodiscard]] std::unique_ptr<helix::calibration::IAccelBatchSource>
    make_accel_batch_source(const helix::calibration::SweepPlan& plan) const;

    /**
     * @brief Path the next TEST_RESONANCES for @p name writes
     *
     * PID-scoped for the same reason as shaper_csv_path(): sharded test
     * processes must not delete each other's fixtures. Callers only ever use
     * the path from the console line, so it must match exactly.
     */
    [[nodiscard]] static std::string belt_csv_path(const std::string& axis_name,
                                                   const std::string& name);

    /// Delete every belt CSV this process wrote, without scanning /tmp.
    static void remove_belt_csvs();

    /** @} */

    /**
     * @brief Leave a command out of printer.gcode.help, as a firmware that never
     * registered it does
     *
     * The mock lists a fixed set of stock Klipper commands, including
     * Z_OFFSET_APPLY_PROBE.
     */
    void set_gcode_command_unregistered(const std::string& command);

    /**
     * @brief Report stepper_z position_endstop as JSON null, or as a number
     *
     * A printer whose Z homes on its probe (`endstop_pin: probe:z_virtual_endstop`)
     * reports no numeric position_endstop; one with a Z switch reports the number,
     * probe or not (a stock Voron 2.4). Unset, the mock follows its probe: null
     * with one, a number without.
     *
     * @param null_endstop True to emit null, false to emit a number
     */
    void set_stepper_z_endstop_null(bool null_endstop);

    /// Fan a Kalico-mode [extruder] names as `cooling_fan`; "" leaves the key out.
    void set_extruder_cooling_fan(std::string fan);

    /// The `control` a Kalico-mode [extruder] reports: "mpc" unless set here or
    /// by HELIX_MOCK_KALICO_CONTROL, so a Kalico printer still on PID can be mocked.
    void set_extruder_control(std::string control);

    /**
     * @brief Override the extruder max_temp reported in configfile.settings
     *
     * The default 300.0 sits below SafetyLimits::max_temperature_celsius (400.0),
     * so parsing it produces no observable change — which makes it useless as a
     * signal for "did the temperature-limit loop actually run?". Tests that need
     * that signal raise this above 400.0.
     *
     * @param max_temp Extruder max_temp in celsius (default: 300.0)
     */
    void set_extruder_max_temp(double max_temp);

    /**
     * @brief Override the extruder min_temp reported in configfile.settings
     *
     * Klipper accepts a negative min_temp - it is a sensor sanity floor, and a
     * toolchanger with no tool fitted needs one so the open thermistor read is
     * tolerated. Tests set it negative to exercise the adoption clamp (#1353).
     *
     * @param min_temp Extruder min_temp in celsius (default: 0.0)
     */
    void set_extruder_min_temp(double min_temp);

    /**
     * @brief Override the extruder min_extrude_temp reported in configfile.settings
     *
     * @param min_extrude_temp Extruder min_extrude_temp in celsius (default: 170.0)
     */
    void set_extruder_min_extrude_temp(double min_extrude_temp);

    /**
     * @brief Report an extra section in configfile.settings, replacing any the mock
     *        already builds under that name
     *
     * @param name     Section header, e.g. "extruder1"
     * @param settings Its parsed settings
     */
    void set_config_settings_section(const std::string& name, const json& settings);

    /**
     * @brief Report a status object from printer.objects.query, replacing any
     *        the mock already builds under that name
     *
     * @param name   Klipper object name, e.g. "machine_state_manager"
     * @param status Its status fields; served only when a query asks for the object
     */
    void set_object_status(const std::string& name, const json& status);

    /// Test seam: extra top-level members server.info's result carries, the way
    /// a firmware fork's Moonraker adds its own (Z-Mod's `zmod.features`).
    void set_mock_server_info_extra(nlohmann::json extra);

    /// Test seam: drive the Spoolman component in and out of server.info so the
    /// REAL discovery sequence's spoolman branch can be exercised both ways.
    void set_mock_spoolman_enabled(bool enabled);

    /// The Spoolman server behind server.spoolman.*, for tests to seed and inspect
    MockSpoolmanServer& spoolman_mock();

    // ========== Internal API (for use by method handler modules) ==========

    /**
     * @brief Start a print job (internal implementation)
     *
     * Extracts metadata from the G-code file and begins preheat phase.
     * Called by both SDCARD_PRINT_FILE G-code and printer.print.start JSON-RPC.
     *
     * @param filename G-code filename (relative path)
     * @return true if print started successfully, false on error
     */
    bool start_print_internal(const std::string& filename);

    /**
     * @brief Cancel current print (internal implementation)
     *
     * Called by both CANCEL_PRINT G-code and printer.print.cancel JSON-RPC.
     *
     * @return true if print was cancelled, false if no active print
     */
    bool cancel_print_internal();

    /**
     * @brief Override base class simulation method
     *
     * Delegates to toggle_filament_runout() to avoid layer violation
     * where Application would need to cast to MoonrakerClientMock.
     */
    void toggle_filament_runout_simulation() override;

    /// Set the simulated host's boot @p seconds_ago, as machine.proc_stats
    /// reports it: a long uptime is a host that did not reboot.
    void simulate_host_booted(double seconds_ago);

    /// Holds @p content for the next restart, which reads the [extruder]
    /// control and cooling_fan it names (apply_written_config()).
    void simulate_config_file_written(const std::string& path, const std::string& content) override;

    /**
     * @brief Park or resume the simulation loop
     *
     * While parked the loop dispatches no status notifications and the tick
     * counter stands still, so simulated time does not advance either.
     *
     * Every push carries a full snapshot, and PrinterState applies any field
     * that differs from the subject's own value, so a push landing between a
     * test's `set` and its read undoes the write. Parking the loop is what
     * makes a value written by hand hold still long enough to measure.
     *
     * @param paused true to park the loop, false to resume it
     */
    void set_simulation_paused(bool paused);

    // ========== Bed Mesh Accessors (Mock-specific) ==========
    // MoonrakerClient keeps no bed mesh (MoonrakerAPI does); the mock keeps
    // its own, and these accessors expose it for test validation.

    [[nodiscard]] const BedMeshProfile& get_active_bed_mesh() const;

    [[nodiscard]] const std::vector<std::string>& get_bed_mesh_profiles() const;

    /**
     * @brief Check if bed mesh data is available
     * @return true if a valid bed mesh profile has been loaded
     */
    [[nodiscard]] bool has_bed_mesh() const;

    /**
     * @brief Serve configfile.settings.bed_mesh.probe_count from objects.query
     *
     * Mirrors what a printer with a configured [bed_mesh] section answers —
     * the print-start collector's entry-time query reads it to size the mesh
     * point denominator. Unset by default, and then objects.query reports no
     * bed_mesh probe_count.
     */
    void set_config_bed_mesh_probe_count(int first, int second);

    // ========================================================================
    // Test Helpers - Public dispatch for test injection
    // ========================================================================

    /**
     * @brief Dispatch a gcode response line to all registered callbacks
     *
     * Public for test code to inject arbitrary gcode response lines,
     * simulating Klipper output for collector-based APIs.
     *
     * @param line G-code response line to dispatch
     */
    void dispatch_gcode_response(const std::string& line);

    /// Test inspection: the most recent timeout_ms passed to the 5-arg send_jsonrpc().
    /// 0 means either "not yet called" or "caller relied on default".
    uint32_t last_send_timeout_ms() const;

    /// Test inspection: the most recent silent flag passed to the 5-arg send_jsonrpc().
    bool last_send_silent() const;

    /// Error-reporting intent of the send currently being dispatched into the
    /// method-handler registry. Those handlers run inline inside send_jsonrpc()
    /// and never reach MoonrakerRequestTracker, so they read this to make the
    /// same helix::rpc_error_policy::decide() call the tracker makes on real
    /// hardware — otherwise mock and hardware drift on who reports an error.
    /// Inside a handler it is that thread's own send, whatever another thread
    /// sends meanwhile; elsewhere it is the last dispatched value, so tests can
    /// read it after the call to assert what intent a caller declared.
    helix::rpc_error_policy::CallerIntent current_send_intent() const;

    /// Test inspection: the most recent RPC method name passed to the 5-arg send_jsonrpc().
    std::string last_send_method() const;

    /// Test inspection: the `script` param of the most recent printer.gcode.script RPC
    /// passed to the 5-arg send_jsonrpc(). Empty until the first such call. Used by
    /// tests that verify the exact G-code a caller routes through the send chokepoint.
    std::string last_send_script() const;

    /// Test helper: the next send of @p method answers @p err through its error
    /// callback without reaching the handler, so nothing the handler would
    /// change has changed. One-shot. Works for any method in the registry.
    void fail_next(const std::string& method,
                   MoonrakerError err = MoonrakerError::unknown("mock: injected failure"));

    /// Test helper: the next send of @p method is held unanswered until
    /// fire_deferred() runs it through its handler or fire_deferred_error()
    /// fails it. Until then the handler has not run. One-shot per call: calling
    /// it twice holds the next two sends, and each fire answers the oldest one
    /// still held. Firing with nothing held is a no-op.
    void defer_next(const std::string& method);
    void fire_deferred(const std::string& method);
    void fire_deferred_error(const std::string& method, const MoonrakerError& err);

    /// Test inspection: sends of @p method so far, failed and deferred included.
    [[nodiscard]] int call_count(const std::string& method) const;

    /// Test helper: whether the openams `[openams_spoolman]` Moonraker
    /// component is loaded. Absent, its methods answer "Method not found".
    void set_openams_spoolman(bool present);

    /// What machine.update.status reports as `busy` (an update_manager job running).
    void set_update_manager_busy(bool busy);
    /// The update_manager entries machine.update.status reports in `version_info`, each
    /// with only the `channel:` Moonraker loaded for it. Empty by default; replaces
    /// every entry.
    void set_update_manager_entries(const std::map<std::string, std::string>& name_to_channel);
    /// What a --test run lists: Klipper, Mainsail and the OS packages with updates,
    /// Moonraker and Fluidd current.
    void seed_update_manager_demo();

    /// Test helper: what server.helix.analysis answers for @p filename (its
    /// `result`); a null @p result forgets it, and such a file answers pending.
    void set_mock_file_analysis(const std::string& filename, const json& result);

    /// The mock plugin's companion_status relay, as helix_companion.py keeps it:
    /// the last status posted, in memory, with when it arrived and was last
    /// broadcast. @p clock gives seconds on a clock that does not run backward;
    /// a test replaces it.
    struct CompanionRelay {
        json status;
        double received_s = 0;
        double broadcast_s = 0;
        bool broadcast_any = false;
        std::function<double()> clock;
    };
    CompanionRelay& companion_relay() {
        return companion_relay_;
    }

    /// Test helper: the Moonraker database the server.database.* handlers serve.
    /// Keys are dotted the way Moonraker's are ("a.b" is member b of record a).
    void mock_db_set(const std::string& ns, const std::string& key, const json& value);
    /// The value at a dotted key, or null when absent.
    [[nodiscard]] json mock_db_get(const std::string& ns, const std::string& key);
    /// Every namespace, for the handlers.
    json& mock_db();

    /// Test helper: force the next matching printer.gcode.script RPC to invoke its
    /// error callback (instead of success) with the given error type/message. This
    /// simulates an RPC-layer timeout while Klipper still processes the gcode — the
    /// command's normal side effects still run; only the RPC response is replaced.
    /// One-shot: cleared once it fires. When @p script_substr is non-empty, only a
    /// gcode.script whose script contains that substring triggers the forced error.
    void force_next_gcode_error(MoonrakerErrorType type, const std::string& message,
                                const std::string& script_substr = "");

    /// Like force_next_gcode_error(), but the error arrives on a later main-thread
    /// tick, once the send has returned: a socket that drops with the request in
    /// flight, which a caller must tell apart from a refusal before the send.
    void force_next_gcode_error_after_send(MoonrakerErrorType type, const std::string& message,
                                           const std::string& script_substr = "");

    /// Test helper: force the next matching printer.gcode.script RPC to invoke NEITHER
    /// callback — the request is sent, Klipper still runs the gcode, but the RPC
    /// response never arrives. This is the real-world wedge #1129 reported: a Klippy
    /// restart (or any dropped response) leaves a caller's in-flight counter pinned
    /// because neither on_success nor on_error ever fires. One-shot: cleared once it
    /// fires. When @p script_substr is non-empty, only a gcode.script whose script
    /// contains that substring has its response dropped.
    void force_next_gcode_dropped_response(const std::string& script_substr = "");

    /// Test helper: when the next printer.gcode.script containing @p script_substr
    /// runs, emit @p line as a gcode response before its RPC answers, the way
    /// Klipper declines a command on the console and still answers `ok`. One-shot.
    void force_next_gcode_console_reply(const std::string& script_substr, const std::string& line);

    /// Test inspection: every gcode script string passed through the
    /// printer.gcode.script handler, in order. Lets tests assert multi-step
    /// gcode sequences (e.g. the #991 split config-reassert + heat/feed chain).
    const std::vector<std::string>& gcode_script_history() const;

    /// Test helper: clear the recorded gcode-script history.
    void clear_gcode_script_history();
    /**
     * @brief Register a callback fired when the simulated print's active gcode
     * tool changes. Used by AmsBackendMock to follow tool state.
     *
     * Args: (tool_index, slicer_color_rgb). slicer_color_rgb is 0 when no
     * per-tool color metadata was emitted by the slicer. Callback may fire
     * from any thread; receiver is responsible for marshalling.
     */
    void add_active_gcode_tool_observer(std::function<void(int, uint32_t)> cb);

    /**
     * @brief Current active gcode tool index (-1 if none / no per-tool data).
     */
    [[nodiscard]] int get_active_gcode_tool() const;

    /// klipper-toolchanger's tool_number as the mock last set it (-1 = none mounted);
    /// T0 at start unless HELIX_MOCK_TOOLCHANGER_TOOL names another.
    [[nodiscard]] int toolchanger_tool() const;
    /// The simulated extruder target (0 = off).
    [[nodiscard]] double extruder_target() const;

  private:
    friend class helix::MoonrakerClientMockTestAccess;
    std::unique_ptr<Impl> impl_;
    CompanionRelay companion_relay_;
};

// ============================================================================
// Test Utility Functions
// ============================================================================

/**
 * @brief Simulate USB symlink presence for testing
 *
 * When active, list_files("gcodes", "usb") returns mock files instead of empty.
 * Used to test USB symlink detection in PrintSelectPanel.
 *
 * @param active True to simulate symlink exists, false for no symlink
 */
void mock_set_usb_symlink_active(bool active);
