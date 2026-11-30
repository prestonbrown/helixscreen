// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "accel_batch_source_mock.h"
#include "async_lifetime_guard.h"
#include "axis.h"
#include "helix_shared_callback.h"
#include "json_fwd.h"
#include "mock_persona.h"
#include "moonraker_client.h"
#include "moonraker_client_mock_happy_hare.h"
#include "moonraker_client_mock_spoolman.h"
#include "moonraker_types.h"
#include "preprint_skip_wrappers.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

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

/// Failure modes the TEST_RESONANCES simulation can be switched to.
enum class BeltMockFailure { // NAMESPACE_OK: sits beside MoonrakerClientMock, this header's
                             // global-scope mock API
    NONE,                    ///< Normal sweep: console lines plus a written CSV
    STALL,                   ///< Sweep dies at its midpoint; no file is ever reported
    NO_FILE,                 ///< Terminal line names a path that was never written
    MULTICHIP,               ///< CSV carries per-chip columns instead of a summed psd_xyz
    ERROR,                   ///< Sweep dies after 3 lines with an adxl345 id mismatch
    KALICO,                  ///< Kalico dialect: two-part axis names, extra accel_per_hz column
};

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
    const std::string& klippy_error_message() const;
    bool are_motors_enabled() const;
    std::string get_homed_axes() const;
    void set_idle_timeout_seconds(uint32_t seconds);
    uint32_t get_idle_timeout_seconds() const;
    bool is_idle_timeout_triggered() const;
    void reset_idle_timeout();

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
    static bool mock_toolchanger_selected();
    static bool mock_vrtx_selected();
    [[nodiscard]] static int toolchanger_tool_count();
    static constexpr int kToolchangerMaxTools = 8;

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
    json chamber_route_set_target(double target);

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
    void set_input_shaper_values(const std::string& type_x, double freq_x,
                                 const std::string& type_y, double freq_y);
    [[nodiscard]] json build_input_shaper_config() const;
    void set_shaper_csv_writable(bool writable);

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
    void set_resonance_sweep_range(double min_freq, double max_freq);
    void set_resonance_sweep_range(double min_freq, double max_freq, double hz_per_sec);
    [[nodiscard]] double get_resonance_min_freq() const;
    [[nodiscard]] double get_resonance_max_freq() const;
    [[nodiscard]] double get_resonance_hz_per_sec() const;
    void set_resonance_probe_points(bool reported);
    [[nodiscard]] json resonance_tester_settings() const;
    [[nodiscard]] float belt_peak_hz(char path) const;
    void set_belt_peaks_hz(float a_hz, float b_hz);
    void set_belt_tune_script(char path_letter, std::vector<float> peaks_hz);
    void apply_belt_tune_script(const std::string& spec);
    void set_belt_failure(BeltMockFailure f);
    void set_belt_line_interval_ms(uint32_t ms);

    /// SHAPER_CALIBRATE plays whole-Hz sweep lines at the cadence
    /// TEST_RESONANCES uses (hz_per_sec and the sim speed) instead of the
    /// compact 20-line transcript, so the live preview has a sweep to follow.
    /// MoonrakerManager turns it on for the app; unit tests keep the compact one.
    void set_shaper_sweep_realtime(bool realtime);
    [[nodiscard]] helix::calibration::MockSweepResponse active_sweep_response() const;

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
    [[nodiscard]] bool is_gcode_command_unregistered(const std::string& command) const;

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
    [[nodiscard]] bool is_stepper_z_endstop_null() const;
    [[nodiscard]] nlohmann::json stepper_z_position_endstop() const;

    /// Fan a Kalico-mode [extruder] names as `cooling_fan`; "" leaves the key out.
    void set_extruder_cooling_fan(std::string fan);
    [[nodiscard]] const std::string& extruder_cooling_fan() const;

    /// The `control` a Kalico-mode [extruder] reports: "mpc" unless set here or
    /// by HELIX_MOCK_KALICO_CONTROL, so a Kalico printer still on PID can be mocked.
    void set_extruder_control(std::string control);
    [[nodiscard]] std::string kalico_extruder_control() const;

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
    [[nodiscard]] double get_extruder_max_temp() const;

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
    [[nodiscard]] double get_extruder_min_temp() const;

    /**
     * @brief Override the extruder min_extrude_temp reported in configfile.settings
     *
     * @param min_extrude_temp Extruder min_extrude_temp in celsius (default: 170.0)
     */
    void set_extruder_min_extrude_temp(double min_extrude_temp);
    [[nodiscard]] double get_extruder_min_extrude_temp() const;

    /**
     * @brief Report an extra section in configfile.settings, replacing any the mock
     *        already builds under that name
     *
     * @param name     Section header, e.g. "extruder1"
     * @param settings Its parsed settings
     */
    void set_config_settings_section(const std::string& name, const json& settings);
    [[nodiscard]] const json& extra_config_settings() const;
    [[nodiscard]] static bool skip_wrappers_loaded();
    [[nodiscard]] json skip_wrapper_sections() const;
    [[nodiscard]] json skip_wrapper_status() const;
    [[nodiscard]] static bool layer_pause_macros_loaded();
    [[nodiscard]] json layer_pause_status() const;
    static void append_layer_pause_objects(json& objects);
    void layer_pause_on_layer(int previous_layer, int current_layer);
    void reset_layer_pause();
    [[nodiscard]] json mock_plr_feature_entry();
    [[nodiscard]] bool mock_plr_interrupted() const;
    [[nodiscard]] bool mock_plr_saving();
    void mock_plr_request(const std::string& method, const json& params,
                          helix::SharedCallback<void(const json&)> success_cb,
                          helix::SharedCallback<void(const MoonrakerError&)> error_cb);
    bool consume_skip(helix::skip_wrappers::Op op);
    static void append_skip_wrapper_objects(json& objects);

    /**
     * @brief Report a status object from printer.objects.query, replacing any
     *        the mock already builds under that name
     *
     * @param name   Klipper object name, e.g. "machine_state_manager"
     * @param status Its status fields; served only when a query asks for the object
     */
    void set_object_status(const std::string& name, const json& status);
    [[nodiscard]] const json& object_status_overrides() const;
    [[nodiscard]] bool is_accelerometer_available() const;
    [[nodiscard]] bool is_input_shaper_configured() const;

    /// Test seam: extra top-level members server.info's result carries, the way
    /// a firmware fork's Moonraker adds its own (Z-Mod's `zmod.features`).
    void set_mock_server_info_extra(nlohmann::json extra);
    [[nodiscard]] const nlohmann::json& mock_server_info_extra() const;

    /// Test seam: drive the Spoolman component in and out of server.info so the
    /// REAL discovery sequence's spoolman branch can be exercised both ways.
    void set_mock_spoolman_enabled(bool enabled);
    [[nodiscard]] bool is_mock_spoolman_enabled() const;

    /// The Spoolman server behind server.spoolman.*, for tests to seed and inspect
    MockSpoolmanServer& spoolman_mock();
    [[nodiscard]] const std::vector<WebcamInfo>& mock_webcams() const;
    [[nodiscard]] static std::vector<WebcamInfo> parse_mock_webcams(const char* spec);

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
    bool pause_print_internal();
    bool resume_print_internal();

    /**
     * @brief Cancel current print (internal implementation)
     *
     * Called by both CANCEL_PRINT G-code and printer.print.cancel JSON-RPC.
     *
     * @return true if print was cancelled, false if no active print
     */
    bool cancel_print_internal();
    void emergency_stop_internal();
    bool toggle_filament_runout();

    /**
     * @brief Override base class simulation method
     *
     * Delegates to toggle_filament_runout() to avoid layer violation
     * where Application would need to cast to MoonrakerClientMock.
     */
    void toggle_filament_runout_simulation() override;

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
    [[nodiscard]] json bed_mesh_status() const;

    /**
     * @brief Check if bed mesh data is available
     * @return true if a valid bed mesh profile has been loaded
     */
    [[nodiscard]] bool has_bed_mesh() const;
    [[nodiscard]] bool has_motors_sync() const;

    /**
     * @brief Serve configfile.settings.bed_mesh.probe_count from objects.query
     *
     * Mirrors what a printer with a configured [bed_mesh] section answers —
     * the print-start collector's entry-time query reads it to size the mesh
     * point denominator. Unset by default, and then objects.query reports no
     * bed_mesh probe_count.
     */
    void set_config_bed_mesh_probe_count(int first, int second);
    [[nodiscard]] const std::pair<int, int>* config_bed_mesh_probe_count() const;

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
    void append_chamber_backend_status(json& status_obj, double sim_time,
                                       const json* requested = nullptr) const;
    void append_aux_heater_status(json& status_obj, double dt);
    bool set_aux_heater_target(const std::string& bare_name, double target);
    std::string chamber_heater_bare_name() const;
    std::string chamber_filter_pin_object() const;
    bool led_effect_enabled(const std::string& object_name) const;

    /// An extruder's pressure advance K and smooth time, as SET_PRESSURE_ADVANCE
    /// last left them. An extruder never set reads the config default.
    ///
    /// `model` is Classic unless HELIX_MOCK_PA_MODEL selects a model-aware
    /// firmware; `advance` is K under Classic/Linear and linear_advance under a
    /// nonlinear model, as SET_PRESSURE_ADVANCE ADVANCE= sets it.
    /// The firmware being simulated: Classic has no selectable model.
    enum class PaModelKind { Classic, Linear, Tanh, Recipr };
    struct PressureAdvance {
        double advance = 0.04;
        double smooth_time = 0.04;
        PaModelKind model = PaModelKind::Classic;
        double offset = 0.0;
        double velocity = 1.0;
        double time_offset = 0.0;
    };
    PressureAdvance pressure_advance_for(const std::string& extruder) const;
    static json pressure_advance_status(const PressureAdvance& pa);
    static bool pa_test_enabled();
    void step_printing(double dt_simulated);
    double tool_offset(int tool, helix::Axis axis) const;
    static double tool_offset_seed(int tool, helix::Axis axis);
    static const char* tool_offset_param(helix::Axis axis);
    bool
    simulate_tool_offset_calibration(const std::string& script,
                                     helix::SharedCallback<void(const nlohmann::json&)> success_cb,
                                     helix::SharedCallback<void(const MoonrakerError&)> error_cb);
    bool simulate_pa_calibration(const std::string& script,
                                 helix::SharedCallback<void(const nlohmann::json&)> success_cb,
                                 helix::SharedCallback<void(const MoonrakerError&)> error_cb);
    bool simulate_nozzle_offset_calibration(
        const std::string& script, helix::SharedCallback<void(const nlohmann::json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb);
    bool simulate_indx_blocking(const std::string& script,
                                helix::SharedCallback<void(const nlohmann::json&)> success_cb,
                                helix::SharedCallback<void(const MoonrakerError&)> error_cb);

    /// A printer.gcode.script run line by line, as Klipper runs it.
    struct GcodeScriptRun {
        int result = 0;
        std::string error; ///< The first rejected line's message
        /// Where the script resumes once the MedusaHC swap a line started has
        /// ended; npos when every line ran.
        size_t resume_at = std::string::npos;
    };
    GcodeScriptRun run_gcode_script_lines(const std::string& script, size_t start);
    void answer_gcode_script(const std::string& script, const GcodeScriptRun& run,
                             const helix::rpc_error_policy::CallerIntent& intent,
                             const helix::SharedCallback<void(const nlohmann::json&)>& success_cb,
                             const helix::SharedCallback<void(const MoonrakerError&)>& error_cb);
    void hold_medusa_reply(std::string script, size_t resume_at,
                           helix::rpc_error_policy::CallerIntent intent,
                           helix::SharedCallback<void(const nlohmann::json&)> success_cb,
                           helix::SharedCallback<void(const MoonrakerError&)> error_cb);
    int sync_medusa_toolchanger_tool();
    [[nodiscard]] static int medusa_tool_count();
    static constexpr int kMedusaMaxTools = 6;
    /// MHC_RESUME refuses to re-pick a tool whose nozzle is at or below this.
    static constexpr int kMedusaResumeMinNozzleC = 190;
    [[nodiscard]] std::array<double, 3> nozzle_offset(int head) const;
    [[nodiscard]] bool nozzle_calibration_active() const;
    [[nodiscard]] std::pair<double, std::string> nozzle_properties(int head) const;
    nlohmann::json set_nozzle_properties(const nlohmann::json& params);
    static std::optional<helix::Axis> tool_offset_axis(const std::string& param);
    bool save_config_pending() const;
    nlohmann::json save_config_pending_items() const;
    void trigger_restart(bool is_firmware);
    nlohmann::json medusa_status_json() const;
    bool is_mock_openams() const;
    [[nodiscard]] nlohmann::json openams_status_json() const;
    [[nodiscard]] nlohmann::json u1_feed_side_json(int ext) const;
    bool is_mock_lane_status() const;
    [[nodiscard]] nlohmann::json lane_status_json() const;
    bool is_mock_ace() const;
    [[nodiscard]] nlohmann::json ace_status_json() const;
    /// The tag reader beside the lane_status mock: a `lane_tags <name>` object
    /// (SPEC.md §2.4) reporting a tag on lane1 and the UID last read on lane2.
    static constexpr const char* kMockLaneTagsObject = "lane_tags mock_reader";
    [[nodiscard]] nlohmann::json lane_tags_json() const;
    bool is_mock_happy_hare() const;
    [[nodiscard]] nlohmann::json happy_hare_mmu_status() const;
    [[nodiscard]] nlohmann::json happy_hare_status_json() const;
    [[nodiscard]] nlohmann::json happy_hare_config_sections() const;
    void happy_hare_load_tool_now(int tool);
    [[nodiscard]] static bool openams_shared_lane_units();
    [[nodiscard]] static bool openams_two_lane_units();
    [[nodiscard]] static bool openams_fleet_lane_units();
    [[nodiscard]] static bool openams_plugin_units();
    [[nodiscard]] static int openams_unit_count();
    [[nodiscard]] static int openams_slot_count();
    json zmod_color_status() const;
    json zmod_ifs_status() const;
    json pa_latch_pin_status(const std::string& object) const;
    std::string toolhead_extruder() const;
    void set_zmod_active_tool(int tool);
    void set_pa_verdicts(std::vector<int> verdicts);
    nlohmann::json pin_watch_status_json() const;
    nlohmann::json medusa_macro_status_json() const;
    [[nodiscard]] double medusa_nozzle_temp(int tool) const;
    [[nodiscard]] double secondary_extruder_temp(int index) const;
    [[nodiscard]] nlohmann::json toolchanger_fan_status(double part_speed) const;
    [[nodiscard]] double secondary_extruder_target(int index) const;
    nlohmann::json defect_detection_status() const;
    nlohmann::json purifier_status() const;

    /// The U1 top module's purifier as firmware 2.x keeps it: presence, mode and
    /// the two fans' speeds, with the inner fan's work time accruing in the
    /// recirculating modes (2 and 3).
    struct MockPurifier {
        bool present = true;
        int mode = 0;
        double exhaust = 0.0; ///< 0..1
        double inner = 0.0;   ///< 0..1
        double desired_c = 0.0;
        double critical_c = 0.0;
        double work_s = 0.0;
    };
    bool is_mock_toolchanger() const;
    bool has_toolchanger_tool_fans() const;

    /**
     * @brief Which MedusaHC shipping configuration the mock emulates.
     *
     * Irbis3D's Python controller runs with or without klipper-toolchanger (see
     * docs/devel/FILAMENT_BACKEND_MEDUSAHC.md). Each variant emits the object set
     * its configuration has, so toolchanger_addon's detection and swap command
     * routing run outside the unit tests too.
     */
    using MedusaVariant = helix::mock::MedusaVariant;
    static MedusaVariant mock_medusa_variant();
    void medusa_place_tools_by_hand(int tool);
    bool is_mock_medusahc() const;
    [[nodiscard]] json medusa_config_sections() const;
    TemperatureStore build_historical_temperature_store() const;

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
    /// It keeps the last dispatched value, so tests can also read it after the
    /// call to assert what intent a caller declared.
    const helix::rpc_error_policy::CallerIntent& current_send_intent() const;

    /// Test inspection: the most recent RPC method name passed to the 5-arg send_jsonrpc().
    const std::string& last_send_method() const;

    /// Test inspection: the `script` param of the most recent printer.gcode.script RPC
    /// passed to the 5-arg send_jsonrpc(). Empty until the first such call. Used by
    /// tests that verify the exact G-code a caller routes through the send chokepoint.
    const std::string& last_send_script() const;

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
    [[nodiscard]] bool openams_spoolman() const;
    void set_openams_spoolman_status(json status);
    [[nodiscard]] const json& openams_spoolman_status() const;
    [[nodiscard]] const std::vector<json>& openams_spoolman_edits() const;
    void record_openams_spoolman_edit(const json& params);

    /// What machine.update.status reports as `busy` (an update_manager job running).
    void set_update_manager_busy(bool busy);
    [[nodiscard]] bool update_manager_busy() const;
    /// One update_manager entry as machine.update.status reports it. An empty type
    /// reports the channel alone.
    struct MockUpdateEntry {
        std::string channel;
        std::string type; ///< configured_type: "git_repo", "web"
        std::string version;
        std::string remote_version;
        int commits_behind = 0;
        int package_count = 0; ///< type "system": OS packages with updates
    };
    /// The update_manager entries machine.update.status reports in `version_info`, each
    /// with only the `channel:` Moonraker loaded for it. Empty by default; replaces
    /// every entry.
    void set_update_manager_entries(const std::map<std::string, std::string>& name_to_channel);
    /// What a --test run lists: Klipper, Mainsail and the OS packages with updates,
    /// Moonraker and Fluidd current.
    void seed_update_manager_demo();
    [[nodiscard]] std::map<std::string, MockUpdateEntry> update_manager_entries() const;
    bool start_update_manager_job(const std::string& name,
                                  helix::SharedCallback<void(const json&)> done);
    [[nodiscard]] const std::string& last_update_refresh_name() const;
    void record_update_refresh(std::string name);

    /// Test helper: what server.helix.analysis answers for @p filename (its
    /// `result`); a null @p result forgets it, and such a file answers pending.
    void set_mock_file_analysis(const std::string& filename, const json& result);
    [[nodiscard]] json mock_file_analysis(const std::string& filename) const;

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
    std::optional<MoonrakerError> take_forced_gcode_error(const std::string& script,
                                                          bool* after_send = nullptr);

    /// Test helper: force the next matching printer.gcode.script RPC to invoke NEITHER
    /// callback — the request is sent, Klipper still runs the gcode, but the RPC
    /// response never arrives. This is the real-world wedge #1129 reported: a Klippy
    /// restart (or any dropped response) leaves a caller's in-flight counter pinned
    /// because neither on_success nor on_error ever fires. One-shot: cleared once it
    /// fires. When @p script_substr is non-empty, only a gcode.script whose script
    /// contains that substring has its response dropped.
    void force_next_gcode_dropped_response(const std::string& script_substr = "");
    bool take_forced_gcode_drop(const std::string& script);

    /// Test helper: when the next printer.gcode.script containing @p script_substr
    /// runs, emit @p line as a gcode response before its RPC answers, the way
    /// Klipper declines a command on the console and still answers `ok`. One-shot.
    void force_next_gcode_console_reply(const std::string& script_substr, const std::string& line);
    void force_next_mesh_calibration(const std::string& script_substr, const std::string& profile);
    std::optional<std::string> take_forced_mesh_calibration(const std::string& line);
    std::optional<std::string> take_forced_console_reply(const std::string& script);

    /// Test inspection: every gcode script string passed through the
    /// printer.gcode.script handler, in order. Lets tests assert multi-step
    /// gcode sequences (e.g. the #991 split config-reassert + heat/feed chain).
    const std::vector<std::string>& gcode_script_history() const;
    bool pa_sweep_armed() const;

    /// Test helper: clear the recorded gcode-script history.
    void clear_gcode_script_history();
    void record_gcode_script(const std::string& script);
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
    /// Entries added through server.webcams.post_item, listed after the HELIX_MOCK_WEBCAMS
    /// ones. Keyed by uid, or by name, like Moonraker's own registry.
    struct PostedWebcams {
        std::mutex mutex;
        std::vector<nlohmann::json> items;
        int next_uid = 0;
    };
    PostedWebcams& posted_webcams();
    [[nodiscard]] bool cfs_toolhead_filament_detected() const;
    bool is_mock_multiace() const;
    [[nodiscard]] nlohmann::json multiace_status_json() const;
    bool is_mock_reforge_afc() const;
    [[nodiscard]] nlohmann::json reforge_afc_status_json() const;
    [[nodiscard]] nlohmann::json reforge_afc_config_sections() const;
    bool is_mock_u1_snapswap() const;
    [[nodiscard]] nlohmann::json u1_snapswap_status_json() const;
    [[nodiscard]] nlohmann::json mock_ams_hardware_status() const;
    void merge_mock_ams_hardware_status(nlohmann::json& into,
                                        const nlohmann::json* only = nullptr) const;
    bool is_mock_afc_boxturtle() const;
    bool is_mock_afc_ace() const;
    [[nodiscard]] nlohmann::json afc_boxturtle_status_json() const;
    [[nodiscard]] nlohmann::json afc_status_json() const;
    bool is_mock_indx() const;
    /// The simulated extruder target (0 = off).
    [[nodiscard]] double extruder_target() const;
    [[nodiscard]] nlohmann::json indx_status_json() const;
    [[nodiscard]] json current_display_message() const;
    static const char* print_start_display_message(uint8_t simulated_phase);
    enum class MaterialZOffsetMock { None, StartPrintVars, HelixMacro };
    static MaterialZOffsetMock material_zoffset_mock();
    json material_zoffset_status_json() const;
    static std::map<std::string, std::string> material_zoffset_config_files();
    static std::map<std::string, std::string> kalico_heater_config_files();

  private:
    friend class helix::MoonrakerClientMockTestAccess;
    std::unique_ptr<Impl> impl_;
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
