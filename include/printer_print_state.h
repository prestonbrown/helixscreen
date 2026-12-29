// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h" // SubjectLifetime
#include "gcode_pause_scan.h"
#include "height_layer_dwell.h"
#include "layer_line_z.h"
#include "layer_pause.h"
#include "print_eta_estimator.h"
#include "print_job_ref.h"
#include "print_lifecycle_state.h"
#include "subject_managed_panel.h"

#if defined(HELIX_PLATFORM_ESP32)
#include "esp_psram_thumbnail.h"
#endif

#include "core/subject.h"
#include "json_fwd.h"

#include <atomic>
#include <lvgl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

struct MoonrakerError; // NAMESPACE_OK: MoonrakerError itself is global (moonraker_error.h)

namespace helix {
enum class PrintJobState;
}
namespace helix {
enum class PrintOutcome;
}
namespace helix {
enum class PrintStartPhase;
}

namespace helix {

/**
 * @brief Manages print-related subjects for printer state
 *
 * Tracks print progress, state, timing, layers, and print start phases,
 * and publishes them as subjects for reactive UI updates during printing.
 *
 * @note This class manages only the subjects and their values. The enums
 *       (PrintJobState, PrintOutcome, PrintStartPhase) remain in printer_state.h
 *       as they are widely used across the codebase.
 */
class PrinterPrintState {
  public:
    PrinterPrintState();
    /// Defined in the .cpp so it cancels the preparing watchdog. CLAUDE.md
    /// threading rule 5: a raw lv_timer_t cancelled in a teardown path must also
    /// be cancelled in the destructor, or the timer stays armed on freed `this`
    /// when StaticPanelRegistry::destroy_all() runs before lv_deinit().
    ~PrinterPrintState();

    PrinterPrintState(const PrinterPrintState&) = delete;
    PrinterPrintState& operator=(const PrinterPrintState&) = delete;

    /**
     * @brief Initialize print subjects
     * @param register_xml If true, register subjects with LVGL XML system
     */
    void init_subjects(bool register_xml = true);

    /// Called by SubjectManager automatically.
    void deinit_subjects();

    /// Forget the printer this state described: the plain members that
    /// deinit_subjects() leaves alone. PrinterState::clear_printer_data() runs it.
    void clear_data() {
        estimated_print_time_ = 0;
        // A new session has applied no print_stats frame yet.
        print_stats_frames_ = 0;
        print_exception_frame_ = 0;
        // File-scoped slice geometry and the per-print Z cache behind the
        // Z-height layer derivation; reset_for_new_print() keeps them.
        layer_height_ = 0.0;
        first_layer_height_ = 0.0;
        last_gcode_z_mm_ = 0.0;
        have_gcode_z_ = false;
        print_clock_s_ = 0.0;
        height_layer_pending_ = {};
        layer_z_derived_ = false;
        has_real_layer_data_ = false;
        // A sticky printer capability, kept across prints but not across printers.
        printer_reports_layers_ = false;
        slicer_progress_ = 0.0;
        slicer_progress_active_ = false;
        file_progress_fraction_ = -1.0;
        reported_file_progress_ = -1.0;
        eta_estimator_.reset();
        eta_prep_end_ = {};
        sdcard_active_ = false;
        // print_stats.exception parses under Moonraker delta semantics: an absent
        // key leaves these unchanged, so a latched exception outlives every frame
        // that never mentions it.
        print_exception_id_ = -1;
        print_exception_code_ = -1;
        print_exception_message_.clear();
        print_exception_json_.clear();
        print_exception_runout_lane_ = -1;
        // A console error is evidence about this printer's next stop only.
        last_gcode_error_.clear();
        last_gcode_error_time_ = 0.0;
        // The job being prepared outlives reset_for_new_print() by design: it
        // covers the window before the printer reports the job.
        preparing_job_ = {};
        printer_side_pre_start_ = false;
        cancel_preparing_watchdog();
    }

    /**
     * @brief Update print state from Moonraker status JSON
     * @param status JSON object containing print_stats, virtual_sdcard data
     * @param whole_objects true when @p status is a printer.objects.subscribe
     *        response (the discovery replay or a subscription refresh), which
     *        carries every field of each object whether or not it changed, rather
     *        than a delta naming only the fields that did.
     */
    void update_from_status(const nlohmann::json& status, bool whole_objects = false);

    /// True if a Moonraker status object indicates an active (printing or paused) print.
    /// Pure: depends only on status["print_stats"]["state"]. Used by both the
    /// print_active subject update and the discovery-time idle gate so they agree.
    static bool status_indicates_active_print(const nlohmann::json& status);

    /**
     * @brief Reset UI state when starting a new print
     *
     * Clears progress, layers, and timing but preserves filename.
     */
    void reset_for_new_print();

    // Subject accessors

    /// Print progress as 0-100 percent, straight from Moonraker.
    /// Drives time estimates, which key off progress being 0 before a print.
    lv_subject_t* get_print_progress_subject() {
        return &print_progress_;
    }

    /// Progress for display: tracks print_progress_ until the print reaches a
    /// terminal state, then holds its final value (100 on completion) until the
    /// next print starts. Moonraker zeroes print_progress_ in the same batch as
    /// STANDBY, so a display bound to the raw value drops to 0 the instant a
    /// print finishes.
    lv_subject_t* get_print_progress_display_subject() {
        return &print_progress_display_;
    }

    /// print_progress_display_ rendered as "N%". Written by the same call that
    /// writes the int, so a bar and its label can never disagree.
    lv_subject_t* get_print_progress_text_subject() {
        return &print_progress_text_;
    }

    // Scheduled-pause markers (prestonbrown/helixscreen#1509)
    //
    // The pauses found in the active print's gcode, when a path already
    // reading that file scanned for them (see gcode_pause_scan.h for why each
    // pause carries two fractions). Absent by default: an external start
    // whose file was never fetched, a file over the 2D-streaming gate, or a
    // print begun during the setup wizard all simply have no list — never a
    // wrong one.

    /// Publish a scan result. It stays hidden unless the print's identity
    /// (get_effective_print_filename()) still equals @p source_filename, so a
    /// scan that finishes after a print switch can never paint the new print
    /// with the old file's pauses.
    void set_pause_scan(helix::gcode::PauseScanPtr scan, const std::string& source_filename);

    /// The collected pauses of the scanned file; empty when none were found.
    const std::vector<helix::gcode::ScheduledPause>& get_scheduled_pauses() const {
        static const std::vector<helix::gcode::ScheduledPause> kNone;
        return pause_scan_ ? pause_scan_->pauses : kNone;
    }

    /// Which axis the progress bar fills on for the scanned file; marker
    /// placement must use helix::gcode::display_fraction() with this axis.
    helix::gcode::ProgressAxis get_pause_marker_axis() const {
        return pause_scan_ ? pause_scan_->axis : helix::gcode::ProgressAxis::BytePosition;
    }

    /// True when the published scan belongs to the print now identified by
    /// get_effective_print_filename(). Every marker is gated on it.
    bool pause_scan_matches_current_file() const {
        return pause_scan_ && pause_source_filename_ == effective_print_filename_;
    }

    /// True when the scan carries pauses for the current print: the gate for
    /// the scanned-pause ticks.
    bool pause_markers_match_current_file() const {
        return pause_scan_ && !pause_scan_->pauses.empty() && pause_scan_matches_current_file();
    }

    /// Where the pause scheduled at runtime (see "Layer pause" below) sits on
    /// the progress bar: the fraction of the file's report of that layer, on
    /// get_pause_marker_axis(). nullopt when nothing is pending, the scan does
    /// not belong to this print, or the file never reports that layer: no
    /// tick, never a guessed one.
    std::optional<float> layer_pause_marker_fraction() const;

    /// Bumped whenever the pause list is published or cleared, or the runtime
    /// pause moves, so marker renderers can invalidate. The data itself is read
    /// via the accessors above; the subject only signals change.
    lv_subject_t* get_pause_markers_version_subject() {
        return &pause_markers_version_;
    }

    // Layer pause (prestonbrown/helixscreen#1703)
    //
    // A pause the user schedules into the running print through the printer's
    // own macros. helix::layer_pause owns the macros, their state and the
    // rules; this holds the per-print state and publishes it to the UI.

    /// The status object the schedule reads back from (layer_pause::
    /// state_object()); empty when the printer publishes none. Called on every
    /// discovery, so it also forgets the schedule: after a printer switch or a
    /// reconnect nothing known still applies, and the subscription's first
    /// frame reads the macro state back again.
    void set_layer_pause_state_object(std::string object);

    /// False when the current print's scanned file never reports @p layer, so
    /// a pause armed for it could not fire this print (the macros fire on an
    /// exact CURRENT_LAYER match) and would linger into the next. True when no
    /// scan belongs to this print: nothing to judge by.
    bool file_may_report_layer(int layer) const;

    /// Record a command this screen sent, so the schedule shows at once and
    /// stands in for read-back on printers that publish none.
    void note_layer_pause_next_layer(bool enable);
    void note_layer_pause_at_layer(int layer); ///< 0 = cancel

    /// The effective schedule, from read-back or from what was sent.
    helix::layer_pause::Schedule get_layer_pause_schedule() const {
        return layer_pause_.effective();
    }

    /// True once this print's slicer has reported a layer through
    /// print_stats.info: the only reports the macros fire on.
    bool slicer_reports_layers() const {
        return slicer_layers_reported_;
    }

