// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file i_moonraker_sub_apis.h
 * @brief Pure-virtual interfaces for the ten Moonraker sub-APIs
 *
 * Mirrors the public surface of MoonrakerMotionAPI, MoonrakerJobAPI,
 * MoonrakerFileAPI, MoonrakerQueueAPI, MoonrakerHistoryAPI,
 * MoonrakerAdvancedAPI, MoonrakerRestAPI, MoonrakerFileTransferAPI,
 * MoonrakerSpoolmanAPI, and MoonrakerTimelapseAPI. Each concrete class
 * additionally inherits the matching interface here; production and test
 * consumers that only need polymorphic access can depend on the interface
 * instead of the concrete type.
 *
 * Two small types (JobQueueEntry/JobQueueStatus, IAdvancedAPI::MPCResult)
 * live here rather than in their originating concrete headers because the
 * concrete classes need them for method signatures declared on the
 * interface — see moonraker_queue_api.h and moonraker_advanced_api.h for
 * the compatibility aliases that keep existing qualified references
 * (e.g. `MoonrakerAdvancedAPI::MPCResult`) working unchanged.
 */

#pragma once

#include "advanced_panel_types.h"
#include "axis_move.h"
#include "belt_tension_types.h"
#include "calibration_types.h"
#include "helix_shared_callback.h"
#include "json_fwd.h"
#include "moonraker_error.h"
#include "moonraker_types.h"
#include "pa_calibration.h"
#include "print_history_data.h"
#include "print_start_params.h"
#include "spoolman_types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix::three_mf {
struct Conversion;
} // namespace helix::three_mf

namespace helix {

/**
 * @brief A single entry in the Moonraker job queue
 */
struct JobQueueEntry {
    std::string job_id;   ///< Unique job identifier
    std::string filename; ///< G-code filename
    double time_added;    ///< Unix timestamp when job was added
    double time_in_queue; ///< Seconds the job has been in queue
};

/**
 * @brief Status of the Moonraker job queue
 */
struct JobQueueStatus {
    std::string queue_state;                ///< "ready", "paused", "loading"
    std::vector<JobQueueEntry> queued_jobs; ///< Jobs currently in queue
};

/**
 * @brief Motion Control API operations via Moonraker
 *
 * Mirrors MoonrakerMotionAPI (include/moonraker_motion_api.h).
 */
class IMotionAPI {
  public:
    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;

    virtual ~IMotionAPI() = default;

    virtual void home_axes(const std::string& axes, SuccessCallback on_success,
                           ErrorCallback on_error) = 0;

    virtual void move_axis(char axis, double distance, double feedrate, SuccessCallback on_success,
                           ErrorCallback on_error) = 0;

    /// Relative multi-axis move: XY combined on one G0, Z on its own. Zero
    /// deltas complete immediately without an RPC. Used by the jog coalescer.
    virtual void move_relative(double dx, double dy, double dz, double xy_feedrate,
                               double z_feedrate, SuccessCallback on_success,
                               ErrorCallback on_error) = 0;

    virtual void move_to_position(char axis, double position, double feedrate,
                                  SuccessCallback on_success, ErrorCallback on_error) = 0;

    /// Absolute multi-axis move: XY combines on one G0, Z gets its own. Z moves
    /// first (a lift clears the bed before travel), EXCEPT when the target
    /// descends below a known current_z, where XY travels first and Z descends
    /// last. An empty target completes immediately without an RPC.
    /// current_z is the Z the toolhead sits at when this script starts; pass
    /// nullopt when unknown and Z always moves first.
    virtual void move_to(const helix::AxisTarget& target, double xy_feedrate, double z_feedrate,
                         SuccessCallback on_success, ErrorCallback on_error,
                         std::optional<double> current_z = std::nullopt) = 0;
};

/**
 * @brief Print Job Control API operations via Moonraker
 *
 * Mirrors MoonrakerJobAPI (include/moonraker_job_api.h).
 */
class IJobAPI {
  public:
    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;
    using BoolCallback = std::function<void(bool)>;
    using ModifiedPrintCallback = std::function<void(const ModifiedPrintResult&)>;

    virtual ~IJobAPI() = default;

    /// @p extra_params ride beside `filename` in printer.print.start
    /// (helix::print_start: a firmware's per-print tool -> slot map).
    virtual void start_print(const std::string& filename, SuccessCallback on_success,
                             ErrorCallback on_error,
                             const helix::PrintStartParams& extra_params = {}) = 0;

