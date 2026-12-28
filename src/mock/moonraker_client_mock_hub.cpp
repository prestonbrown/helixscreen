// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// MoonrakerClientMock's slim surface, forwarded to its Impl: edit the Impl
// member, not its forwarder.

#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "simulated_clock.h"

#include <utility>

auto MoonrakerClientMock::set_simulation_speedup(double factor) -> void {
    return impl_->set_simulation_speedup(factor);
}

auto MoonrakerClientMock::get_simulation_speedup() const -> double {
    return impl_->get_simulation_speedup();
}

auto MoonrakerClientMock::sim_speed() const -> helix::sim::SimSpeed {
    return impl_->sim_speed();
}

auto MoonrakerClientMock::arm_event_replay(const std::string& json_path) -> bool {
    return impl_->arm_event_replay(json_path);
}

auto MoonrakerClientMock::get_print_phase() const -> MockPrintPhase {
    return impl_->get_print_phase();
}

auto MoonrakerClientMock::get_klippy_state() const -> KlippyState {
    return impl_->get_klippy_state();
}

auto MoonrakerClientMock::set_klippy_state(KlippyState state) -> void {
    return impl_->set_klippy_state(state);
}

auto MoonrakerClientMock::set_restart_outcome(KlippyState state) -> void {
    return impl_->set_restart_outcome(state);
}

auto MoonrakerClientMock::set_klippy_error_message(std::string message) -> void {
    return impl_->set_klippy_error_message(std::move(message));
}

auto MoonrakerClientMock::get_current_layer() const -> int {
    return impl_->get_current_layer();
}

auto MoonrakerClientMock::get_total_layers() const -> int {
    return impl_->get_total_layers();
}

auto MoonrakerClientMock::get_excluded_objects() const -> std::set<std::string> {
    return impl_->get_excluded_objects();
}

auto MoonrakerClientMock::set_mock_state(std::shared_ptr<MockPrinterState> state) -> void {
    return impl_->set_mock_state(std::move(state));
}

auto MoonrakerClientMock::get_mock_state() const -> std::shared_ptr<MockPrinterState> {
    return impl_->get_mock_state();
}

auto MoonrakerClientMock::connect(const char* url, helix::SharedCallback<void()> on_connected,
                                  helix::SharedCallback<void()> on_disconnected) -> int {
    const int rc = impl_->connect_body(url, std::move(on_connected), std::move(on_disconnected));
    if (rc == 0 && get_connection_state() == helix::ConnectionState::CONNECTED) {
        // The real client fans a connect out to every registered observer
        // (DetectionManager's capability probe among them); the caller's own
        // callback has already run inside connect_body().
        invoke_connected_callback(nullptr, "Mock connect");
    }
    return rc;
}

auto MoonrakerClientMock::set_connection_callbacks(helix::SharedCallback<void()> on_connected,
                                                   helix::SharedCallback<void()> on_disconnected)
    -> void {
    impl_->set_connection_callbacks(std::move(on_connected), std::move(on_disconnected));
}

auto MoonrakerClientMock::discover_printer(
    helix::SharedCallback<void()> on_complete,
    helix::SharedCallback<void(const std::string& reason)> on_error) -> void {
    return impl_->discover_printer_body(std::move(on_complete), on_error);
}

auto MoonrakerClientMock::disconnect() -> void {
    return impl_->disconnect_body();
}

auto MoonrakerClientMock::send_jsonrpc(
    const std::string& method, const json& params,
    helix::SharedCallback<void(const json&)> success_cb,
    helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms, bool silent,
    std::optional<helix::rpc_error_policy::CallerIntent> intent) -> helix::RequestId {
    return impl_->send_jsonrpc_body(method, params, success_cb, error_cb, timeout_ms, silent,
                                    std::move(intent));
}

auto MoonrakerClientMock::gcode_script(const std::string& gcode) -> int {
    return impl_->gcode_script_body(gcode);
}

auto MoonrakerClientMock::get_last_gcode_error() const -> std::string {
    return impl_->get_last_gcode_error();
}

auto MoonrakerClientMock::set_printer_type(PrinterType type) -> void {
    return impl_->set_printer_type(type);
}

auto MoonrakerClientMock::get_printer_type() const -> PrinterType {
    return impl_->get_printer_type();
}

auto MoonrakerClientMock::kinematics() const -> std::string {
    return impl_->kinematics();
}

auto MoonrakerClientMock::start_temperature_simulation() -> void {
    return impl_->start_temperature_simulation();
}

auto MoonrakerClientMock::stop_temperature_simulation(bool during_destruction) -> void {
    return impl_->stop_temperature_simulation(during_destruction);
}

auto MoonrakerClientMock::set_extruder_target(double target) -> void {
    return impl_->set_extruder_target(target);
}