    /// The last print_stats.info current/total layer, the numbers the macros
    /// compare against. Unlike print_layer_current, never a virtual_sdcard,
    /// gcode-echo or estimated value, whose numbering can differ.
    int slicer_current_layer() const {
        return slicer_current_layer_;
    }
    int slicer_total_layers() const {
        return slicer_total_layers_;
    }

    /// Integer helix::layer_pause::Availability for the scheduling UI.
    lv_subject_t* get_layer_pause_availability_subject() {
        return &layer_pause_availability_;
    }

    /// Integer: the layer the next scheduled pause lands on, 0 = none.
    lv_subject_t* get_layer_pause_layer_subject() {
        return &layer_pause_layer_;
    }

    /// Raw filename from Moonraker
    lv_subject_t* get_print_filename_subject() {
        return &print_filename_;
    }

    /// String state for UI display ("standby", "printing", etc.)
    lv_subject_t* get_print_state_subject() {
        return &print_state_;
    }

    /// Integer enum value for type-safe logic (PrintJobState)
    ///
    /// RAW_PRINT_STATE_OK: this IS the wire subject. Consumers asking a
    /// capability question want get_print_lifecycle_subject() instead - this one
    /// cannot express a start the app has committed to but the printer has not
    /// reported. Pair it with observe_print_state(), never the lifecycle
    /// factory: the two enums do not share numbering.
    lv_subject_t* get_print_state_enum_subject() {
        return &print_state_enum_;
    }

    /// The latched pause cause's code as a subject (-1 when none is latched), so a
    /// consumer sees a code that arrives in a later frame than the pause.
    lv_subject_t* get_print_exception_subject() {
        return &print_exception_;
    }

    /**
     * @brief Lifetime token for the "static" print subjects (e.g. print_state_enum).
     *
     * Production-wise these subjects live for the process, but tests call
     * `deinit_subjects()` / `init_subjects()` between cases. Cross-singleton
     * observers (e.g. AmsState's print-state observer) MUST pass this token to
     * `observe<int>(...)` — otherwise an ObserverGuard outliving a
     * `deinit_subjects()` cycle will UAF in `lv_observer_delete()` (subject
     * deinit already freed the observer node).
     */
    [[nodiscard]] SubjectLifetime get_static_subjects_lifetime() const {
        return subjects_.get_subjects_lifetime();
    }

    /// 1 when PRINTING or PAUSED, 0 otherwise
    lv_subject_t* get_print_active_subject() {
        return &print_active_;
    }

    /// Terminal outcome that persists (PrintOutcome)
    lv_subject_t* get_print_outcome_subject() {
        return &print_outcome_;
    }

    /// Combined: 1 when active AND not in start phase
    lv_subject_t* get_print_show_progress_subject() {
        return &print_show_progress_;
    }

    /// Clean display filename without path/prefix
    lv_subject_t* get_print_display_filename_subject() {
        return &print_display_filename_;
    }

    /// LVGL path to current print thumbnail
    lv_subject_t* get_print_thumbnail_path_subject() {
        return &print_thumbnail_path_;
    }

    /// 1 when the print has a thumbnail of its own, as has_own_thumbnail()
    /// decides; 0 for a file with none, or a start whose file is not known yet.
    /// Surfaces that must not pass the stand-in off as the print's model bind
    /// to this.
    lv_subject_t* get_print_has_thumbnail_subject() {
        return &print_has_thumbnail_;
    }

    /// Whether the print has a thumbnail of its own: @p path is a real image,
    /// not no_thumbnail_placeholder(), or one is held in PSRAM. Firmware keeps
    /// its image there and publishes only the placeholder as the path.
    static bool has_own_thumbnail(const char* path, bool psram_thumbnail);

#if defined(HELIX_PLATFORM_ESP32)
    /// Bumped every time the PSRAM thumbnail below is replaced. ESP32 has no
    /// disk thumbnail cache, so print_thumbnail_path_ stays empty there and
    /// consumers observe this counter instead, then pull the shared_ptr.
    lv_subject_t* get_print_psram_thumb_gen_subject() {
        return &print_psram_thumb_gen_;
    }

    /// Current print's PSRAM-resident thumbnail, or nullptr when none is
    /// loaded. UI thread only — the returned shared_ptr keeps the buffer alive
    /// for as long as a widget's image src points at its descriptor.
    [[nodiscard]] std::shared_ptr<helix::ui::EspPsramThumbnail> get_print_psram_thumbnail() const {
        return print_psram_thumbnail_;
    }
#endif

    /**
     * @brief Image the print-thumbnail subject carries when there is no thumbnail
     *
     * The subject is NEVER the empty string — not at init, and not for a file
     * with no thumbnail of its own. `""` reaches lv_image_set_src with a first
     * byte of 0x00, which lv_image_src_get_type() classifies as
     * LV_IMAGE_SRC_VARIABLE (lv_draw_image.c:211), so LVGL then dereferences the
     * one-byte literal as an lv_image_dsc_t. Publishing an explicit placeholder
     * removes that input, so no consumer needs its own guard against it.
     *
     * Re-exported as ActivePrintMediaManager::no_thumbnail_placeholder(), which
     * is the name the sole writer of this subject publishes it under.
     *
     * Resolved through helix::asset_component_uri() rather than spelled as a
     * literal: on firmware the bundle mounts at a configured root, so a raw
     * "A:assets/images/..." misses the mount and lv_image_set_src fails to open
     * it — LVGL then clears the widget. Identity on desktop (asset root ".").
     * The resolved string is cached on first call, which is safe because every
     * caller runs after helix::set_asset_root().
     */
    static const char* no_thumbnail_placeholder();

    /**
     * @brief Gcode filename the current thumbnail path was produced for
     *
     * Written by set_print_thumbnail() BEFORE the path subject is published, so an
     * observer of get_print_thumbnail_path_subject() can trust this describes the
     * path it is holding. Empty when no thumbnail identity has been set.
     */
    [[nodiscard]] const std::string& get_print_thumbnail_file() const {
        return print_thumbnail_file_;
    }

    /// Current layer number (0-based)
    lv_subject_t* get_print_layer_current_subject() {
        return &print_layer_current_;
    }

    /// Total layers from file metadata
    lv_subject_t* get_print_layer_total_subject() {
        return &print_layer_total_;
    }

    /// Elapsed print time in seconds (extrusion time only, from Moonraker print_duration)
    lv_subject_t* get_print_duration_subject() {
        return &print_duration_;
    }

    /// Wall-clock elapsed time in seconds (from Moonraker total_duration, includes prep)
    lv_subject_t* get_print_elapsed_subject() {
        return &print_elapsed_;
    }

    /// Estimated remaining time in seconds
    lv_subject_t* get_print_time_left_subject() {
        return &print_time_left_;
    }

    /// Filament used during current print (in mm, from Moonraker print_stats.filament_used)
    lv_subject_t* get_print_filament_used_subject() {
        return &print_filament_used_;
    }

    /**
     * @brief Per-extruder filament_used (mm, integer), 0-based.
     *
     * Populated from Klipper's per-object `extruder`/`extruder1`/`extruder2`/...
     * `filament_used` fields during status updates. Callers use the returned
     * subject to observe one tool's consumption independently of the aggregate
     * `print_stats.filament_used` stream.
     *
     * Map entries are **pre-populated** in `init_subjects()` for all indices
     * `0 .. kMaxExtruderScan-1`, so the map structure is frozen after init.
     * This eliminates the WebSocket-BG-thread vs UI-thread rehash race that
     * lazy emplace would expose (only subject values change during status
     * updates, and `lv_subject_set_int` is atomic for the int value).
     *
     * These subjects are still **dynamic** ([L077]): they are re-created on
     * `deinit_subjects()` / `init_subjects()` cycles. Observers MUST pass a
     * SubjectLifetime token and subscribe via `observe<int>(..., lifetime)`
     * — otherwise ObserverGuard dangles on reconnect.
     *
     * @param extruder_idx 0-based extruder index (0 = "extruder", 1 = "extruder1", ...)
     * @param[out] lifetime Token whose expiration signals subject death
     * @return Non-null subject pointer for `0 <= idx < kMaxExtruderScan` once
     *         `init_subjects()` has run; `nullptr` otherwise (lifetime untouched).
     */
    lv_subject_t* get_extruder_filament_used_subject(int extruder_idx, SubjectLifetime& lifetime);

    /// Maximum number of per-extruder filament subjects pre-populated at init.
    /// Klipper toolchanger setups max out well below this.
    static constexpr int kMaxExtruderScan = 16;

    /**
     * @brief Begin preparing a job, on the main thread
     *
     * The commit path: the user has chosen this job and work has started, but
     * the printer has not been handed it yet. Clears the previous job's
     * terminal state and raises the first pre-print phase.
     *
     * Synchronous by design. set_print_start_state() defers because it is
     * called from WebSocket callbacks; a button press is already on the main
     * thread, so the clear lands before anything can render a Preparing state
     * next to the finished job's numbers.
     */
    void begin_preparing(const PrintJobRef& job);

    /// Stop preparing. Every reason routes through here; see PreparingExit.
    void retire_preparing(PreparingExit reason);

    [[nodiscard]] bool has_preparing_job() const {
        return !preparing_job_.empty();
    }
    [[nodiscard]] const PrintJobRef& preparing_job() const {
        return preparing_job_;
    }