    /// @p extra_params go to the plugin beside the copy, which starts it with the
    /// ones its Moonraker's start takes (the tool map; HELIXPRINT_PLUGIN.md).
    virtual void start_modified_print(const std::string& original_filename,
                                      const std::string& temp_file_path,
                                      const std::vector<std::string>& modifications,
                                      ModifiedPrintCallback on_success, ErrorCallback on_error,
                                      const helix::PrintStartParams& extra_params = {}) = 0;

    virtual void start_edited_print(const std::string& original_filename,
                                    const std::string& temp_file_path, const json& edits,
                                    const std::vector<std::string>& modifications,
                                    uint64_t file_size, ModifiedPrintCallback on_success,
                                    ErrorCallback on_error,
                                    const helix::PrintStartParams& extra_params = {}) = 0;

    using PluginInfoCallback = std::function<void(const HelixPluginInfo&)>;

    /// Whether the HelixPrint plugin is installed, and its link directory.
    /// Never reports an error: an absent plugin answers available=false.
    virtual void check_helix_plugin(PluginInfoCallback on_result, ErrorCallback on_error) = 0;

    virtual void pause_print(SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void resume_print(SuccessCallback on_success, ErrorCallback on_error) = 0;

    /// @param timeout_ms How long to wait for the reply; 0 uses the API's default.
    virtual void cancel_print(SuccessCallback on_success, ErrorCallback on_error,
                              uint32_t timeout_ms = 0) = 0;

    /// How many cancels cancel_print() has sent since startup. No cancel made
    /// elsewhere passes here, so two readings tell whether the screen sent one
    /// in between; the screen's CANCEL_PRINT macro cancels report through
    /// TelemetryManager::notify_print_cancel_requested() instead. Any thread.
    [[nodiscard]] virtual uint32_t cancels_sent() const {
        return 0;
    }
};

/**
 * @brief File Management API operations via Moonraker
 *
 * Mirrors MoonrakerFileAPI (include/moonraker_file_api.h).
 */
class IFilesAPI {
  public:
    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;
    using FileListCallback = std::function<void(const std::vector<FileInfo>&)>;
    using FileMetadataCallback = std::function<void(const FileMetadata&)>;
    using FileRootsCallback = std::function<void(const std::vector<FileRoot>&)>;

    virtual ~IFilesAPI() = default;

    /**
     * @brief List the file manager's roots and where they live on disk
     *
     * server.files.roots is the only Moonraker call that gives an absolute path for
     * a writable directory. Everything else it reports about its own config is
     * relative to a root the caller is trying to identify in the first place, so
     * without this an absolute `[include /some/where.conf]` cannot be told apart
     * from an unreachable one (stock Creality K2).
     */
    virtual void get_file_roots(FileRootsCallback on_success, ErrorCallback on_error) = 0;

    virtual void list_files(const std::string& root, const std::string& path, bool recursive,
                            FileListCallback on_success, ErrorCallback on_error) = 0;

    virtual void get_directory(const std::string& root, const std::string& path,
                               FileListCallback on_success, ErrorCallback on_error) = 0;

    virtual void get_file_metadata(const std::string& filename, FileMetadataCallback on_success,
                                   ErrorCallback on_error, bool silent = false) = 0;

    virtual void metascan_file(const std::string& filename, FileMetadataCallback on_success,
                               ErrorCallback on_error, bool silent = true) = 0;

    using ArchiveConversionsCallback =
        std::function<void(const std::vector<three_mf::Conversion>&)>;

    /// What the printer-side .3mf converter has made (server.helix.3mf_conversions).
    /// A printer without one answers an error: 404 or method-not-found.
    virtual void get_archive_conversions(ArchiveConversionsCallback on_success,
                                         ErrorCallback on_error) = 0;

    virtual void delete_file(const std::string& filename, SuccessCallback on_success,
                             ErrorCallback on_error) = 0;