auto MoonrakerClientMock::set_bed_target(double target) -> void {
    return impl_->set_bed_target(target);
}

auto MoonrakerClientMock::set_chamber_target(double target) -> void {
    return impl_->set_chamber_target(target);
}

auto MoonrakerClientMock::set_heaters(std::vector<std::string> heaters) -> void {
    return impl_->set_heaters(std::move(heaters));
}

auto MoonrakerClientMock::set_fans(std::vector<std::string> fans) -> void {
    return impl_->set_fans(std::move(fans));
}

auto MoonrakerClientMock::set_leds(std::vector<std::string> leds) -> void {
    return impl_->set_leds(std::move(leds));
}

auto MoonrakerClientMock::set_sensors(std::vector<std::string> sensors) -> void {
    return impl_->set_sensors(std::move(sensors));
}

auto MoonrakerClientMock::set_filament_sensors(std::vector<std::string> sensors) -> void {
    return impl_->set_filament_sensors(std::move(sensors));
}

auto MoonrakerClientMock::set_additional_objects(std::vector<std::string> objects) -> void {
    return impl_->set_additional_objects(std::move(objects));
}

auto MoonrakerClientMock::set_mmu_enabled(bool enabled) -> void {
    return impl_->set_mmu_enabled(enabled);
}

auto MoonrakerClientMock::set_accelerometer_available(bool available) -> void {
    return impl_->set_accelerometer_available(available);
}

auto MoonrakerClientMock::set_input_shaper_configured(bool configured) -> void {
    return impl_->set_input_shaper_configured(configured);
}

auto MoonrakerClientMock::set_shaper_sweep_realtime(bool realtime) -> void {
    return impl_->set_shaper_sweep_realtime(realtime);
}

auto MoonrakerClientMock::make_accel_batch_source(const helix::calibration::SweepPlan& plan) const
    -> std::unique_ptr<helix::calibration::IAccelBatchSource> {
    return impl_->make_accel_batch_source(plan);
}

auto MoonrakerClientMock::set_gcode_command_unregistered(const std::string& command) -> void {
    return impl_->set_gcode_command_unregistered(command);
}

auto MoonrakerClientMock::set_stepper_z_endstop_null(bool null_endstop) -> void {
    return impl_->set_stepper_z_endstop_null(null_endstop);
}

auto MoonrakerClientMock::set_extruder_cooling_fan(std::string fan) -> void {
    return impl_->set_extruder_cooling_fan(std::move(fan));
}

auto MoonrakerClientMock::set_extruder_control(std::string control) -> void {
    return impl_->set_extruder_control(std::move(control));
}

auto MoonrakerClientMock::set_extruder_max_temp(double max_temp) -> void {
    return impl_->set_extruder_max_temp(max_temp);
}

auto MoonrakerClientMock::set_extruder_min_temp(double min_temp) -> void {
    return impl_->set_extruder_min_temp(min_temp);
}

auto MoonrakerClientMock::set_extruder_min_extrude_temp(double min_extrude_temp) -> void {
    return impl_->set_extruder_min_extrude_temp(min_extrude_temp);
}

auto MoonrakerClientMock::set_config_settings_section(const std::string& name,
                                                      const json& settings) -> void {
    return impl_->set_config_settings_section(name, settings);
}

auto MoonrakerClientMock::set_object_status(const std::string& name, const json& status) -> void {
    return impl_->set_object_status(name, status);
}

auto MoonrakerClientMock::set_mock_server_info_extra(nlohmann::json extra) -> void {
    return impl_->set_mock_server_info_extra(std::move(extra));
}

auto MoonrakerClientMock::set_mock_spoolman_enabled(bool enabled) -> void {
    return impl_->set_mock_spoolman_enabled(enabled);
}

auto MoonrakerClientMock::spoolman_mock() -> MockSpoolmanServer& {
    return impl_->spoolman_mock();
}

auto MoonrakerClientMock::start_print_internal(const std::string& filename) -> bool {
    return impl_->start_print_internal(filename);
}

auto MoonrakerClientMock::cancel_print_internal() -> bool {
    return impl_->cancel_print_internal();
}

auto MoonrakerClientMock::toggle_filament_runout_simulation() -> void {
    return impl_->toggle_filament_runout_simulation_body();
}

auto MoonrakerClientMock::simulate_host_booted(double seconds_ago) -> void {
    impl_->set_host_booted(seconds_ago);
}

auto MoonrakerClientMock::simulate_config_file_written(const std::string& path,
                                                       const std::string& content) -> void {
    return impl_->simulate_config_file_written_body(path, content);
}

auto MoonrakerClientMock::set_simulation_paused(bool paused) -> void {
    return impl_->set_simulation_paused(paused);
}

auto MoonrakerClientMock::get_active_bed_mesh() const -> const BedMeshProfile& {
    return impl_->get_active_bed_mesh();
}