    /**
     * @brief A print start the printer announced on its console is live
     *
     * Such a start has no preparing job: another app sent it, and print_stats
     * reports no job until the file opens. Its pre-print phases are accepted
     * while this holds, as a preparing job's are. Set and cleared by
     * PrintStartCollector. Main thread only.
     *
     * Until print_stats reports the job, the print's identity is unknown: the
     * name print_stats still holds is the previous job's.
     */
    void set_printer_side_pre_start(bool live);
    [[nodiscard]] bool printer_side_pre_start() const {
        return printer_side_pre_start_;
    }

    /**
     * @brief The preparing job's start command is being sent to the printer
     *
     * From here retiring the job locally no longer stops it: only the printer
     * can. A firmware that runs its print-start sequence inside
     * SDCARD_PRINT_FILE keeps print_stats idle for the whole sequence, so the
     * printer can be working on the job long before it reports it
     * (prestonbrown/helixscreen#1890). No-op without a preparing job.
     */
    void note_preparing_start_sent();

    /// Records the .3mf plate (0: none) a print start of @p filename (its
    /// gcodes-relative path) names on printer @p printer_id. It stays pending
    /// with the preparing job, and becomes the job's record only when the
    /// printer confirms it took that job (reconcile_preparing()). A refused,
    /// cancelled or superseded start never does. Main thread only.
    void note_start_plate(const std::string& printer_id, const std::string& filename, int plate);

    /// The plate the confirmed last job HelixScreen started names, when that
    /// job was @p filename on printer @p printer_id; nullopt otherwise, or once
    /// any other job has started on the printer. Main thread only.
    [[nodiscard]] std::optional<int> confirmed_start_plate(const std::string& printer_id,
                                                           const std::string& filename) const;

    /// The printer id the start record keys on: the active printer's configured id.
    [[nodiscard]] static std::string start_record_printer_id();

    /// The start sent for the job armed at @p epoch answered: OK when
    /// @p accepted, else refused, which leaves the printer nothing to cancel.
    /// No-op once a different job is preparing.
    void note_preparing_start_answered(int epoch, bool accepted);

    /**
     * @brief Stop asked the printer to cancel this job's start
     *
     * Set by PrintControlButtons, which sends the cancel once the start has
     * answered or lost its answer: see hold_unanswered_start().
     */
    void note_preparing_cancel_requested() {
        preparing_cancel_requested_ = !preparing_job_.empty();
    }
    [[nodiscard]] bool preparing_cancel_requested() const {
        return preparing_cancel_requested_;
    }

    /**
     * @brief The start sent for the job armed at @p epoch failed with @p error
     *
     * The one rule every start site applies to a start error. A refusal
     * carries the printer's own answer: nothing is running, so the caller
     * fails the job. An RPC timeout says Klipper is still busy with the start:
     * a firmware that runs its print-start sequence inside SDCARD_PRINT_FILE
     * answers only once that sequence ends, which can outlast the RPC ceiling.
     * Such a start keeps its job, marked Unanswered so a Stop queues its cancel
     * behind it, until the printer reports the job (reconcile_preparing) or the
     * preparing watchdog retires it (prestonbrown/helixscreen#1898).
     *
     * A dropped connection is also what a start that never reached Moonraker
     * gets, so it holds the job only while a cancel is requested; otherwise
     * the start fails and says so.
     *
     * Returns true when it held the job; the caller then skips its failure
     * handling. False for a refusal, a dropped connection with no cancel
     * waiting, or once a different job is preparing.
     */
    bool hold_unanswered_start(int epoch, const MoonrakerError& error);

    [[nodiscard]] PreparingStart preparing_start() const {
        return static_cast<PreparingStart>(
            lv_subject_get_int(const_cast<lv_subject_t*>(&preparing_start_)));
    }
    /// Integer PreparingStart; see note_preparing_start_sent().
    lv_subject_t* get_preparing_start_subject() {
        return &preparing_start_;
    }

    /**
     * @brief Bumped each time a job starts preparing; 0 when none is
     *
     * Consumers that must adopt the new job's identity - the media manager
     * above all - observe this instead of relying on every start path
     * remembering to tell them. An epoch rather than a flag, so two
     * back-to-back prints of the SAME file are still distinguishable.
     */
    lv_subject_t* get_preparing_epoch_subject() {
        return &preparing_epoch_;
    }

    /**
     * @brief The UI-level print state as it was before the current one
     *
     * Published from the same place that computes the transition, so a consumer
     * can ask "what just happened?" without keeping a private previous-state
     * variable; private copies disagree at the edges.
     *
     * Only rewritten when the state actually changes - otherwise it collapses
     * to equal the current state and every consumer sees a self-transition.
     */
    lv_subject_t* get_print_lifecycle_prev_subject() {
        return &print_lifecycle_prev_;
    }

    /// Why the last preparing job ended. Meaningful once the epoch reads 0.
    [[nodiscard]] PreparingExit last_preparing_exit() const {
        return last_preparing_exit_;
    }

    /**
     * @brief The canonical name of the print currently being shown
     *
     * ONE answer to "which print is this", for every consumer. The media
     * manager and the print-status panel compare their answers, so a consumer
     * deriving its own from its own override members drops the thumbnail
     * silently on any divergence, with no retry (prestonbrown/helixscreen#1339).
     *
     * Differs from the raw `print_filename` subject when the printer is running
     * a copy this app rewrote before printing: print_stats reports the rewrite,
     * but Moonraker holds metadata and thumbnails only for the original, and
     * the original is what the user recognises.
     *
     * Written before `print_filename_` is published, so an observer of that
     * subject already sees the matching identity - the same ordering contract
     * set_print_thumbnail() documents.
     */
    [[nodiscard]] const std::string& get_effective_print_filename() const {
        return effective_print_filename_;
    }

    /**
     * @brief Name this print by something other than what print_stats reports
     *
     * The one case the printer cannot tell us about: a print WE prepared runs
     * from a rewritten copy. Set at commit from the preparing job, so the
     * identity is right before the printer reports anything at all.
     *
     * Resolved on store, because a caller may hand over the rewritten name
     * directly - Reprint replays whatever print_stats last said.
     */
    void set_print_identity_override(const std::string& name);

    /// Drop the override and re-derive from what the printer last reported.
    void clear_print_identity_override();

    /// What is overriding this print's reported name, or "" when nothing is.
    /// Distinct from get_effective_print_filename(), which is never empty once
    /// the printer has named a print.
    [[nodiscard]] const std::string& get_print_identity_override() const {
        return print_identity_override_;
    }

    /**
     * @brief Bumped whenever get_effective_print_filename() actually changes
     *
     * The identity can change WITHOUT the raw filename changing - an override
     * installed at commit, or released when a job is abandoned - so consumers
     * cannot rely on the print_filename subject to tell them to reconcile. An
     * int, so it needs no buffer and no XML binding.
     */
    lv_subject_t* get_print_identity_epoch_subject() {
        return &print_identity_epoch_;
    }

    /**
     * @brief Bumped by every print_stats frame that carries a state
     *
     * Before its first bump the print state subjects hold their boot default,
     * which says nothing about the printer. Bumped after the job state and the
     * lifecycle are published, so an observer reads the reported state.
     */
    lv_subject_t* get_print_state_report_seq_subject() {
        return &print_state_report_seq_;
    }

    /**
     * @brief The authoritative UI-level print state (PrintState enum)
     *
     * Derived from print_stats.state and the pre-print phase by
     * derive_print_state(). Consumers observe this instead of re-deriving
     * their own answer from the raw job-state enum.
     */
    lv_subject_t* get_print_lifecycle_subject() {
        return &print_lifecycle_;
    }

    /// This screen sent a Resume the printer has not finished. The lifecycle stays Paused until
    /// RESUME ends, and a command sent meanwhile queues behind it, into the running print.
    /// Main thread only.
    [[nodiscard]] bool resume_sent() const {
        return resume_sent_;
    }
    void set_resume_sent(bool sent) {
        resume_sent_ = sent;
    }

    /**
     * @brief Boolean form of job_holds_machine(), for XML bindings
     *
     * 1 whenever the lifecycle is Preparing, Printing or Paused. This is what
     * motion, jog and extrude controls bind to; `print_active` is the same
     * question asked of the wire, so it reads 0 for the whole of a host-side
     * pre-print block while the toolhead is homing and probing.
     *
     * C++ callers should prefer `job_holds_machine(lifecycle)` on the value they
     * already hold. The subject exists because XML cannot call a predicate.
     */
    lv_subject_t* get_job_holds_machine_subject() {
        return &job_holds_machine_;
    }

    /// True only while the printer has reported print_stats with no job and
    /// nothing holds the machine (no job, no spool latch, no firmware routine).
    /// False when nothing proves it: before the first print_stats frame, after
    /// a disconnect or a refused subscription, and after a printer switch.
    /// Readable from any thread (a worker pacing its requests).
    [[nodiscard]] bool idle_proven_any_thread() const {
        return idle_proven_.load(std::memory_order_relaxed);
    }

    /// Forget that the printer was reported idle, until its next print_stats frame.
    void mark_status_unproven();