    virtual void move_file(const std::string& source, const std::string& dest,
                           SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void copy_file(const std::string& source, const std::string& dest,
                           SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void create_directory(const std::string& path, SuccessCallback on_success,
                                  ErrorCallback on_error) = 0;

    virtual void delete_directory(const std::string& path, bool force, SuccessCallback on_success,
                                  ErrorCallback on_error) = 0;
};

/**
 * @brief Job Queue API operations via Moonraker
 *
 * Mirrors MoonrakerQueueAPI (include/moonraker_queue_api.h).
 */
class IQueueAPI {
  public:
    using StatusCallback = std::function<void(const JobQueueStatus&)>;
    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;

    virtual ~IQueueAPI() = default;

    virtual void get_queue_status(StatusCallback on_success, ErrorCallback on_error) = 0;

    virtual void start_queue(SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void pause_queue(SuccessCallback on_success, ErrorCallback on_error) = 0;

    /// Success carries the resulting queue: Moonraker's post_job response
    /// holds `queued_jobs` and `queue_state`, and the caller identifies the
    /// new job as the job_id that was absent before the call.
    virtual void add_job(const std::string& filename, StatusCallback on_success,
                         ErrorCallback on_error) = 0;

    virtual void remove_jobs(const std::vector<std::string>& job_ids, SuccessCallback on_success,
                             ErrorCallback on_error) = 0;
};

/**
 * @brief Print History API operations via Moonraker
 *
 * Mirrors MoonrakerHistoryAPI (include/moonraker_history_api.h).
 */
class IHistoryAPI {
  public:
    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;
    using HistoryListCallback =
        std::function<void(const std::vector<PrintHistoryJob>&, uint64_t total_count)>;
    using HistoryTotalsCallback = std::function<void(const PrintHistoryTotals&)>;

    virtual ~IHistoryAPI() = default;

    virtual void get_history_list(int limit, int start, double since, double before,
                                  HistoryListCallback on_success, ErrorCallback on_error) = 0;

    virtual void get_history_totals(HistoryTotalsCallback on_success, ErrorCallback on_error) = 0;

    virtual void delete_history_job(const std::string& job_id, SuccessCallback on_success,
                                    ErrorCallback on_error) = 0;
};

/**
 * @brief Advanced Panel Operations API via Moonraker
 *
 * Mirrors MoonrakerAdvancedAPI (include/moonraker_advanced_api.h).
 *
 * @note MPCResult lives here (not on the concrete class) because
 * MoonrakerAdvancedAPI must inherit IAdvancedAPI, which needs the type for
 * start_mpc_calibrate()'s callback signature. MoonrakerAdvancedAPI carries
 * a `using MPCResult = IAdvancedAPI::MPCResult;` alias so existing qualified
 * references (`MoonrakerAdvancedAPI::MPCResult`) keep resolving.
 */
class IAdvancedAPI {
  public:
    // Timeout constants for long-running G-code commands
    static constexpr uint32_t kCalibrationTimeoutMs =
        300000; // 5 min - BED_MESH_CALIBRATE, SCREWS_TILT_CALCULATE
    /// A printer-shipped calibration sequence does its own heating, homing and
    /// wipe inside the one script, so its clock starts at heat-begin rather than
    /// at probe-begin. kCalibrationTimeoutMs measures only the probing and
    /// times out mid-probe here — which flips the panel to ERROR and cools the
    /// machine while it is still measuring.
    static constexpr uint32_t kSelfPreparedCalibrationTimeoutMs = 900000; // 15 min
    static constexpr uint32_t kLevelingTimeoutMs = 600000; // 10 min - QGL, Z_TILT_ADJUST
    static constexpr uint32_t kShaperTimeoutMs =
        600000; // 10 min - SHAPER_CALIBRATE, MEASURE_AXES_NOISE. Analysis alone
                // measured ~3m50s per axis on a Creality K1C host; the analysis
                // phase shows a spinner + elapsed time, so the longer wait is
                // not silent.
    static constexpr uint32_t kPidTimeoutMs =
        1200000; // 20 min - PID_CALIBRATE (slow-cooling beds, e.g. AD5M Pro, exceed 15 min)
    static constexpr uint32_t kMpcTimeoutMs =
        3600000; // 60 min - MPC_CALIBRATE (a bed, or a hotend with fan breakpoints, exceeds 20 min)
    static constexpr uint32_t kProbingTimeoutMs =
        180000; // 3 min - PROBE_CALIBRATE, Z_ENDSTOP_CALIBRATE

    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;
    using BedMeshProgressCallback = std::function<void(int current, int total)>;
    using NoiseCheckCallback = std::function<void(float noise_level)>;
    using InputShaperConfigCallback = std::function<void(const InputShaperConfig&)>;
    using HeaterControlTypeCallback =
        helix::SharedCallback<void(const std::string& control_type, bool names_cooling_fan)>;
    using PIDProgressCallback = std::function<void(int sample, float tolerance)>;
    using PIDCalibrateCallback = std::function<void(float kp, float ki, float kd)>;

    /// Measured pressure advance (Klipper's K). One number is the whole result.
    using PACalibrateCallback = std::function<void(float k)>;
    /// Best-effort per-attempt progress: how many candidate measurements the
    /// firmware has reported so far, against how many a run typically makes,
    /// and the candidate K that attempt tried. `k_so_far` is <= 0 when the
    /// firmware reports an attempt without a value.
    using PAProgressCallback = std::function<void(int attempt, int expected, float k_so_far)>;

    /// Result struct for MPC calibration
    struct MPCResult {
        float block_heat_capacity = 0;
        float sensor_responsiveness = 0;
        float ambient_transfer = 0;
        std::string fan_ambient_transfer; // Comma-separated values like "0.12, 0.18, 0.25"
    };

    using MPCCalibrateCallback = std::function<void(const MPCResult&)>;
    using MPCProgressCallback =
        std::function<void(int phase, int total_phases, const std::string& description)>;
    /// (percent 0-100, current sweep frequency Hz). Fires off the LVGL thread.
    using BeltSweepProgressCallback = std::function<void(int percent, float freq_hz)>;
    /// Fires off the LVGL thread with the parsed curves.
    using BeltResponseCallback =
        std::function<void(const helix::calibration::BeltResponse& response)>;
    /// Stops listening and suppresses every later callback. Idempotent.
    using BeltRunCancel = helix::SharedCallback<void()>;
    using BeltHardwareCallback =
        std::function<void(const helix::calibration::BeltTensionHardware&)>;

    virtual ~IAdvancedAPI() = default;

    virtual const BedMeshProfile* get_active_bed_mesh() const = 0;

    virtual void update_bed_mesh(const json& bed_mesh_data) = 0;

    virtual std::vector<std::string> get_bed_mesh_profiles() const = 0;

    virtual bool has_bed_mesh() const = 0;

    virtual const BedMeshProfile* get_bed_mesh_profile(const std::string& profile_name) const = 0;

    virtual void get_excluded_objects(std::function<void(const std::set<std::string>&)> on_success,
                                      ErrorCallback on_error) = 0;

    virtual void
    get_available_objects(std::function<void(const std::vector<std::string>&)> on_success,
                          ErrorCallback on_error) = 0;

    /**
     * @brief What to send for a mesh calibration.
     *
     * The command is resolved by the caller through StandardMacros, so a printer
     * that ships its own sequence, a user who configured one in Settings, and a
     * plain BED_MESH_CALIBRATE all arrive here the same way.
     */
    struct BedMeshCommand {
        /// Resolved gcode. May be multi-line — Klipper's gcode.script accepts it.
        std::string script;

        /// The script prepares the printer itself, so probe_preparation must not
        /// prepend its own. True for a printer-shipped sequence: those are
        /// authored per machine, and the database's skip_if_macro_in cannot
        /// recognise them because they are scripts rather than macro names.
        bool self_prepares = false;

        /// A sequence helixscreen ships for this printer, so every command in it
        /// is meant to exist and an unknown one fails the calibration. Any other
        /// script may call something the printer does not define; that is logged,
        /// and the calibration is judged by what it stores.
        bool shipped = false;
    };

    virtual void start_bed_mesh_calibrate(const BedMeshCommand& command,
                                          BedMeshProgressCallback on_progress,
                                          SuccessCallback on_complete, ErrorCallback on_error,
                                          int expected_probes = 0, int probe_samples = 1) = 0;

    virtual void calculate_screws_tilt(helix::ScrewTiltCallback on_success,
                                       ErrorCallback on_error) = 0;

    virtual void run_qgl(SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void run_z_tilt_adjust(SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void start_resonance_test(char axis, helix::ShaperProgressCallback on_progress,
                                      helix::InputShaperCallback on_complete,
                                      ErrorCallback on_error) = 0;

    virtual void start_klippain_shaper_calibration(const std::string& axis,
                                                   SuccessCallback on_success,
                                                   ErrorCallback on_error) = 0;

    virtual void set_input_shaper(char axis, const std::string& shaper_type, double freq_hz,
                                  SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void measure_axes_noise(NoiseCheckCallback on_complete, ErrorCallback on_error) = 0;

    virtual void get_input_shaper_config(InputShaperConfigCallback on_success,
                                         ErrorCallback on_error) = 0;

    virtual void get_heater_pid_values(const std::string& heater, PIDCalibrateCallback on_complete,
                                       ErrorCallback on_error) = 0;

    virtual void get_heater_control_type(const std::string& heater,
                                         HeaterControlTypeCallback on_complete,
                                         ErrorCallback on_error) = 0;

    /// @param expected_ms How long the calibration is expected to take; the
    ///        waits for its result stretch to 1.5 times it when that exceeds
    ///        kPidTimeoutMs. 0 keeps kPidTimeoutMs.
    virtual void start_pid_calibrate(const std::string& heater, int target_temp,
                                     PIDCalibrateCallback on_complete, ErrorCallback on_error,
                                     PIDProgressCallback on_progress = nullptr,
                                     uint32_t expected_ms = 0) = 0;

    virtual void start_mpc_calibrate(const std::string& heater, int target_temp,
                                     int fan_breakpoints, MPCCalibrateCallback on_complete,
                                     ErrorCallback on_error,
                                     MPCProgressCallback on_progress = nullptr) = 0;

    /// Run one automatic pressure-advance calibration. `proc` carries the
    /// already-resolved command and console patterns (helix::pacal), so this
    /// layer stays firmware-agnostic: it sends, it watches, it reports.
    /// Returns a cancel handle that stops listening; no callback fires after
    /// it. The firmware still finishes the run it is in.
    virtual helix::SharedCallback<void()>
    start_pa_calibrate(const helix::pacal::Procedure& proc, PACalibrateCallback on_complete,
                       ErrorCallback on_error, PAProgressCallback on_progress = nullptr) = 0;

    virtual void get_machine_limits(helix::MachineLimitsCallback on_success,
                                    ErrorCallback on_error) = 0;

    virtual void set_machine_limits(const MachineLimits& limits, SuccessCallback on_success,
                                    ErrorCallback on_error) = 0;

    virtual void save_config(SuccessCallback on_success, ErrorCallback on_error) = 0;

    /// SAVE_CONFIG RESTART=0: write printer.cfg without restarting Klipper.
    /// Only for a firmware that takes the parameter, and only when every
    /// pending item is already live (helix::save_config::restart_required()).
    virtual void save_config_without_restart(SuccessCallback on_success,
                                             ErrorCallback on_error) = 0;

    /// configfile.save_config_pending_items: {section: {option: value}}, with
    /// null for a section staged for removal; an empty object when nothing is
    /// pending. A reply without the field gives null, which restart_required()
    /// reads as "restart".
    virtual void
    get_save_config_pending_items(helix::SharedCallback<void(const nlohmann::json&)> on_items,
                                  ErrorCallback on_error) = 0;

    /// @param suppress_auto_toast Maps to helix::rpc_error_policy::CallerIntent::silent
    ///        — opts out of the tracker's generic fallback toast, nothing more.
    virtual void execute_macro(const std::string& name,
                               const std::map<std::string, std::string>& params,
                               SuccessCallback on_success, ErrorCallback on_error,
                               uint32_t timeout_ms = 0, bool suppress_auto_toast = false) = 0;

    virtual std::vector<MacroInfo> get_user_macros(bool include_system = false) const = 0;

    virtual void detect_belt_hardware(BeltHardwareCallback on_complete, ErrorCallback on_error) = 0;

    /// TEST_RESONANCES AXIS=<axis_param> OUTPUT=resonances NAME=<output_name> SWEEPING_PERIOD=0.
    /// A window adds FREQ_START/FREQ_END (floored/ceiled to whole Hz) and scales
    /// progress against it. Completes on Klipper's "Resonances data written to" line; there is no
    /// overall deadline (the caller owns stall detection and cancels).
    /// `on_script_answered` fires when the printer answers the TEST_RESONANCES request (finished,
    /// refused, timed out or the connection dropped), even after the returned handle cancelled the
    /// run: it is how a caller learns the head is no longer sweeping.
    [[nodiscard]] virtual BeltRunCancel
    test_belt_resonance(const std::string& axis_param, const std::string& output_name,
                        BeltSweepProgressCallback on_progress, BeltResponseCallback on_complete,
                        ErrorCallback on_error,
                        std::optional<helix::calibration::BeltSweepWindow> window = std::nullopt,
                        std::function<void()> on_script_answered = nullptr) = 0;
};

/**
 * @brief Generic REST Endpoint and WLED Control API operations via Moonraker
 *
 * Mirrors MoonrakerRestAPI (include/moonraker_rest_api.h).
 */
class IRestAPI {
  public:
    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;
    using RestCallback = std::function<void(const RestResponse&)>;

    virtual ~IRestAPI() = default;

    virtual void call_rest_get(const std::string& endpoint, RestCallback on_complete) = 0;

    virtual void call_rest_post(const std::string& endpoint, const json& params,
                                RestCallback on_complete) = 0;

    virtual void wled_get_strips(RestCallback on_success, ErrorCallback on_error) = 0;

    virtual void wled_set_strip(const std::string& strip, const std::string& action, int brightness,
                                int preset, SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void get_server_config(RestCallback on_success, ErrorCallback on_error) = 0;
};

/// What one IFileRangeReader::read_at() came to.
enum class RangeReadStatus {
    Ok,               ///< `got` bytes arrived: all that were asked, or fewer at the end of the file
    End,              ///< the offset is at or past the end of the file
    RangeUnsupported, ///< the server answered with the whole file: it cannot seek
    Failed,           ///< an HTTP error, a malformed or inconsistent answer, or a lost connection
    Cancelled,        ///< cancel() was called
};

/**
 * @brief Reads bytes from anywhere in one file on the printer, over its own connection
 *
 * Every read is one or more HTTP byte-range requests, sent from the calling
 * thread and never through a shared HTTP lane, so a stalled server stalls only
 * this reader. Reads are serialized; cancel() may come from any thread and
 * makes the read in flight and every later one return Cancelled.
 */
class IFileRangeReader {
  public:
    struct Result {
        RangeReadStatus status = RangeReadStatus::Failed;
        size_t got = 0;
    };

    virtual ~IFileRangeReader() = default;

    /// Read @p len bytes at @p offset into @p dst. BLOCKING.
    virtual Result read_at(uint64_t offset, uint8_t* dst, size_t len) = 0;

    /// The file's size, known once a read has answered; 0 before.
    [[nodiscard]] virtual uint64_t size() const = 0;

    virtual void cancel() = 0;
};

/**
 * @brief HTTP File Transfer API operations via Moonraker
 *
 * Mirrors MoonrakerFileTransferAPI (include/moonraker_file_transfer_api.h).
 */
class ITransfersAPI {
  public:
    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;
    using StringCallback = helix::SharedCallback<void(const std::string&)>;
    using ProgressCallback = std::function<void(size_t current, size_t total)>;
    /// Set by the requester when it no longer wants the result: a request still
    /// queued is dropped unsent and reports an error instead.
    using CancelFlag = std::shared_ptr<const std::atomic<bool>>;
    /// Appended to download_file_to_path()'s destination while the file arrives.
    static constexpr std::string_view kPartialSuffix = ".part";

    virtual ~ITransfersAPI() = default;

    virtual void download_file(const std::string& root, const std::string& path,
                               StringCallback on_success, ErrorCallback on_error) = 0;

    virtual void download_file_partial(const std::string& root, const std::string& path,
                                       size_t max_bytes, StringCallback on_success,
                                       ErrorCallback on_error, CancelFlag cancelled = nullptr) = 0;

    /// Download only the LAST @p max_bytes of a file (HTTP suffix range).
    ///
    /// The head-range sibling above is for slicer preambles. Slicers that write
    /// their settings block as a footer put it here instead: on an OrcaSlicer
    /// file every `filament_colour` / `extruder_colour` key sits in the last
    /// ~21 KB of a 13 MB print, so a suffix range answers "what colours does
    /// this file use" for the price of one small request rather than a full
    /// download and parse.
    ///
    /// Returns fewer bytes than asked when the file is shorter; a server that
    /// ignores Range and sends the whole file still yields correct content.
    virtual void download_file_tail(const std::string& root, const std::string& path,
                                    size_t max_bytes, StringCallback on_success,
                                    ErrorCallback on_error) = 0;

    /// Download @p len bytes of a file starting at @p offset (HTTP byte range):
    /// how a ZIP entry is read out of an archive on the printer without
    /// fetching the archive.
    ///
    /// Hands on exactly the bytes from @p offset, fewer when the file ends
    /// first. A server that ignores Range and sends the whole file still
    /// yields the right bytes: the leading @p offset are skipped and the
    /// transfer stops once @p len have arrived.
    virtual void download_file_range(const std::string& root, const std::string& path,
                                     uint64_t offset, size_t len, StringCallback on_success,
                                     ErrorCallback on_error, CancelFlag cancelled = nullptr) = 0;

    /// Stream a file to @p dest_path. The bytes land in `<dest_path>.part` and
    /// are renamed to @p dest_path only once all of them have arrived; a
    /// failure, an error status or a cancel deletes the partial file, so
    /// @p dest_path is either the whole file or absent. Setting @p cancelled
    /// stops the transfer at the next chunk and reports an error.
    virtual void download_file_to_path(const std::string& root, const std::string& path,
                                       const std::string& dest_path, StringCallback on_success,
                                       ErrorCallback on_error,
                                       ProgressCallback on_progress = nullptr,
                                       CancelFlag cancelled = nullptr) = 0;

    /// Whether download_file_range() can fetch bytes from inside a file.
    virtual bool supports_range_reads() const {
        return true;
    }

    /// Whether download_file_to_path() can write a local copy. A transport with
    /// nowhere to keep one answers false, and callers skip the request.
    virtual bool supports_local_copies() const {
        return true;
    }

    /// Whether download_file_tail() can fetch a file's last bytes.
    virtual bool supports_tail_reads() const {
        return true;
    }

    /// A reader of @p path under @p root by byte ranges, opened without any
    /// network traffic. Null when this transport cannot read ranges on a
    /// connection of their own (no HTTP base URL, or an https server and a build
    /// without TLS).
    [[nodiscard]] virtual std::unique_ptr<IFileRangeReader>
    open_range_reader(const std::string& root, const std::string& path) {
        (void)root;
        (void)path;
        return nullptr;
    }

    virtual void download_thumbnail(const std::string& thumbnail_path,
                                    const std::string& cache_path, StringCallback on_success,
                                    ErrorCallback on_error) = 0;

    virtual void upload_file(const std::string& root, const std::string& path,
                             const std::string& content, SuccessCallback on_success,
                             ErrorCallback on_error) = 0;

    /// Which HTTP lane an in-memory upload takes: Fast for a few KB (config,
    /// macros), Bulk for anything up to megabytes, so it never queues
    /// small REST work behind it.
    enum class UploadLane { Fast, Bulk };

    virtual void upload_file_with_name(const std::string& root, const std::string& path,
                                       const std::string& filename, const std::string& content,
                                       SuccessCallback on_success, ErrorCallback on_error,
                                       UploadLane lane = UploadLane::Fast) = 0;

    virtual void upload_file_from_path(const std::string& root, const std::string& dest_path,
                                       const std::string& local_path, SuccessCallback on_success,
                                       ErrorCallback on_error,
                                       ProgressCallback on_progress = nullptr) = 0;
};

/**
 * @brief Spoolman API operations via Moonraker's server.spoolman.proxy
 *
 * Mirrors MoonrakerSpoolmanAPI (include/moonraker_spoolman_api.h).
 */
class ISpoolmanAPI {
  public:
    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;

    virtual ~ISpoolmanAPI() = default;

    virtual void
    get_spoolman_status(std::function<void(bool connected, int active_spool_id)> on_success,
                        ErrorCallback on_error, bool silent = false) = 0;

    virtual void get_spoolman_spools(helix::SpoolListCallback on_success,
                                     ErrorCallback on_error) = 0;

    virtual void get_spoolman_spool(int spool_id, helix::SpoolCallback on_success,
                                    ErrorCallback on_error, bool silent = false) = 0;

    /// The spool's record as Spoolman sends it, its filament and every extra field included,
    /// for a write that has to carry fields SpoolInfo does not hold.
    virtual void get_spoolman_spool_record(int spool_id,
                                           std::function<void(const nlohmann::json&)> on_success,
                                           ErrorCallback on_error) = 0;

    /// How many spools are of filament @p filament_id, archived ones included.
    virtual void count_spoolman_filament_spools(int filament_id,
                                                std::function<void(int)> on_success,
                                                ErrorCallback on_error) = 0;

    virtual void set_active_spool(int spool_id, SuccessCallback on_success,
                                  ErrorCallback on_error) = 0;

    virtual void
    get_spool_usage_history(int spool_id,
                            std::function<void(const std::vector<FilamentUsageRecord>&)> on_success,
                            ErrorCallback on_error) = 0;

    virtual void update_spoolman_spool_weight(int spool_id, double remaining_weight_g,
                                              SuccessCallback on_success,
                                              ErrorCallback on_error) = 0;

    virtual void update_spoolman_spool(int spool_id, const nlohmann::json& spool_data,
                                       SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void update_spoolman_filament(int filament_id, const nlohmann::json& filament_data,
                                          SuccessCallback on_success, ErrorCallback on_error) = 0;

    /// Set a numeric extra field on a filament. Spoolman rejects an extra key
    /// it has no field definition for, so the field is defined first (as a
    /// float named @p display_name) when it does not exist yet.
    virtual void set_spoolman_filament_extra_number(int filament_id, const std::string& key,
                                                    const std::string& display_name, double value,
                                                    SuccessCallback on_success,
                                                    ErrorCallback on_error) = 0;

    /// The ISO 4217 code Spoolman's prices are in; empty when Spoolman has none set.
    virtual void get_spoolman_currency(std::function<void(const std::string& currency)> on_success,
                                       ErrorCallback on_error) = 0;

    virtual void get_spoolman_vendors(helix::VendorListCallback on_success,
                                      ErrorCallback on_error) = 0;

    virtual void get_spoolman_filaments(helix::FilamentListCallback on_success,
                                        ErrorCallback on_error) = 0;

    virtual void get_spoolman_filaments(int vendor_id, helix::FilamentListCallback on_success,
                                        ErrorCallback on_error) = 0;

    virtual void create_spoolman_vendor(const nlohmann::json& vendor_data,
                                        helix::VendorCreateCallback on_success,
                                        ErrorCallback on_error) = 0;

    virtual void create_spoolman_filament(const nlohmann::json& filament_data,
                                          helix::FilamentCreateCallback on_success,
                                          ErrorCallback on_error) = 0;

    virtual void create_spoolman_spool(const nlohmann::json& spool_data,
                                       helix::SpoolCreateCallback on_success,
                                       ErrorCallback on_error) = 0;

    virtual void delete_spoolman_spool(int spool_id, SuccessCallback on_success,
                                       ErrorCallback on_error) = 0;

    virtual void delete_spoolman_vendor(int vendor_id, SuccessCallback on_success,
                                        ErrorCallback on_error) = 0;

    virtual void delete_spoolman_filament(int filament_id, SuccessCallback on_success,
                                          ErrorCallback on_error) = 0;

    /// Search SpoolmanDB for up to @p limit filaments matching @p query word by
    /// word. A server without the search route answers on_error with an error
    /// whose is_not_found() is true.
    virtual void search_spoolman_external_filaments(const std::string& query, int limit,
                                                    helix::ExternalFilamentListCallback on_success,
                                                    ErrorCallback on_error) = 0;

    /// Spoolman's own version string (GET /v1/info `version`), empty when it
    /// states none.
    virtual void get_spoolman_version(std::function<void(const std::string& version)> on_success,
                                      ErrorCallback on_error) = 0;

    /// The spool the tag with @p uid is linked to (GET /v1/spool?tag=), archived
    /// spools included when @p allow_archived; nullopt when none is. Spoolman
    /// 0.27.0 and later only: an older server ignores the filter.
    virtual void find_spoolman_spool_by_tag(const std::string& uid, bool allow_archived,
                                            std::function<void(std::optional<int>)> on_success,
                                            ErrorCallback on_error) = 0;

    /// Link the tag @p uid to @p spool_id (POST /v1/spool/{id}/tag). Spoolman
    /// refuses a UID another spool holds. 0.27.0 and later only.
    virtual void link_spoolman_spool_tag(int spool_id, const std::string& uid,
                                         SuccessCallback on_success, ErrorCallback on_error) = 0;

    /// Unlink the tag @p uid from @p spool_id (DELETE /v1/spool/{id}/tag/{uid}).
    /// 0.27.0 and later only.
    virtual void unlink_spoolman_spool_tag(int spool_id, const std::string& uid,
                                           SuccessCallback on_success, ErrorCallback on_error) = 0;
};

/**
 * @brief Timelapse & Webcam API operations via Moonraker
 *
 * Mirrors MoonrakerTimelapseAPI (include/moonraker_timelapse_api.h).
 */
class ITimelapseAPI {
  public:
    using SuccessCallback = helix::SharedCallback<void()>;
    using ErrorCallback = helix::SharedCallback<void(const MoonrakerError&)>;
    using TimelapseSettingsCallback = std::function<void(const TimelapseSettings&)>;
    using WebcamListCallback = std::function<void(const std::vector<WebcamInfo>&)>;
    using WebcamCallback = std::function<void(const WebcamInfo&)>;

    virtual ~ITimelapseAPI() = default;

    virtual void get_timelapse_settings(TimelapseSettingsCallback on_success,
                                        ErrorCallback on_error) = 0;

    virtual void set_timelapse_settings(const TimelapseSettings& settings,
                                        SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void set_timelapse_enabled(bool enabled, SuccessCallback on_success,
                                       ErrorCallback on_error) = 0;

    /// Set only the named settings, in one write: `{"mode", "hyperlapse"}`,
    /// `{"parkhead", "False"}`. A mode other than "layermacro" or "hyperlapse"
    /// is refused.
    virtual void
    set_timelapse_values(const std::vector<std::pair<std::string, std::string>>& values,
                         SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void render_timelapse(SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void save_timelapse_frames(SuccessCallback on_success, ErrorCallback on_error) = 0;

    virtual void get_last_frame_info(std::function<void(const LastFrameInfo&)> on_success,
                                     ErrorCallback on_error) = 0;

    virtual void get_webcam_list(WebcamListCallback on_success, ErrorCallback on_error) = 0;

    /// Add or update a webcam in Moonraker's registry: server.webcams.post_item. An item
    /// carrying a `uid` updates that entry (404 when it is gone) and keeps its name unless
    /// the item names one; otherwise the entry is matched by name. @p on_success gets the
    /// entry as Moonraker stored it, uid included.
    virtual void post_webcam(const nlohmann::json& item, WebcamCallback on_success,
                             ErrorCallback on_error) = 0;

    /// Remove @p cam from the registry: server.webcams.delete_item by its uid, or by its
    /// name when it has none.
    virtual void delete_webcam(const WebcamInfo& cam, SuccessCallback on_success,
                               ErrorCallback on_error) = 0;
};

} // namespace helix