auto MoonrakerClientMock::get_bed_mesh_profiles() const -> const std::vector<std::string>& {
    return impl_->get_bed_mesh_profiles();
}

auto MoonrakerClientMock::has_bed_mesh() const -> bool {
    return impl_->has_bed_mesh();
}

auto MoonrakerClientMock::set_config_bed_mesh_probe_count(int first, int second) -> void {
    return impl_->set_config_bed_mesh_probe_count(first, second);
}

auto MoonrakerClientMock::dispatch_gcode_response(const std::string& line) -> void {
    return impl_->dispatch_gcode_response(line);
}

auto MoonrakerClientMock::last_send_timeout_ms() const -> uint32_t {
    return impl_->last_send_timeout_ms();
}

auto MoonrakerClientMock::last_send_silent() const -> bool {
    return impl_->last_send_silent();
}

auto MoonrakerClientMock::current_send_intent() const -> helix::rpc_error_policy::CallerIntent {
    return impl_->current_send_intent();
}

auto MoonrakerClientMock::last_send_method() const -> std::string {
    return impl_->last_send_method();
}

auto MoonrakerClientMock::last_send_script() const -> std::string {
    return impl_->last_send_script();
}

auto MoonrakerClientMock::fail_next(const std::string& method, MoonrakerError err) -> void {
    return impl_->fail_next(method, err);
}

auto MoonrakerClientMock::defer_next(const std::string& method) -> void {
    return impl_->defer_next(method);
}

auto MoonrakerClientMock::fire_deferred(const std::string& method) -> void {
    return impl_->fire_deferred(method);
}

auto MoonrakerClientMock::fire_deferred_error(const std::string& method,
                                              const MoonrakerError& err) -> void {
    return impl_->fire_deferred_error(method, err);
}

auto MoonrakerClientMock::call_count(const std::string& method) const -> int {
    return impl_->call_count(method);
}

auto MoonrakerClientMock::set_openams_spoolman(bool present) -> void {
    return impl_->set_openams_spoolman(present);
}

auto MoonrakerClientMock::set_update_manager_busy(bool busy) -> void {
    return impl_->set_update_manager_busy(busy);
}

auto MoonrakerClientMock::set_update_manager_entries(
    const std::map<std::string, std::string>& name_to_channel) -> void {
    return impl_->set_update_manager_entries(name_to_channel);
}

auto MoonrakerClientMock::seed_update_manager_demo() -> void {
    return impl_->seed_update_manager_demo();
}

auto MoonrakerClientMock::set_mock_file_analysis(const std::string& filename,
                                                 const json& result) -> void {
    return impl_->set_mock_file_analysis(filename, result);
}

auto MoonrakerClientMock::mock_db_set(const std::string& ns, const std::string& key,
                                      const json& value) -> void {
    return impl_->mock_db_set(ns, key, value);
}

auto MoonrakerClientMock::mock_db_get(const std::string& ns, const std::string& key) -> json {
    return impl_->mock_db_get(ns, key);
}

auto MoonrakerClientMock::mock_db() -> json& {
    return impl_->mock_db();
}

auto MoonrakerClientMock::force_next_gcode_error(MoonrakerErrorType type,
                                                 const std::string& message,
                                                 const std::string& script_substr) -> void {
    return impl_->force_next_gcode_error(type, message, script_substr);
}

auto MoonrakerClientMock::force_next_gcode_error_after_send(
    MoonrakerErrorType type, const std::string& message, const std::string& script_substr) -> void {
    return impl_->force_next_gcode_error_after_send(type, message, script_substr);
}

auto MoonrakerClientMock::force_next_gcode_dropped_response(const std::string& script_substr)
    -> void {
    return impl_->force_next_gcode_dropped_response(script_substr);
}

auto MoonrakerClientMock::force_next_gcode_console_reply(const std::string& script_substr,
                                                         const std::string& line) -> void {
    return impl_->force_next_gcode_console_reply(script_substr, line);
}

auto MoonrakerClientMock::gcode_script_history() const -> const std::vector<std::string>& {
    return impl_->gcode_script_history();
}

auto MoonrakerClientMock::clear_gcode_script_history() -> void {
    return impl_->clear_gcode_script_history();
}

auto MoonrakerClientMock::add_active_gcode_tool_observer(std::function<void(int, uint32_t)> cb)
    -> void {
    return impl_->add_active_gcode_tool_observer(std::move(cb));
}

auto MoonrakerClientMock::get_active_gcode_tool() const -> int {
    return impl_->get_active_gcode_tool();
}

auto MoonrakerClientMock::toolchanger_tool() const -> int {
    return impl_->toolchanger_tool();
}

auto MoonrakerClientMock::extruder_target() const -> double {
    return impl_->extruder_target();
}