    /**
     * @brief Whether anything may move the toolhead: a job holds the machine,
     *        spools lie on the bed (prestonbrown/helixscreen#1730), or the
     *        firmware runs a routine that moves it by itself
     *
     * What `moves_machine="true"` controls bind to. job_holds_machine keeps its
     * own meaning, "a print owns the machine", for the C++ readers that ask it.
     */
    lv_subject_t* get_machine_motion_blocked_subject() {
        return &machine_motion_blocked_;
    }
    /**
     * @brief Whether a jog the user asks for would ruin something: 1 while a print is
     *        Preparing or Printing, spools lie on the bed, or a firmware routine moves
     *        the head
     *
     * machine_motion_blocked without the pause: a paused print is when people jog the
     * head away to clear a clog. helix::user_jog_allowed() is the C++ reader.
     */
    lv_subject_t* get_user_jog_blocked_subject() {
        return &user_jog_blocked_;
    }
    /// True once a print_stats frame has been applied. Until then the job
    /// state subjects hold their STANDBY defaults, not what Klipper is doing.
    [[nodiscard]] bool print_stats_received() const {
        return print_stats_frames_ > 0;
    }
    lv_subject_t* get_spool_latch_subject() {
        return &spool_latch_;
    }

    /// What the firmware says the printer is busy with outside a print
    /// (include/firmware_activity.h). @p label is untranslated; nullptr is idle.
    /// @p holds_motion joins machine_motion_blocked. Main thread.
    void set_firmware_activity(const char* label, bool holds_motion);
    /// The untranslated name of the firmware activity that is moving the machine by
    /// itself, or nullptr when none is. Main thread.
    [[nodiscard]] const char* motion_holding_firmware_activity() const {
        return firmware_activity_holds_ ? firmware_activity_label_ : nullptr;
    }
    /// Re-renders the pre-translated banner text in the new language. Main thread.
    void on_language_changed();
    /// 1 while a firmware activity is shown: busy, and no job holds the
    /// machine (the print screens show a print's own steps).
    lv_subject_t* get_firmware_activity_shown_subject() {
        return &firmware_activity_shown_;
    }
    /// The shown activity's text, translated.
    lv_subject_t* get_firmware_activity_text_subject() {
        return &firmware_activity_text_;
    }

    /// Set or clear the spools-on-the-bed latch. @p extra_tokens are commands a
    /// running dry cycle needs past the send-layer allowlist. Main thread.
    void set_spool_latch(bool on, std::vector<std::string> extra_tokens = {});
    /// Readable from any thread: the send layer asks it.
    [[nodiscard]] bool spool_latch_active() const {
        return spool_latch_active_.load();
    }
    /// Commands that pass the latch beyond the allowlist: the running dry cycle's, plus
    /// the standalone dryers' (kept current on its own, whatever the latch was set to).
    [[nodiscard]] std::vector<std::string> spool_latch_extra_tokens() const {
        std::lock_guard<std::mutex> lock(spool_latch_mutex_);
        std::vector<std::string> all = spool_latch_tokens_;
        all.insert(all.end(), spool_latch_standalone_tokens_.begin(),
                   spool_latch_standalone_tokens_.end());
        return all;
    }
    /// The command tokens of the standalone dryers present now. They sit beside the
    /// printer, not on the bed, so they pass the latch while it is set. Main thread.
    void set_spool_latch_standalone_tokens(std::vector<std::string> tokens) {
        std::lock_guard<std::mutex> lock(spool_latch_mutex_);
        spool_latch_standalone_tokens_ = std::move(tokens);
    }

    /// Current PrintStartPhase enum value
    lv_subject_t* get_print_start_phase_subject() {
        return &print_start_phase_;
    }

    /// 1 while the job is held by a heater wait on the chamber: the nozzle
    /// and bed are at target and the wait goes on. Main thread only; any
    /// phase change other than to HEATING_CHAMBER clears it.
    lv_subject_t* get_print_start_chamber_wait_subject() {
        return &print_start_chamber_wait_;
    }
    void set_print_start_chamber_wait(bool waiting);

    /// Human-readable phase message
    lv_subject_t* get_print_start_message_subject() {
        return &print_start_message_;
    }

    /// Print start progress 0-100%
    lv_subject_t* get_print_start_progress_subject() {
        return &print_start_progress_;
    }

    /// 1 while print workflow executing, 0 otherwise
    lv_subject_t* get_print_in_progress_subject() {
        return &print_in_progress_;
    }

    /// Predicted pre-print time remaining (formatted string, e.g. "~2 min left")
    lv_subject_t* get_print_start_time_left_subject() {
        return &print_start_time_left_;
    }

    /// Predicted pre-print time remaining in seconds (for augmenting total remaining)
    lv_subject_t* get_preprint_remaining_subject() {
        return &preprint_remaining_;
    }

    /// Pre-print elapsed seconds (time since preparation started)
    lv_subject_t* get_preprint_elapsed_subject() {
        return &preprint_elapsed_;
    }

    /// Klipper display message (from M117 / display_status.message)
    lv_subject_t* get_display_message_subject() {
        return &display_message_;
    }

    /// True when the shown display message came from a subscription response
    /// rather than a live update: Klipper keeps an M117 until the job ends, so
    /// such text may have been set at any time before the screen connected.
    [[nodiscard]] bool display_message_from_snapshot() const {
        return display_message_from_snapshot_;
    }

    /// 1 when display_message is visible and is not the text already up when the
    /// current print start began (for the print start step list).
    lv_subject_t* get_preparing_message_visible_subject() {
        return &preparing_message_visible_;
    }

    /// 1 when display_message is non-empty, 0 when empty (for XML visibility binding)
    lv_subject_t* get_display_message_visible_subject() {
        return &display_message_visible_;
    }

    /// Klipper print_stats.message — typically populated on pause/error to describe
    /// the reason (e.g. "Filament Sensor filament_sensor: Runout Detected" or error
    /// strings). Empty for normal user-initiated PAUSE without a configured message.
    lv_subject_t* get_print_message_subject() {
        return &print_message_;
    }

    /// Why the print is paused, or why the last one was canceled or failed,
    /// when anything says; empty otherwise, and cleared on resume and when a
    /// new print starts. PrintStopReasonTracker decides it (print_stop_reason.h).
    lv_subject_t* get_print_stop_reason_subject() {
        return &print_stop_reason_;
    }

    /// 1 when print_stop_reason is non-empty (for XML visibility binding)
    lv_subject_t* get_print_stop_reason_visible_subject() {
        return &print_stop_reason_visible_;
    }

    /// Main thread only.
    void set_print_stop_reason(const std::string& reason);

    /// The newest `!!` line PrintStopReasonTracker saw, as
    /// gcode_error_reason_text(), and when (unix seconds). A print need not be
    /// stopped. Main thread only.
    void set_last_gcode_error(std::string text, double time) {
        last_gcode_error_ = std::move(text);
        last_gcode_error_time_ = time;
    }
    [[nodiscard]] const std::string& last_gcode_error() const {
        return last_gcode_error_;
    }
    [[nodiscard]] double last_gcode_error_time() const {
        return last_gcode_error_time_;
    }

    /// The latched structured pause cause's id (pause_cause::read), or -1 when
    /// none is latched. Main-thread only.
    [[nodiscard]] int get_print_exception_id() const {
        return print_exception_id_;
    }

    /// The latched pause cause's code, or -1 when absent.
    [[nodiscard]] int get_print_exception_code() const {
        return print_exception_code_;
    }

    /// The lane the latched pause cause names as run out of filament
    /// (pause_descriptor::PauseDescriptor::runout_lane), or -1. Main-thread only.
    [[nodiscard]] int get_pause_runout_lane() const {
        return print_exception_runout_lane_;
    }

    /// Drop the latched pause cause (id, code, message, reason, runout lane,
    /// subject).
    /// Main-thread only.
    void clear_print_exception();

    /// The latched pause cause's message — the human-readable pause reason. On
    /// the firmware that publishes one, print_stats.message is EMPTY on these
    /// pauses and the text lives here.
    [[nodiscard]] const std::string& get_print_exception_message() const {
        return print_exception_message_;
    }

    /// The latched descriptor exactly as the firmware sent it, as JSON text;
    /// empty when none is latched. Main-thread only.
    [[nodiscard]] const std::string& get_print_exception_json() const {
        return print_exception_json_;
    }

    /// The latched pause cause in a user's words (pause_descriptor's reason),
    /// empty when only the firmware's message describes it.
    [[nodiscard]] const std::string& get_print_exception_reason() const {
        return print_exception_reason_;
    }

    /// Power-loss recovery: the firmware reports a snapshot it validated itself
    /// (plr_backend owns which firmware and which key). Default 0, and stays 0
    /// on firmware without one. Main-thread only (updated by update_from_status).
    lv_subject_t* get_plr_snapshot_valid_subject() {
        return &plr_snapshot_valid_;
    }

    /// True when the validated-snapshot flag is set. See
    /// get_plr_snapshot_valid_subject().
    [[nodiscard]] bool is_plr_snapshot_valid() const {
        return lv_subject_get_int(const_cast<lv_subject_t*>(&plr_snapshot_valid_)) != 0;
    }

    /// The file a Power-Loss-Recovery restore would resume, as the status
    /// payload names it (plr_parse_recovery_file). Main-thread only.
    [[nodiscard]] const std::string& pl_recovery_file() const {
        return pl_recovery_file_;
    }

    /// Clear the cached Power-Loss-Recovery file path. Used on the disconnect
    /// edge alongside forcing plr_snapshot_valid back to 0, so a reconnect starts from
    /// a clean slate and re-derives both from the fresh status. Main-thread only.
    void clear_pl_recovery_file() {
        pl_recovery_file_.clear();
        plr_saved_file_.reset();
    }

    /// The firmware's saved recovery filename (plr_parse_saved_file): nullopt
    /// when it keeps none, empty when cleared. Main-thread only.
    [[nodiscard]] const std::optional<std::string>& plr_saved_file() const {
        return plr_saved_file_;
    }

    /// Whether the saved filename decides availability (plr_saved_file_gates_offer).
    [[nodiscard]] bool plr_saved_file_gates_offer() const {
        return plr_saved_file_gates_offer_;
    }

    /// Set from the discovery snapshot, alongside the resume-macro capability.
    void set_plr_saved_file_gates_offer(bool gates) {
        plr_saved_file_gates_offer_ = gates;
    }

    /// Discovery found a firmware that raises its own recovery prompt at boot
    /// (plr_firmware_prompts_recovery()). Set by PrinterState::set_hardware.
    [[nodiscard]] bool plr_firmware_prompts_recovery() const {
        return plr_firmware_prompts_recovery_;
    }

    void set_plr_firmware_prompts_recovery(bool prompts) {
        plr_firmware_prompts_recovery_ = prompts;
    }

    /// Where the printer's firmware keeps the job copy it resumes from
    /// (plr_job_copy_dir()), for mapping the copy print_stats names back to the
    /// job. Set by PrinterState::set_hardware.
    void set_plr_job_copy_dir(std::string dir) {
        plr_job_copy_dir_ = std::move(dir);
    }

    /// The active recovery probe's capability marker (plr_parse_power_loss_signal
    /// owns the key and the presence rule). 1 once a status payload has carried
    /// it; Moonraker's explicit null for a subscribed-but-unpopulated field does
    /// not count.
    /// Latches UP only (status arrives as deltas) and is reset by the offer
    /// controller on the disconnect edge. See docs/devel/POWER_LOSS_RECOVERY.md.
    lv_subject_t* get_plr_power_loss_signal_subject() {
        return &plr_power_loss_signal_;
    }

    /// True when print_stats.power_loss has been seen. See
    /// get_plr_power_loss_signal_subject().
    [[nodiscard]] bool is_plr_power_loss_signal() const {
        return lv_subject_get_int(const_cast<lv_subject_t*>(&plr_power_loss_signal_)) != 0;
    }

    /// PLR passive-backend capability: discovery found a resume macro the PLR
    /// module knows (plr_backend owns which firmwares carry one; the macro is
    /// what makes the backend's interrupted flag ours to act on). Set from the
    /// discovery snapshot by PrinterState::set_hardware; the offer controller
    /// resets it on the disconnect edge. See docs/devel/POWER_LOSS_RECOVERY.md.
    lv_subject_t* get_plr_resume_macro_subject() {
        return &plr_resume_macro_;
    }

    /// True when the recovery resume macro was discovered. See
    /// get_plr_resume_macro_subject().
    [[nodiscard]] bool is_plr_resume_macro_present() const {
        return lv_subject_get_int(const_cast<lv_subject_t*>(&plr_resume_macro_)) != 0;
    }

    /// Set/clear the resume-macro capability from the discovery snapshot.
    /// In-place subject write, matching the capability markers in
    /// update_from_status.
    void set_plr_resume_macro_present(bool capable) {
        lv_subject_set_int(&plr_resume_macro_, capable ? 1 : 0);
    }

    /// PLR passive-backend availability: the interrupted flag the backend's
    /// firmware maintains across boots (plr_parse_interrupted_flag owns the
    /// key and the boolean-only rule). True at boot after power loss AND
    /// during every normal print (the offer's idle gate scopes it); frames
    /// without the key leave it unchanged (Moonraker sends deltas).
    /// Main-thread only for reads.
    lv_subject_t* get_plr_interrupted_flag_subject() {
        return &plr_interrupted_flag_;
    }

    /// Whether the firmware that prompts its own recovery saves its record
    /// (plr_parse_firmware_restore_switch): 1, the default, or 0. Frames
    /// without save_variables leave it; the offer controller resets it on
    /// the disconnect edge.
    lv_subject_t* get_plr_firmware_restore_saving_subject() {
        return &plr_firmware_restore_saving_;
    }

    /// True when the interrupted flag arrived as a boolean true. See
    /// get_plr_interrupted_flag_subject().
    [[nodiscard]] bool is_plr_interrupted_flag() const {
        return lv_subject_get_int(const_cast<lv_subject_t*>(&plr_interrupted_flag_)) != 0;
    }

    // Setters

    void set_print_outcome(PrintOutcome outcome);

    /**
     * @brief Set the current print's thumbnail, tagged with the file it is for
     *
     * Main thread only — publishing the path fires observers synchronously.
     *
     * @param for_file Gcode filename this path was produced for ("" to clear identity)
     * @param path LVGL-compatible path (e.g., "A:/tmp/thumbnail_xxx.bin"), "" to clear
     */
    void set_print_thumbnail(const std::string& for_file, const std::string& path);

#if defined(HELIX_PLATFORM_ESP32)
    /**
     * @brief Install the current print's PSRAM-resident thumbnail
     *
     * MAIN THREAD ONLY. Two reasons, both hard: the subject bump notifies
     * observers that call LVGL widget APIs, and replacing the shared_ptr can
     * drop the last reference to the previous thumbnail, whose destructor
     * calls lv_image_cache_drop(). Background callers must marshal via
     * tok.defer()/queue_update() first.
     *
     * @param thumb New thumbnail (may be nullptr to clear)
     */
    void set_print_psram_thumbnail(std::shared_ptr<helix::ui::EspPsramThumbnail> thumb);
#endif

    void set_print_display_filename(const std::string& name);

    /// Total layer count from file metadata.
    void set_print_layer_total(int total);

    /**
     * @brief Set slice layer heights from file metadata (for Z-height derivation)
     *
     * Thread-safe: marshals via helix::ui::queue_update() because the metadata
     * callback runs on a background/HttpExecutor thread, while update_from_status
     * reads these members on the main thread. When first_layer_height <= 0 it
     * falls back to layer_height.
     *
     * @param layer_height Slice per-layer height in mm
     * @param first_layer_height Slice first-layer height in mm (may differ)
     */
    void set_print_layer_heights(double layer_height, double first_layer_height);

    /**
     * @brief Set the materials the active print extrudes, from its file metadata
     *
     * Thread-safe like set_print_layer_heights(). Empty means not known. Like the
     * layer heights they belong to the file, so a same-file reprint keeps them.
     */
    void set_print_materials(std::vector<std::string> materials);

    /// The materials the active print extrudes; empty when not known. Main thread.
    [[nodiscard]] const std::vector<std::string>& print_materials() const {
        return print_materials_;
    }

    /**
     * @brief Set current layer number (gcode response fallback)
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     * Called from gcode response parser when print_stats.info doesn't fire.
     *
     * @param layer Current layer number
     */
    void set_print_layer_current(int layer);

    /**
     * @brief Check if real layer data has been received from slicer/Moonraker.
     * When false, layer count is estimated from print progress.
     */
    bool has_real_layer_data() const {
        return has_real_layer_data_;
    }

    /**
     * @brief Is the displayed current layer trustworthy (not a progress guess)?
     *
     * True when the layer came from a real slicer/Moonraker field
     * (has_real_layer_data_) OR from the Z-height derivation, which tracks actual
     * commanded geometry and matches Mainsail. False only when the value is the
     * byte/time progress-fraction estimate (which drifts high early in a print).
     * The print-status label uses this to decide whether to prefix "~".
     * Distinct from has_real_layer_data() on purpose: Z-derived layers are
     * accurate for display but must NOT satisfy has_real_layer_data() (that flag
     * gates pre-print completion — see printer_reports_layers_).
     */
    bool layer_is_accurate() const {
        return has_real_layer_data_ || layer_z_derived_;
    }

    /// The Z height the layer line shows next to @p layer, in centimillimeters
    /// (0 = none): @p live_z_centimm while printing, else @p layer's height from
    /// the slice geometry, never where the head parked (#2055). Main thread.
    [[nodiscard]] int layer_line_z_centimm(int layer, int live_z_centimm) const {
        return helix::layer_line_z_centimm(get_print_lifecycle() == PrintState::Printing,
                                           live_z_centimm, layer, first_layer_height_,
                                           layer_height_);
    }

    /**
     * @brief Sticky: has this printer EVER reported a real layer field this session?
     *
     * True once any of print_stats.info.current_layer, print_stats.info.total_layer,
     * or virtual_sdcard.layer has been observed at least once. NOT reset between
     * prints (printer capability, not per-print state). Used by the pre-print
     * completion gate to choose the real-first-layer path vs the print_duration
     * fallback without racing reset_for_new_print(). See printer_reports_layers_.
     */
    bool printer_reports_layers() const {
        return printer_reports_layers_;
    }

    /**
     * @brief True when Klipper's virtual_sdcard is actively playing back gcode.
     *
     * Distinct from PrintJobState — `state=="paused"` can coexist with
     * `is_active==false` (e.g. Snapmaker U1 dirty-bed exception, level-2
     * aborts, or anything that calls SDCARD_RESET_FILE without first
     * cancelling). In that "paused but inactive" state a plain RESUME is a
     * no-op: pause_resume.resume() runs the macro chain but has no SD
     * context to resume, so the print is effectively terminated.
     *
     * Backends use this to detect dirty-bed/abort scenarios in
     * prepare_for_resume and surface a "Restart from beginning?" UX instead
     * of firing a useless RESUME.
     *
     * Main-thread only (updated by update_from_status from the notification
     * pump). Default false until the first status update.
     */
    bool is_sdcard_active() const {
        return sdcard_active_;
    }

    /**
     * @brief Set print start phase and update message/progress
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     *
     * @param phase Current PrintStartPhase
     * @param message Human-readable message (e.g., "Heating Nozzle...")
     * @param progress Estimated progress 0-100%
     */
    void set_print_start_state(PrintStartPhase phase, const char* message, int progress);

    /**
     * @brief Reset print start to IDLE
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     */
    void reset_print_start_state();

    /**
     * @brief Set the print-in-progress flag (UI workflow state)
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     */
    void set_print_in_progress(bool in_progress);

    /**
     * @brief Set predicted pre-print time remaining string
     *
     * Main-thread only (called from LVGL timer).
     * @param text Formatted string (e.g., "~2 min left") or empty to clear
     */
    void set_print_start_time_left(const char* text);

    void clear_print_start_time_left();

    /**
     * @brief Set pre-print remaining seconds (for total remaining augmentation)
     *
     * Main-thread only (called from LVGL timer).
     */
    void set_preprint_remaining_seconds(int seconds);

    /**
     * @brief Set pre-print elapsed seconds (for elapsed display during preparation)
     *
     * Main-thread only (called from LVGL timer).
     */
    void set_preprint_elapsed_seconds(int seconds);

    /**
     * @brief Set slicer's estimated total print time (from file metadata)
     *
     * Used as a fallback for remaining time when print_duration is still 0.
     * @param seconds Slicer's estimated total print time in seconds
     */
    void set_estimated_print_time(int seconds);

    /**
     * @brief Get slicer's estimated total print time
     * @return Estimated print time in seconds, or 0 if not set
     */
    int get_estimated_print_time() const;

    /**
     * @brief Set the share of the job's work that excluded objects account for
     *
     * The remaining-time estimate takes it out of the slicer's estimate and of
     * the rate observed before the exclusion. Main-thread only.
     * @param share 0 to 1, from PrinterExcludedObjectsState::excluded_work_share()
     */
    void set_excluded_work_share(double share) {
        excluded_work_share_ = share;
    }

    // State queries

    /**
     * @brief Get current print job state as enum
     * @return Current PrintJobState
     *
     * RAW_PRINT_STATE_OK: this IS the wire accessor; get_print_lifecycle() is
     * the derived one.
     */
    PrintJobState get_print_job_state() const;

    /**
     * @brief When the current pause began, as the LVGL tick its status frame arrived.
     *
     * print_stats is never held back for coalescing, so a live frame arrives within
     * one Moonraker hop of the sample it carries. nullopt while not paused, and for
     * a pause first seen in a replayed snapshot, whose age is unknown. Main thread only.
     */
    [[nodiscard]] std::optional<uint32_t> pause_sample_tick() const {
        return pause_sample_tick_;
    }
    void set_pause_sample_tick(std::optional<uint32_t> tick) {
        pause_sample_tick_ = tick;
    }

    /**
     * @brief Get the derived print lifecycle
     *
     * The typed counterpart to get_print_job_state(), and the ONLY way call
     * sites should read `print_lifecycle`. Reading the subject by hand means
     * hand-casting the subject's int, and because
     * lv_subject_get_int() returns int that cast compiles against whichever
     * subject you happened to name - so pairing it with the raw
     * print_state_enum subject is silent, and the two enums do NOT share
     * numbering past index 0:
     *
     *     PrintJobState  STANDBY=0 PRINTING=1 PAUSED=2 COMPLETE=3 ...
     *     PrintState     Idle=0    Preparing=1 Printing=2 Paused=3 ...
     *
     * so a COMPLETE job reads back as Paused and a PRINTING one as Preparing,
     * and nothing but a test shows it. This accessor removes the cast, and with
     * it the opportunity.
     */
    [[nodiscard]] PrintState get_print_lifecycle() const;

    /// The lifecycle before the current one: get_print_lifecycle_prev_subject(), typed.
    [[nodiscard]] PrintState get_print_lifecycle_prev() const;

    [[nodiscard]] bool can_start_new_print() const;

    /// True while the UI print-start workflow runs (preparation), not while printing.
    [[nodiscard]] bool is_print_in_progress() const;

    [[nodiscard]] bool is_in_print_start() const;

    /// Recompute and publish print_lifecycle from job state + pre-print phase.
    void publish_lifecycle_state();

    /**
     * @brief Settle a live preparing job against what the printer reports
     *
     * Idempotent, and called from both the job-state and filename parse points
     * because either can arrive first. Only a PRINTING report settles anything:
     * the previous job going terminal while ours prepares is the whole reason
     * this exists, so it must leave the claim intact.
     */
    void reconcile_preparing();

  private:
    /// Republishes print_has_thumbnail from the path and the PSRAM image.
    void update_has_thumbnail();

    /// What a HelixScreen start named, for note_start_plate(). Main thread only.
    struct StartRecord {
        std::string printer_id;
        std::string filename;
        int plate = 0;
        int epoch = 0; ///< the preparing epoch it was sent under
    };
    bool resume_sent_ = false;
    std::optional<StartRecord> pending_start_;   ///< sent, not yet confirmed. Main thread only
    std::optional<StartRecord> confirmed_start_; ///< the printer's last job, ours. Main thread only
    std::optional<uint32_t> pause_sample_tick_;  ///< pause_sample_tick(). Main thread only
    friend class PrinterPrintStateTestAccess;

    /**
     * @brief Update print_show_progress_ combined subject
     *
     * Sets print_show_progress_ to 1 only when print_active==1 AND print_start_phase==IDLE.
     */
    void update_print_show_progress();

    /**
     * @brief Update display_message_visible_ derived subject
     *
     * Visible whenever display_message is non-empty, including during pre-print:
     * PRINT_START macros are where most M117 traffic originates, and the
     * collector's phase label lives in a separate subject (print_start_message),
     * so there is nothing here to duplicate.
     */
    void update_display_message_visible();

    /// Write print_progress_display_ and print_progress_text_ together. The sole
    /// writer of both, so the int and its rendered string cannot drift apart.
    /// No-ops while progress_frozen_ is set.
    void publish_progress_display(int percent);

    /// Take a candidate percentage from a status payload and decide whether it
    /// becomes the print's progress. The sole writer of print_progress_, so the
    /// clamp, the terminal-state ratchet and the paused hold are stated once and
    /// every source is judged by the same rules.
    void commit_progress(int percent);

    /// Which kind of source wrote the value currently in print_layer_current_.
    /// Echo is the gcode-response path (SET_PRINT_STATS_INFO / ;LAYER:N),
    /// Reported is a status field (print_stats.info / virtual_sdcard.layer),
    /// Estimate is a fabricated tier (progress fraction / Z-height).
    enum class LayerSource { Estimate, Echo, Reported };

    /// Take a candidate current-layer value from any source (print_stats.info,
    /// virtual_sdcard.layer, the gcode fallback setter, or the estimate tiers)
    /// and decide whether it becomes the layer. The sole writer of
    /// print_layer_current_ besides reset_for_new_print(), so the lag rule is
    /// stated once: a status value never lowers a value the gcode echo just
    /// reported while a print is active, because a status frame generated
    /// before the newest echo can carry an older number (the layer bouncing
    /// 1 -> 0 -> 1 at print start, which downstream consumers read as a new
    /// print). Echo writes are always accepted (sequential one-object-at-a-time
    /// prints restart ;LAYER:N per object), and a status decrease against a
    /// status-sourced value stands. Estimates never latch real provenance, so
    /// the first real value supersedes an estimate even when it is lower.
    void apply_layer_current(int layer, LayerSource kind, const char* source);

    /// Which layer fields this status frame's print_stats.info carried. Within
    /// one frame the slicer's info outranks virtual_sdcard's layer fields.
    struct InfoLayerFields {
        bool current = false;
        bool total = false;
    };

    /// print_stats.print_duration and total_duration of one frame, in seconds.
    struct PrintDurations {
        std::optional<double> print_s;
        std::optional<double> total_s;
    };

    // The steps of update_from_status(), which calls them in the order its
    // comments explain. Each reads only its own part of the status frame.
    void apply_print_stats(const nlohmann::json& status, const nlohmann::json& stats,
                           InfoLayerFields& from_info);
    [[nodiscard]] static PrintDurations read_print_durations(const nlohmann::json& stats);
    void apply_print_durations(const PrintDurations& durations);
    /// Returns whether the frame carried print_stats.message at all.
    bool apply_print_message(const nlohmann::json& stats);
    /// Returns whether a printer-announced start should relearn its identity.
    bool apply_print_job_state(const nlohmann::json& status, const nlohmann::json& stats,
                               bool frame_has_exception, bool frame_has_message);
    void apply_print_filename(const nlohmann::json& stats, bool identity_follows_job);
    void apply_pause_cause(const nlohmann::json& stats, bool frame_has_exception);
    [[nodiscard]] InfoLayerFields apply_info_layers(const nlohmann::json& stats);
    void apply_print_counters(const nlohmann::json& stats, const PrintDurations& durations);
    /// The remaining-time inputs as this print's subjects stand now.
    [[nodiscard]] PrintEtaInputs eta_inputs();
    void apply_display_status(const nlohmann::json& status, bool whole_objects);
    void note_display_progress(double progress);
    void apply_extruder_filament_used(const nlohmann::json& status);
    void cache_gcode_z(const nlohmann::json& status);
    void apply_virtual_sdcard(const nlohmann::json& status, InfoLayerFields from_info);
    void estimate_layer_from_progress(int file_progress_pct);
    void apply_plr_interrupted(const nlohmann::json& status);
    void derive_layer_from_z();
    void apply_layer_pause_object(const nlohmann::json& status);

    /// A layer number a status field reported (print_stats.info or
    /// virtual_sdcard): real data for this print, and proof the printer
    /// reports layers at all.
    void note_reported_layer(int layer, const char* source);
    void note_reported_layer_total(int total, const char* source);

    /// Hold the current display progress until the next print starts. Called on
    /// the transition into COMPLETE/CANCELLED/ERROR; completion pins 100 first.
    void freeze_progress_display(bool complete);

    /// Resume tracking print_progress_ and reset the display to 0.
    void unfreeze_progress_display();

    /**
     * @brief Internal setter for print-in-progress flag
     *
     * Called on the main thread from set_print_in_progress().
     */
    void set_print_in_progress_internal(bool in_progress);

    SubjectManager subjects_;
    bool subjects_initialized_ = false;

    /// Generation guard for the setters that defer their subject writes to the
    /// main thread. Invalidated by `deinit_subjects()` and by destruction, so a
    /// callback still sitting in the UpdateQueue when the subjects go away is
    /// dropped instead of notifying a freed observer list (#1165, #1146).
    /// Distinct from the SubjectLifetime death signal handed to observers,
    /// which carries no deferral machinery.
    AsyncLifetimeGuard async_lifetime_;

    // Print progress subjects
    helix::Subject print_progress_{};         // Integer 0-100
    helix::Subject print_progress_display_{}; // Integer 0-100, frozen after completion
    helix::Subject print_progress_text_{};    // String: print_progress_display_ as "N%"

    // Scheduled-pause markers: pauses and layer marks collected from the
    // active print's gcode by whichever path parsed the file. All writes happen
    // on the main thread (publish from the viewer load callback, clear from
    // reset_for_new_print()), so the vectors need no lock.
    helix::gcode::PauseScanPtr pause_scan_; // shared with the viewer; null = no scan
    std::string pause_source_filename_;
    helix::Subject pause_markers_version_{}; // Integer: bumped on publish/clear/move

    // Layer pause: main thread only, like the status frames that feed it.
    helix::layer_pause::Tracker layer_pause_;
    std::string layer_pause_state_object_;
    bool slicer_layers_reported_{false};        // per-print
    int slicer_current_layer_{0};               // per-print, print_stats.info only
    int slicer_total_layers_{0};                // per-print, print_stats.info only
    bool layer_pause_seen_paused_{false};       // edge detector for Tracker::on_paused
    helix::Subject layer_pause_availability_{}; // Integer: layer_pause::Availability
    helix::Subject layer_pause_layer_{};        // Integer: pending layer, 0 = none
    void refresh_layer_pause();
    void bump_pause_markers_version();
    helix::Subject print_filename_{};         // String buffer
    helix::Subject print_state_{};            // String buffer (for UI display)
    helix::Subject print_state_enum_{};       // Integer: PrintJobState enum
    helix::Subject print_exception_{};        // Integer: print_stats.exception code, -1 = none
    helix::Subject print_active_{};           // Integer: 1 when PRINTING/PAUSED
    helix::Subject print_outcome_{};          // Integer: PrintOutcome enum
    helix::Subject print_show_progress_{};    // Integer: 1 when active AND not starting
    helix::Subject print_display_filename_{}; // String: clean filename
    helix::Subject print_thumbnail_path_{};   // String: LVGL thumbnail path
    helix::Subject print_has_thumbnail_{};    // Integer: 1 unless the path is the placeholder

#if defined(HELIX_PLATFORM_ESP32)
    // ESP32 thumbnail route: no disk cache on this platform, so
    // the image lives in PSRAM behind a shared_ptr instead of at a path. The
    // counter subject is what UI code observes; the pointer is what it reads.
    helix::Subject print_psram_thumb_gen_{}; // Integer: bumped on every install
    std::shared_ptr<helix::ui::EspPsramThumbnail> print_psram_thumbnail_;
#endif

    // Layer tracking subjects
    helix::Subject print_layer_current_{}; // Current layer (0-based)
    helix::Subject print_layer_total_{};   // Total layers

    // Slice geometry from file metadata, used for Z-height layer derivation when
    // the slicer never reports a layer number (no print_stats.info.current_layer,
    // no virtual_sdcard.layer). These belong to the FILE, not the session: like
    // print_layer_total_ they survive reset_for_new_print() so same-file reprints
    // (whose metadata callback won't re-fire) keep working.
    double layer_height_ = 0.0;                // slice layer height (mm)
    double first_layer_height_ = 0.0;          // slice first-layer height (mm)
    std::vector<std::string> print_materials_; // active file's extruded materials
    // Last commanded Z (mm) from gcode_move.gcode_position, cached each status
    // update so the Z-derivation can run on any update (even one that only
    // carries virtual_sdcard). Reset per-print (motion belongs to the print).
    double last_gcode_z_mm_ = 0.0;
    bool have_gcode_z_ = false;
    // print_stats.print_duration unrounded: the clock the Z-derived layer's
    // dwell runs on. It is the printer's own print time, so it stands still
    // while paused (a pause park never becomes a layer) and follows the mock's
    // --sim-speed. Reset per-print.
    double print_clock_s_ = 0.0;
    // A Z-derived layer waiting out kHeightLayerDwellSeconds. Reset per-print.
    HeightLayerPending height_layer_pending_;

    // Print time tracking subjects (in seconds)
    helix::Subject print_duration_{};      // Extrusion-only elapsed time (Moonraker print_duration)
    helix::Subject print_elapsed_{};       // Wall-clock elapsed time (Moonraker total_duration)
    helix::Subject print_time_left_{};     // Estimated remaining
    helix::Subject print_filament_used_{}; // Filament used in mm (from Moonraker print_stats)

    // Per-extruder filament_used (mm) — heap-allocated for stable pointers.
    // Map entries are pre-populated by init_subjects() for indices 0..kMaxExtruderScan-1,
    // freezing the map structure so the WebSocket background thread cannot trigger
    // a rehash while a UI-thread caller is reading. Only the int value inside
    // each subject is mutated during status updates (atomic via lv_subject_set_int).
    // See [L077] for the lifetime-token discipline required when observing
    // these dynamic subjects.
    struct ExtruderFilamentInfo {
        std::unique_ptr<helix::Subject> subject; ///< int: mm consumed on this extruder
        SubjectLifetime lifetime;                ///< shared_ptr<bool>: true while subject alive
    };
    std::unordered_map<int, ExtruderFilamentInfo> extruder_filament_used_;

    /// Create the per-extruder filament_used entry for idx. Called only from
    /// init_subjects() to pre-populate the map — NEVER from update_from_status
    /// or the accessor, because emplace from the WebSocket background thread
    /// could race with UI-thread reads via rehash invalidation.
    void create_extruder_filament_entry(int extruder_idx);

    // Print start progress subjects
    helix::Subject print_start_phase_{};    // Integer: PrintStartPhase enum
    helix::Subject print_lifecycle_{};      // Integer: PrintState enum (derived)
    helix::Subject print_lifecycle_prev_{}; // Integer: PrintState enum, value before the current
    helix::Subject job_holds_machine_{};    // Integer 0/1: job_holds_machine(print_lifecycle)
    // print_stats has arrived since the last connect/switch; written with idle_proven_.
    std::atomic<bool> status_proven_{false};
    std::atomic<bool> idle_proven_{false};
    bool job_holds_ = false;
    bool job_blocks_jog_ = false; ///< the print's half of user_jog_blocked
    void refresh_idle_proof(bool motion_blocked);
    helix::Subject user_jog_blocked_{};        // Integer 0/1: see get_user_jog_blocked_subject()
    helix::Subject machine_motion_blocked_{};  // Integer 0/1: job_holds_machine_ || spool_latch_
                                               // || firmware_activity_holds_
    helix::Subject firmware_activity_shown_{}; // Integer 0/1
    helix::Subject firmware_activity_text_{};  // String
    char firmware_activity_text_buf_[128] = {};
    const char* firmware_activity_label_ = nullptr;
    bool firmware_activity_holds_ = false;
    helix::Subject spool_latch_{}; // Integer 0/1: spools lie on the bed
    std::atomic<bool> spool_latch_active_{false};
    mutable std::mutex spool_latch_mutex_;
    std::vector<std::string> spool_latch_tokens_;
    std::vector<std::string> spool_latch_standalone_tokens_;
    void publish_machine_motion_blocked();

    /// The job we are preparing; empty when none. See begin_preparing().
    PrintJobRef preparing_job_{};
    helix::Subject preparing_start_{};        // Integer PreparingStart
    bool preparing_cancel_requested_ = false; // See note_preparing_cancel_requested()
    bool printer_side_pre_start_ = false;     // See set_printer_side_pre_start()
    void set_preparing_start(PreparingStart start);
    helix::Subject preparing_epoch_{}; // Integer: bumped per preparing job, 0 when none
    int preparing_epoch_counter_ = 0;
    PreparingExit last_preparing_exit_ = PreparingExit::Confirmed;
    helix::Subject print_start_chamber_wait_{}; // Integer 0/1: a heater wait on the chamber
    helix::Subject print_start_message_{};      // String: phase message
    helix::Subject print_start_progress_{};     // Integer: 0-100%

    // Print workflow in-progress subject
    helix::Subject print_in_progress_{};

    /// Backstop for a preparing job the printer never acknowledges.
    ///
    /// `print_in_progress` is published from the preparing job, and
    /// `can_start_new_print()` refuses while it is set - so without a bound, a
    /// job that never confirms would lock out every later print for the rest of
    /// the session. Armed by begin_preparing(), disarmed by retire_preparing().
    lv_timer_t* preparing_watchdog_ = nullptr;

    /// Half an hour. Must sit above the slowest legitimate pre-print: the K2
    /// Plus runs ~1140s with a forced mesh, and PrintStartCollector uses the
    /// same 1800s as its own "definitely stuck" ceiling.
    static constexpr uint32_t kPreparingWatchdogMs = 1800U * 1000U;

    void arm_preparing_watchdog();
    void cancel_preparing_watchdog();
    static void preparing_watchdog_cb(lv_timer_t* timer);

    // Pre-print duration prediction subjects
    helix::Subject print_start_time_left_{};
    helix::Subject preprint_remaining_{}; // int: seconds remaining for pre-print
    helix::Subject preprint_elapsed_{};   // int: seconds elapsed since pre-print started

    // Slicer estimated total print time (not a subject - no XML binding needed)
    int estimated_print_time_ = 0;

    // The remaining-time ladder, including its smoothing state.
    PrintEtaEstimator eta_estimator_;

    // Share of the job's work in excluded objects, fed to eta_estimator_.
    double excluded_work_share_ = 0.0;

    // print_duration and progress where this job's preparation handed over to
    // printing, fed to eta_estimator_. Progress is the byte position until the
    // first M73 percent after the edge moves both onto the slicer's scale. A job
    // joined while it prints has no edge: with M73 its first percents start the
    // rate, and without it the whole clock counts.
    struct EtaPrepEnd {
        int clock_s = 0;
        double fraction = -1.0;
        bool on_slicer_scale = false;
        bool mid_percent = false; ///< The percent began at an unknown time before clock_s
    };
    EtaPrepEnd eta_prep_end_;

    // Layer tracking: true when real layer data received from print_stats.info or gcode fallback.
    // When false, current_layer is estimated from progress * total_layers.
    // Atomic: written from background thread (gcode fallback), read from main thread (UI).
    // NOTE: this is PER-PRINT — reset_for_new_print() clears it to false, and it
    // is transiently false at the start of each print until info.current_layer is
    // re-observed. Do NOT use it to decide whether a printer reports layers at
    // all; use printer_reports_layers_ for that (see below).
    std::atomic<bool> has_real_layer_data_{false};

    // Provenance of the value currently in print_layer_current_ (see
    // LayerSource). Per-print (reset to Estimate by reset_for_new_print).
    // Gates the lag rule in apply_layer_current(); distinct from
    // has_real_layer_data_ because that latches as soon as the printer reports
    // ANY real layer field, while this tracks the subject's value itself.
    // Atomic: written on the same paths as has_real_layer_data_.
    std::atomic<LayerSource> layer_source_{LayerSource::Estimate};

    // True when the current layer value came from the Z-height derivation (tier
    // 3) rather than the progress-fraction estimate (tier 4). Drives the display
    // "accurate" decision (layer_is_accurate()) WITHOUT satisfying
    // has_real_layer_data_ — Z-derived layers are display-accurate but must never
    // flip the pre-print completion gate. Per-print (cleared by
    // reset_for_new_print). Atomic: written on the status-update path, read from
    // the main thread by the label formatter.
    std::atomic<bool> layer_z_derived_{false};

    // STICKY printer capability: true once ANY real layer field
    // (print_stats.info.current_layer, print_stats.info.total_layer, or
    // virtual_sdcard.layer) has been observed at least once this SESSION. Unlike
    // has_real_layer_data_, this is a printer property, NOT per-print — it is
    // never cleared by reset_for_new_print(). The pre-print → printing hand-off
    // (PrintStartCollector via MoonrakerManager::should_complete_preprint) uses
    // this to choose between the real-first-layer gate and the print_duration
    // fallback. The per-print flag completes too early there on the Snapmaker
    // U1: reset_for_new_print() clears has_real_layer_data_ AFTER the collector
    // starts, and the U1 does not continuously re-emit current_layer during
    // pre-print, so that flag stays false through the purge and the
    // print_duration fallback fires mid-pre-print. total_layer is present from
    // print start on the U1, so this sticky flag latches immediately and stays
    // true. Atomic: written from the status-update thread, read from main thread.
    std::atomic<bool> printer_reports_layers_{false};

    // virtual_sdcard.is_active — true while Klipper is actively playing back
    // gcode from the SD/file. Distinct from PrintJobState (a print can be
    // paused with is_active=false; see is_sdcard_active() docs). Main-thread
    // only, updated from update_from_status.
    bool sdcard_active_ = false;

    /// True between a terminal print state and the start of the next print,
    /// while print_progress_display_ holds its final value.
    bool progress_frozen_ = false;

    // Power-loss recovery validated-snapshot flag (plr_parse_snapshot_valid).
    helix::Subject plr_snapshot_valid_{}; // Integer: 1 when a validated PLR snapshot exists
    // Recovery file (plr_parse_recovery_file). Not a subject:
    // no XML binding needed, read on the main thread by the resume dispatcher.
    std::string pl_recovery_file_;
    std::optional<std::string> plr_saved_file_;
    bool plr_saved_file_gates_offer_ = false;
    bool plr_firmware_prompts_recovery_ = false;
    std::string plr_job_copy_dir_;

    // Active recovery probe capability marker (plr_parse_power_loss_signal).
    // Integer: 1 once the key has been seen (presence, not value).
    helix::Subject plr_power_loss_signal_{};

    // PLR passive backend. plr_resume_macro_: 1 once discovery found the
    // backend's resume macro. plr_interrupted_flag_: the live interrupted-flag
    // value (1/0, booleans only; plr_backend owns the wire key).
    helix::Subject plr_resume_macro_{};
    helix::Subject plr_interrupted_flag_{};
    helix::Subject plr_firmware_restore_saving_{};

    // Slicer progress from display_status (M73 gcode command)
    // When active, preferred over virtual_sdcard file-position progress
    double slicer_progress_ = 0.0;        // Last M73 value of this print, 0.0-1.0
    bool slicer_progress_active_ = false; // True once M73 drives this print's progress
    // virtual_sdcard.progress at full resolution (0.0-1.0), -1 until one arrives
    // for this print. Feeds the ETA, which a whole percent makes jump.
    double file_progress_fraction_ = -1.0;
    // virtual_sdcard.progress as last sent, -1 until one arrives. Kept through a
    // pause and across prints, where file_progress_fraction_ is not: Moonraker
    // does not resend a position that stood still.
    double reported_file_progress_ = -1.0;

    // Display message from Klipper (M117 gcode / display_status.message)
    helix::Subject display_message_{};         // String subject for UI binding
    helix::Subject display_message_visible_{}; // Integer: 1 when non-empty, 0 when empty
    char display_message_buf_[128]{};          // Buffer for message storage
    bool display_message_from_snapshot_ = false;
    /// display_message as it stood when the current print start began; empty
    /// once the message changes. Klipper sends changes only, so an unchanged
    /// text was set before this print.
    std::string message_before_start_;
    helix::Subject preparing_message_visible_{};

    // print_stats.message from Klipper (set by firmware on pause/error to describe reason)
    helix::Subject print_message_{}; // String: e.g. "Filament Sensor: Runout Detected"
    char print_message_buf_[256]{};  // Buffer for print_stats.message storage

    helix::Subject print_stop_reason_{};
    char print_stop_reason_buf_[256]{};
    helix::Subject print_stop_reason_visible_{};
    std::string last_gcode_error_;
    double last_gcode_error_time_ = 0.0;

    // Latched structured pause cause (pause_cause::read). Plain members (not
    // subjects): no XML binding, read on the main thread by the resume
    // classifier. Default -1/"" means "no cause latched". (#991)
    int print_exception_id_ = -1;
    int print_exception_code_ = -1;
    std::string print_exception_message_;
    std::string print_exception_reason_;
    std::string print_exception_json_;
    int print_exception_runout_lane_ = -1;
    /// print_stats frames parsed, and the one the latched exception arrived
    /// in: a pause takes an exception from its own frame, a later one, or the
    /// frame just before it (the firmware can publish the two across a status
    /// interval), never one latched further back in the print.
    uint64_t print_stats_frames_ = 0;
    uint64_t print_exception_frame_ = 0;

    // String buffers for subject storage
    char print_filename_buf_[256]{};
    char print_display_filename_buf_[128]{};
    char print_thumbnail_path_buf_[512]{};
    // Identity for print_thumbnail_path_: the gcode filename that path was
    // produced for. Plain member (no XML binding), written before the subject.
    std::string print_thumbnail_file_;

    /// Canonical name of the current print. See get_effective_print_filename().
    std::string effective_print_filename_;
    /// Override installed at commit for a print we rewrote; empty when none.
    std::string print_identity_override_;
    helix::Subject print_identity_epoch_{}; // Integer: bumped when the identity changes
    int print_identity_epoch_counter_ = 0;
    helix::Subject print_state_report_seq_{}; // Integer: bumped per print_stats state report

    /// Recompute effective_print_filename_ from @p raw and the current override.
    /// Call BEFORE publishing print_filename_.
    void recompute_effective_print_filename(const std::string& raw);
    /// Bump print_identity_epoch_ when the effective name differs from @p before.
    void publish_identity_if_changed(const std::string& before);
    char print_progress_text_buf_[16]{};
    char print_state_buf_[32]{};
    char print_start_message_buf_[64]{};
    char print_start_time_left_buf_[64]{};
};

} // namespace helix
