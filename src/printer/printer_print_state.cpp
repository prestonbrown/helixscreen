// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file printer_print_state.cpp
 * @brief Print state management extracted from PrinterState
 *
 * Manages print subjects including progress, state, timing, layers, and
 * print start phases. Extracted from PrinterState as part of god class decomposition.
 */

#include "printer_print_state.h"

#include "ui_filename_utils.h"
#include "ui_timer_guard.h" // lv_timer_cancel_safe
#include "ui_update_queue.h"

#include "config.h"
#include "data_root_resolver.h"
#include "firmware_error_envelope.h"
#include "format_utils.h"
#include "json_utils.h"
#include "moonraker_error.h"
#include "pause_descriptor.h"
#include "plr_backend.h"
#include "print_lifecycle_state.h"
#include "printer_state.h" // For enum definitions
#include "sound_manager.h"
#include "state/subject_macros.h"
#include "unit_conversions.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace helix {

const char* PrinterPrintState::no_thumbnail_placeholder() {
    static const std::string path =
        helix::asset_component_uri("assets/images/benchy_thumbnail_white.png");
    return path.c_str();
}

PrinterPrintState::PrinterPrintState() {
    // Initialize string buffers
    std::memset(print_filename_buf_, 0, sizeof(print_filename_buf_));
    std::memset(print_display_filename_buf_, 0, sizeof(print_display_filename_buf_));
    std::memset(print_thumbnail_path_buf_, 0, sizeof(print_thumbnail_path_buf_));
    std::memset(print_progress_text_buf_, 0, sizeof(print_progress_text_buf_));
    std::memset(print_state_buf_, 0, sizeof(print_state_buf_));
    std::memset(print_start_message_buf_, 0, sizeof(print_start_message_buf_));
    std::memset(print_start_time_left_buf_, 0, sizeof(print_start_time_left_buf_));
    std::memset(display_message_buf_, 0, sizeof(display_message_buf_));
    std::memset(print_message_buf_, 0, sizeof(print_message_buf_));

    // Set default values
    std::strcpy(print_state_buf_, "standby");
}

void PrinterPrintState::init_subjects(bool register_xml) {
    if (subjects_initialized_) {
        spdlog::debug("[PrinterPrintState] Subjects already initialized, skipping");
        return;
    }

    spdlog::trace("[PrinterPrintState] Initializing subjects (register_xml={})", register_xml);
    mark_status_unproven();
    job_holds_ = false;
    job_blocks_jog_ = false;

    // Print progress subjects
    INIT_SUBJECT_INT(print_progress, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(print_progress_display, 0, subjects_, register_xml);
    INIT_SUBJECT_STRING(print_progress_text, "0%", subjects_, register_xml);
    INIT_SUBJECT_INT(pause_markers_version, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(layer_pause_availability,
                     static_cast<int>(helix::layer_pause::Availability::Hidden), subjects_,
                     register_xml);
    INIT_SUBJECT_INT(layer_pause_layer, 0, subjects_, register_xml);
    INIT_SUBJECT_STRING(print_filename, "", subjects_, register_xml);
    INIT_SUBJECT_STRING(print_state, "standby", subjects_, register_xml);
    // RAW_PRINT_STATE_OK: declaring the wire subject itself.
    INIT_SUBJECT_INT(print_state_enum, static_cast<int>(PrintJobState::STANDBY), subjects_,
                     register_xml);
    INIT_SUBJECT_INT(print_exception, -1, subjects_, register_xml);
    INIT_SUBJECT_INT(print_outcome, static_cast<int>(PrintOutcome::NONE), subjects_, register_xml);
    INIT_SUBJECT_INT(print_active, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(print_show_progress, 0, subjects_, register_xml);
    INIT_SUBJECT_STRING(print_display_filename, "", subjects_, register_xml);
    // Seeded with the placeholder rather than "": consumers bind this subject
    // straight to lv_image_set_src and observers fire once at registration, so
    // an empty initial value would be delivered to every consumer before the
    // first print. See no_thumbnail_placeholder() for why "" is unsafe there.
    INIT_SUBJECT_STRING(print_thumbnail_path, no_thumbnail_placeholder(), subjects_, register_xml);
#if defined(HELIX_PLATFORM_ESP32)
    INIT_SUBJECT_INT(print_psram_thumb_gen, 0, subjects_, register_xml);
#endif

    // Layer tracking subjects
    INIT_SUBJECT_INT(print_layer_current, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(print_layer_total, 0, subjects_, register_xml);

    // Print time tracking subjects (NOT XML-registered: formatted STRING subjects
    // in PrintStatusPanel own the XML bindings for print_elapsed/print_remaining)
    INIT_SUBJECT_INT(print_duration, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(print_elapsed, 0, subjects_, false);
    INIT_SUBJECT_INT(print_time_left, 0, subjects_, false);
    INIT_SUBJECT_INT(print_filament_used, 0, subjects_, register_xml);

    // Print start progress subjects
    INIT_SUBJECT_INT(print_start_phase, static_cast<int>(PrintStartPhase::IDLE), subjects_,
                     register_xml);
    INIT_SUBJECT_INT(print_start_chamber_wait, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(print_lifecycle, static_cast<int>(PrintState::Idle), subjects_, register_xml);
    INIT_SUBJECT_INT(job_holds_machine, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(machine_motion_blocked, spool_latch_active_.load() ? 1 : 0, subjects_,
                     register_xml);
    INIT_SUBJECT_INT(user_jog_blocked, spool_latch_active_.load() ? 1 : 0, subjects_, register_xml);
    INIT_SUBJECT_INT(spool_latch, spool_latch_active_.load() ? 1 : 0, subjects_, register_xml);
    INIT_SUBJECT_INT(preparing_epoch, 0, subjects_, false);
    INIT_SUBJECT_INT(preparing_start, static_cast<int>(PreparingStart::None), subjects_, false);
    INIT_SUBJECT_INT(print_identity_epoch, 0, subjects_, false);
    INIT_SUBJECT_INT(print_state_report_seq, 0, subjects_, false);
    INIT_SUBJECT_INT(print_lifecycle_prev, static_cast<int>(PrintState::Idle), subjects_, false);
    INIT_SUBJECT_STRING(print_start_message, "", subjects_, register_xml);
    INIT_SUBJECT_INT(print_start_progress, 0, subjects_, register_xml);

    // Print workflow in-progress subject
    INIT_SUBJECT_INT(print_in_progress, 0, subjects_, register_xml);

    // Pre-print duration prediction subjects
    INIT_SUBJECT_STRING(print_start_time_left, "", subjects_, register_xml);
    INIT_SUBJECT_INT(preprint_remaining, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(preprint_elapsed, 0, subjects_, register_xml);

    // Klipper display message (M117 / display_status.message)
    INIT_SUBJECT_STRING(display_message, "", subjects_, register_xml);
    INIT_SUBJECT_INT(display_message_visible, 0, subjects_, register_xml);

    // Klipper print_stats.message — pause/error reason from firmware
    INIT_SUBJECT_STRING(print_message, "", subjects_, register_xml);
    INIT_SUBJECT_STRING(print_stop_reason, "", subjects_, register_xml);
    INIT_SUBJECT_INT(print_stop_reason_visible, 0, subjects_, register_xml);

    // Power-loss recovery: the firmware's own validated-snapshot flag
    // (plr_parse_snapshot_valid). Default 0; stays 0 on firmware without one.
    INIT_SUBJECT_INT(plr_snapshot_valid, 0, subjects_, register_xml);

    // Power-loss recovery: the active probe's capability marker
    // (plr_parse_power_loss_signal). Default 0; latched to 1 by presence of the
    // key (see update_from_status).
    INIT_SUBJECT_INT(plr_power_loss_signal, 0, subjects_, register_xml);

    // Power-loss recovery, passive-backend half: the discovered resume macro
    // (capability, set from discovery by PrinterState::set_hardware) and the
    // interrupted flag (availability, parsed in update_from_status via
    // plr_backend). plr_backend owns which firmware carries them. Default 0.
    INIT_SUBJECT_INT(plr_resume_macro, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(plr_interrupted_flag, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(plr_firmware_restore_saving, 1, subjects_, register_xml);

    // Pre-populate per-extruder filament_used map. Freezing the map structure
    // here eliminates the BG-thread emplace vs UI-thread read rehash race
    // (see header). update_from_status and the accessor both do direct
    // lookups and never mutate the map after this point.
    for (int idx = 0; idx < kMaxExtruderScan; ++idx) {
        create_extruder_filament_entry(idx);
    }

    subjects_initialized_ = true;
    spdlog::trace("[PrinterPrintState] Subjects initialized successfully");
}

void PrinterPrintState::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    spdlog::trace("[PrinterPrintState] Deinitializing subjects");

    // A printer switch deinits here: another printer's starts never answer for this one.
    pending_start_.reset();
    confirmed_start_.reset();

    // Expire any setter callbacks still queued on the UpdateQueue. They capture
    // `this` and write the subjects being torn down below; without this the next
    // drain notifies a freed observer list (#1165, #1146).
    async_lifetime_.invalidate();

    // Per-extruder filament_used subjects are dynamic: for each entry, signal
    // subject death BEFORE deinit so all ObserverGuards (including those still
    // holding shared_ptr copies) detect the subject as dead and skip
    // lv_observer_remove() on the about-to-be-freed observers (#816).
    for (auto& [idx, info] : extruder_filament_used_) {
        if (info.lifetime) {
            *info.lifetime = false;
        }
        info.lifetime.reset();
        if (info.subject) {
            lv_subject_deinit(info.subject.get());
        }
    }
    extruder_filament_used_.clear();

#if defined(HELIX_PLATFORM_ESP32)
    // Release the PSRAM thumbnail while LVGL is still initialized — the
    // destructor calls lv_image_cache_drop(), which is only valid before
    // lv_deinit(). StaticSubjectRegistry runs this on the main thread.
    print_psram_thumbnail_.reset();
#endif

    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void PrinterPrintState::create_extruder_filament_entry(int extruder_idx) {
    ExtruderFilamentInfo info;
    info.subject = std::make_unique<lv_subject_t>();
    lv_subject_init_int(info.subject.get(), 0);
    info.lifetime = std::make_shared<bool>(true);
    extruder_filament_used_.emplace(extruder_idx, std::move(info));
}

lv_subject_t* PrinterPrintState::get_extruder_filament_used_subject(int extruder_idx,
                                                                    SubjectLifetime& lifetime) {
    // Direct lookup only — the map is frozen after init_subjects().
    // No emplace on the UI thread, no races with the BG-thread status updater.
    auto it = extruder_filament_used_.find(extruder_idx);
    if (it == extruder_filament_used_.end()) {
        spdlog::warn("[PrinterPrintState] get_extruder_filament_used_subject({}) out of range or "
                     "subjects not initialized (MAX_EXTRUDER_SCAN={})",
                     extruder_idx, kMaxExtruderScan);
        return nullptr;
    }
    lifetime = it->second.lifetime;
    return it->second.subject.get();
}

void PrinterPrintState::publish_progress_display(int percent) {
    if (progress_frozen_) {
        return;
    }
    lv_subject_set_int(&print_progress_display_, percent);
    char buf[sizeof(print_progress_text_buf_)];
    helix::format::format_percent(percent, buf, sizeof(buf));
    if (strcmp(lv_subject_get_string(&print_progress_text_), buf) != 0) {
        lv_subject_copy_string(&print_progress_text_, buf);
    }
}

void PrinterPrintState::commit_progress(int percent) {
    if (percent > 100) {
        percent = 100;
    }
    if (percent < 0) {
        percent = 0;
    }

    // print_stats is parsed before this runs, and publish_lifecycle_state() with
    // it, so the lifecycle already describes THIS payload rather than the
    // previous tick's.
    const PrintState lifecycle = get_print_lifecycle();

    // A paused print is not advancing, so no payload arriving during the pause
    // carries a new position. Klipper expires the M73 value behind
    // display_status.progress and substitutes virtual_sdcard's byte position into
    // the same field, and a pause is precisely when M73 stops being refreshed. On
    // a multi-material print that byte position runs far ahead of the slicer's
    // time estimate - the wipe tower is dense and quick - so accepting it here
    // walks the bar to a number the print has not reached, then walks it back on
    // resume.
    if (lifecycle == PrintState::Paused) {
        return;
    }

    // A finished print never counts down: a late sample a fraction short of where
    // it stopped must not drag the number backwards.
    const bool is_terminal_state =
        (lifecycle == PrintState::Complete || lifecycle == PrintState::Cancelled ||
         lifecycle == PrintState::Error);

    const int current_progress = lv_subject_get_int(&print_progress_);
    if ((!is_terminal_state || percent >= current_progress) && current_progress != percent) {
        lv_subject_set_int(&print_progress_, percent);
    }
    publish_progress_display(percent);
}

void PrinterPrintState::freeze_progress_display(bool complete) {
    if (complete) {
        // A finished print is 100% even when the last virtual_sdcard sample
        // Moonraker sent was a fraction short.
        progress_frozen_ = false;
        publish_progress_display(100);
    }
    progress_frozen_ = true;
    spdlog::debug("[PrinterPrintState] Progress display frozen at {}%",
                  lv_subject_get_int(&print_progress_display_));
}

void PrinterPrintState::bump_pause_markers_version() {
    lv_subject_set_int(&pause_markers_version_, lv_subject_get_int(&pause_markers_version_) + 1);
}

void PrinterPrintState::set_pause_scan(helix::gcode::PauseScanPtr scan,
                                       const std::string& source_filename) {
    if (!scan) {
        return;
    }
    pause_scan_ = std::move(scan);
    pause_source_filename_ = source_filename;
    bump_pause_markers_version();
    spdlog::debug("[PrinterPrintState] Pause scan published: {} pauses, {} layer marks (axis={})",
                  pause_scan_->pauses.size(), pause_scan_->layer_marks.size(),
                  pause_scan_->axis == helix::gcode::ProgressAxis::SlicerTime ? "slicer" : "bytes");
}

std::optional<float> PrinterPrintState::layer_pause_marker_fraction() const {
    const int layer = lv_subject_get_int(const_cast<lv_subject_t*>(&layer_pause_layer_));
    if (layer <= 0 || !pause_scan_matches_current_file()) {
        return std::nullopt;
    }
    const auto* mark = helix::gcode::find_layer_mark(*pause_scan_, layer);
    if (!mark) {
        return std::nullopt;
    }
    return helix::gcode::display_fraction(*mark, pause_scan_->axis);
}

void PrinterPrintState::set_layer_pause_state_object(std::string object) {
    layer_pause_state_object_ = std::move(object);
    layer_pause_.reset();
    refresh_layer_pause();
}

bool PrinterPrintState::file_may_report_layer(int layer) const {
    if (!pause_scan_matches_current_file()) {
        return true;
    }
    return helix::gcode::find_layer_mark(*pause_scan_, layer) != nullptr;
}

void PrinterPrintState::note_layer_pause_next_layer(bool enable) {
    layer_pause_.note_next_layer(enable, slicer_current_layer_);
    refresh_layer_pause();
}

void PrinterPrintState::note_layer_pause_at_layer(int layer) {
    layer_pause_.note_at_layer(layer);
    refresh_layer_pause();
}

void PrinterPrintState::refresh_layer_pause() {
    if (!subjects_initialized_) {
        return;
    }
    // The macros compare against print_stats.info only, so every layer here is
    // that numbering, never print_layer_current_'s other sources.
    const int current = slicer_current_layer_;
    const int total = slicer_total_layers_;
    layer_pause_.on_layer(current);
    // RAW_PRINT_STATE_OK: the pause the macro caused is the printer's own.
    const bool paused = get_print_job_state() == PrintJobState::PAUSED;
    if (paused && !layer_pause_seen_paused_) {
        layer_pause_.on_paused(current);
    }
    layer_pause_seen_paused_ = paused;

    const auto availability = helix::layer_pause::classify(lv_subject_get_int(&print_active_) != 0,
                                                           slicer_layers_reported_, current, total);
    if (lv_subject_get_int(&layer_pause_availability_) != static_cast<int>(availability)) {
        lv_subject_set_int(&layer_pause_availability_, static_cast<int>(availability));
    }

    // A schedule only means something while a print runs that can fire it.
    const int pending = availability == helix::layer_pause::Availability::Hidden
                            ? 0
                            : helix::layer_pause::pending_layer(layer_pause_.effective(), current);
    if (lv_subject_get_int(&layer_pause_layer_) != pending) {
        spdlog::debug("[PrinterPrintState] Layer pause pending at layer {} (current {})", pending,
                      current);
        lv_subject_set_int(&layer_pause_layer_, pending);
        bump_pause_markers_version();
    }
}

void PrinterPrintState::unfreeze_progress_display() {
    progress_frozen_ = false;
    publish_progress_display(0);
}

void PrinterPrintState::reset_for_new_print() {
    // Clear stale print PROGRESS data when starting a new print.
    // The preparing overlay covers the UI, so stale data isn't visible.
    // IMPORTANT: Do NOT clear print_filename_ or print_display_filename_ here!
    // Clearing filename triggers ActivePrintMediaManager to wipe the thumbnail we just set.
    // Filename is Moonraker's source of truth - it updates when the print actually starts.
    lv_subject_set_int(&print_progress_, 0);
    unfreeze_progress_display();
    // The pause scan belongs to the previous job's file. A scan for the new
    // file may still be in flight; the publish-side filename guard keeps its
    // late result off the new print if the file differs.
    if (pause_scan_) {
        pause_scan_.reset();
        pause_source_filename_.clear();
        bump_pause_markers_version();
    }
    lv_subject_set_int(&print_layer_current_, 0);
    has_real_layer_data_ = false;
    slicer_layers_reported_ = false;
    slicer_current_layer_ = 0;
    slicer_total_layers_ = 0;
    layer_pause_.reset_for_new_print();
    layer_source_ = LayerSource::Estimate;
    // Commanded Z belongs to the print run, not the file — clear it. Do NOT
    // clear layer_height_/first_layer_height_: like print_layer_total_ and
    // estimated_print_time_ they belong to the file and must survive a same-file
    // reprint (whose metadata callback won't re-fire).
    have_gcode_z_ = false;
    last_gcode_z_mm_ = 0.0;
    print_clock_s_ = 0.0;
    height_layer_pending_ = {};
    layer_z_derived_ = false;
    slicer_progress_ = 0.0;
    slicer_progress_active_ = false;
    file_progress_fraction_ = -1.0;
    lv_subject_copy_string(&print_message_, "");
    set_print_stop_reason("");
    lv_subject_set_int(&print_duration_, 0);
    lv_subject_set_int(&print_elapsed_, 0);
    lv_subject_set_int(&print_filament_used_, 0);
    // Re-seed time_left from slicer estimate instead of clearing to 0.
    // For same-file reprints, the metadata callback won't re-fire since
    // the filename hasn't changed, so we preserve the previous estimate.
    // For different files, the metadata callback updates both values.
    lv_subject_set_int(&print_time_left_, estimated_print_time_);
    // DON'T clear estimated_print_time_ - it belongs to the file, not the session
    // Reset the estimator so it seeds from the first real measurement
    eta_estimator_.reset();
    eta_prep_end_ = {};
    refresh_layer_pause();
    spdlog::trace("[PrinterPrintState] Reset print progress for new print (slicer_est={}s)",
                  estimated_print_time_);
}

void PrinterPrintState::apply_layer_current(int layer, LayerSource kind, const char* source) {
    const int current = lv_subject_get_int(&print_layer_current_);
    // A status frame lags the gcode echo: while the subject holds a value the
    // echo just reported, a lower status number is the stale frame, not the
    // print going backward. Echo writes are never refused (sequential
    // one-object-at-a-time prints restart ;LAYER:N per object), and a decrease
    // against a status-sourced value is a genuine report from a status-only
    // printer. The guard judges the value IN the subject, so it compares
    // against the previous write's provenance, not this call's kind.
    if (layer < current && kind == LayerSource::Reported &&
        lv_subject_get_int(&print_active_) != 0 && layer_source_ == LayerSource::Echo) {
        spdlog::debug("[LayerTracker] Refusing layer decrease {} -> {} (from {})", current, layer,
                      source);
        return;
    }
    if (layer != current) {
        lv_subject_set_int(&print_layer_current_, layer);
    }
    // Provenance now traces to whichever source addressed the subject last,
    // including on an equal write.
    layer_source_ = kind;
}

bool PrinterPrintState::status_indicates_active_print(const nlohmann::json& status) {
    if (!status.contains("print_stats")) {
        return false;
    }
    const auto& ps = status["print_stats"];
    if (!ps.contains("state") || !ps["state"].is_string()) {
        return false;
    }
    // Defined in terms of the enum predicate so the subject's notion of "active"
    // and every enum-side caller can never drift apart. parse_print_job_state()
    // maps an unknown string to STANDBY, which lands on false as before.
    const std::string st = ps["state"].get<std::string>();
    return printer_has_job(parse_print_job_state(st.c_str()));
}

void PrinterPrintState::clear_print_exception() {
    print_exception_id_ = -1;
    print_exception_code_ = -1;
    print_exception_message_.clear();
    print_exception_runout_lane_ = -1;
    if (lv_subject_get_int(&print_exception_) != -1) {
        lv_subject_set_int(&print_exception_, -1);
    }
}

void PrinterPrintState::note_display_progress(double progress) {
    // With no M73 in force Klipper fills display_status.progress from
    // virtual_sdcard, in the same status pass, so the two are the same number.
    // That is a byte position, not the slicer's time: a file without M73 stays
    // on the byte position, and a file with it keeps its last M73 percent after
    // a pause until the next one arrives. An M73 that lapses while the job is
    // preparing came from a macro or an earlier job, so it says nothing about
    // this print. At 1.0 both scales agree.
    if (progress < 1.0 && progress == reported_file_progress_) {
        if (slicer_progress_active_ && get_print_lifecycle() == PrintState::Preparing) {
            slicer_progress_ = 0.0;
            slicer_progress_active_ = false;
            // The byte position may stand still until printing starts.
            commit_progress(helix::units::to_percent(progress));
        }
        return;
    }
    // A resent value is no news: the one that stood when preparation ended must
    // not turn M73 back on.
    if (progress == slicer_progress_) {
        return;
    }
    // The first percent of a job joined while it prints may have stood for minutes, so the
    // next one replaces it as the start of the rate.
    if (progress > 0.0 && (!eta_prep_end_.on_slicer_scale || eta_prep_end_.mid_percent)) {
        const bool joined = eta_prep_end_.clock_s == 0 && !slicer_progress_active_;
        eta_prep_end_ = {lv_subject_get_int(&print_duration_), progress, true, joined};
    }
    slicer_progress_ = progress;
    if (progress > 0.0 && !slicer_progress_active_) {
        slicer_progress_active_ = true;
        spdlog::info("[PrinterPrintState] Slicer progress active (M73 detected)");
    }
}

void PrinterPrintState::update_from_status(const nlohmann::json& status, bool whole_objects) {
    // Layer tracking has two sources within a single status update:
    //   primary  — print_stats.info.{current_layer,total_layer} (slicer
    //              SET_PRINT_STATS_INFO; authoritative when present)
    //   fallback — virtual_sdcard.{layer,layer_count} (Klipper-side; populated
    //              only when sdcard print is active)
    // If both arrive in the same update, primary wins. These flags are
    // per-update, scoped to this function call.
    bool current_layer_from_info = false;
    bool total_layer_from_info = false;
    // IMPORTANT: Process print_stats BEFORE virtual_sdcard.
    // The print_state_enum_ observer fires synchronously and reads print_progress_
    // for mid-print detection (should_start_print_collector). If virtual_sdcard is
    // processed first, progress is already non-zero when the observer fires, causing
    // false mid-print detection and preventing the print start collector from activating.
    if (status.contains("print_stats")) {
        const auto& stats = status["print_stats"];
        // A printer-announced start learns its identity when the printer takes
        // the job, even when the file's name is the one print_stats already held.
        bool identity_follows_job = false;

        // plr_backend owns which print_stats key signals PLR support and the
        // numeric-only rule. Latch UP only: status arrives as deltas, so a later
        // frame without the key says nothing, and clearing on absence would
        // manufacture a spurious 1->0->1 edge and re-fire the probe.
        // PlrOfferController resets this on the disconnect edge instead.
        if (helix::plr_parse_power_loss_signal(status) &&
            lv_subject_get_int(&plr_power_loss_signal_) != 1) {
            spdlog::info("[PrinterPrintState] PLR power-loss signal present");
            lv_subject_set_int(&plr_power_loss_signal_, 1);
        }

        // Seed print_duration_ BEFORE updating print_state_enum_. The state-change
        // observer in MoonrakerManager fires synchronously when print_state_enum_
        // changes and uses print_duration as a mid-print-attach signal: at a normal
        // print start print_duration is 0; when helix-screen connects to a printer
        // already mid-print, the initial subscription payload carries
        // print_duration > 0. Without this pre-pass, print_duration_ would still
        // read 0 at the moment of the state transition, the collector would
        // wrongly start, and the lifecycle would park in Preparing — leaving
        // "Starting Print..." stuck and dropping print_elapsed updates.
        if (auto pd_it = stats.find("print_duration"); pd_it != stats.end() && pd_it->is_number()) {
            int print_seconds = static_cast<int>(pd_it->get<double>());
            lv_subject_set_int(&print_duration_, print_seconds);
        }
        if (auto td_it = stats.find("total_duration"); td_it != stats.end() && td_it->is_number()) {
            int total_elapsed = static_cast<int>(td_it->get<double>());
            lv_subject_set_int(&print_elapsed_, total_elapsed);
        }

        // print_stats.message — populated by Klipper to describe pause/error reason
        // (e.g. "Filament Sensor filament_sensor: Runout Detected"). Subscribed-field
        // updates may send null when the field is absent on the Klipper side.
        // Parsed before state: Klipper sets the error and its message in one frame,
        // and an observer of the terminal transition reads the message that
        // explains it.
        const auto msg_it = stats.find("message");
        if (msg_it != stats.end()) {
            // A print error can carry a firmware JSON envelope; every consumer
            // shows or substring-matches the message, so decode it once here.
            const std::string new_msg =
                msg_it->is_string()
                    ? decode_firmware_error_text(msg_it->get_ref<const std::string&>())
                    : std::string();
            if (new_msg != lv_subject_get_string(&print_message_)) {
                lv_subject_copy_string(&print_message_, new_msg.c_str());
            }
        }

        ++print_stats_frames_;
        const bool frame_has_exception = helix::pause_descriptor::frame_carries_cause(stats);
        if (auto state_it = stats.find("state"); state_it != stats.end() && state_it->is_string()) {
            std::string state_str = state_it->get<std::string>();
            PrintJobState new_state = parse_print_job_state(state_str.c_str());
            auto current_state = static_cast<PrintJobState>(lv_subject_get_int(&print_state_enum_));
            auto current_outcome = static_cast<PrintOutcome>(lv_subject_get_int(&print_outcome_));

            // Update print_outcome based on state transitions:
            // - Set outcome when print reaches a terminal state (COMPLETE/CANCELLED/ERROR)
            // - Clear outcome when a NEW print starts (PRINTING from non-PAUSED)
            if (new_state != current_state) {
                // The exception describes one pause. Leaving the pause (a
                // resume, a cancel, a new print) ends it, so a later pause
                // whose frames carry no exception is not read as that one.
                // An exception in this same frame is parsed below and latches
                // again.
                // RAW_PRINT_STATE_OK: the exception belongs to the printer's own
                // pause, so the wire state is what scopes it.
                if (new_state != PrintJobState::PAUSED) {
                    clear_print_exception();
                } else if (!frame_has_exception &&
                           print_stats_frames_ - print_exception_frame_ > 1) {
                    // An exception published earlier in the print describes
                    // something else; this pause has none of its own yet.
                    clear_print_exception();
                }
                // Entering a terminal state: record the outcome
                if (new_state == PrintJobState::COMPLETE) {
                    spdlog::debug("[PrinterPrintState] Print completed - setting outcome=COMPLETE");
                    lv_subject_set_int(&print_outcome_, static_cast<int>(PrintOutcome::COMPLETE));
                    freeze_progress_display(true);
                } else if (new_state == PrintJobState::CANCELLED) {
                    spdlog::debug(
                        "[PrinterPrintState] Print cancelled - setting outcome=CANCELLED");
                    lv_subject_set_int(&print_outcome_, static_cast<int>(PrintOutcome::CANCELLED));
                    freeze_progress_display(false);
                } else if (new_state == PrintJobState::ERROR) {
                    spdlog::info("[PrinterPrintState] Print error - setting outcome=ERROR");
                    lv_subject_set_int(&print_outcome_, static_cast<int>(PrintOutcome::ERROR));
                    freeze_progress_display(false);
                }
                // RAW_PRINT_STATE_OK: this runs INSIDE the wire-state handler,
                // one statement before publish_lifecycle_state() derives the
                // lifecycle from it. Reading the derived value here would read
                // the previous tick's answer.
                // Starting a NEW print: clear the previous outcome and slicer state
                // (only when transitioning TO PRINTING from a non-PAUSED state)
                else if (new_state == PrintJobState::PRINTING &&
                         current_state != PrintJobState::PAUSED) {
                    if (current_outcome != PrintOutcome::NONE) {
                        spdlog::info("[PrinterPrintState] New print starting - clearing outcome");
                        lv_subject_set_int(&print_outcome_, static_cast<int>(PrintOutcome::NONE));
                    }
                    unfreeze_progress_display();
                    // Reset slicer progress for the new print
                    slicer_progress_ = 0.0;
                    slicer_progress_active_ = false;
                    file_progress_fraction_ = -1.0;
                    eta_prep_end_ = {};
                    // This frame's own message is already applied above.
                    if (msg_it == stats.end()) {
                        lv_subject_copy_string(&print_message_, "");
                    }
                }

                // Clear M117 at print END, never at print start. Clearing on the
                // observed transition INTO printing destroys PRINT_START-era
                // messages permanently: Moonraker sends deltas, so Klipper never
                // re-sends an unchanged value. Correctness here depends on
                // print_stats being parsed (above) before display_status is
                // parsed (see the display_status handling later in this
                // function) within the same status object: if that ordering
                // ever reversed, a display_status delta belonging to this same
                // notification could be applied before this clear and get wiped
                // out immediately after. An END_PRINT macro's M117 arrives in a
                // later notification and displays normally.
                //
                // Must stay inside the `new_state != current_state` guard so this
                // is EDGE-triggered. Level-triggered would re-clear on every
                // notification while COMPLETE and would swallow the END_PRINT M117.
                //
                // Second clause covers an ABNORMAL exit: some paths (Klipper
                // restart mid-print, SDCARD_RESET_FILE, certain firmware cancels)
                // go printing/paused -> standby directly, without ever passing
                // through a terminal state, so the block above never fires and
                // the last mid-print M117 would otherwise persist into idle and
                // into the next print. This must NOT fire on the normal
                // complete -> standby leg of the end-of-print sequence — that
                // transition's `current_state` is COMPLETE, not
                // PRINTING/PAUSED, so it's excluded here and the END_PRINT
                // macro's farewell message (set after the COMPLETE clear above)
                // survives.
                // RAW_PRINT_STATE_OK: same handler, same reason as above. The
                // previous-state arm asks the wire question - printer_has_job() -
                // because a preparing job the printer never took set no M117.
                if (job_has_ended(new_state) ||
                    (new_state == PrintJobState::STANDBY && printer_has_job(current_state))) {
                    lv_subject_copy_string(&display_message_, "");
                    update_display_message_visible();
                }
            }

            // Always update print_state_enum to reflect true Moonraker state
            // (print_outcome handles UI persistence for terminal states)
            if (new_state != current_state) {
                spdlog::debug("[PrinterPrintState] print_stats.state: '{}' -> enum {} (was {})",
                              state_str, static_cast<int>(new_state),
                              static_cast<int>(current_state));
                lv_subject_set_int(&print_state_enum_, static_cast<int>(new_state));
                // A job the printer took with nothing of ours preparing (the
                // queue, another client, its own screen) is not one we started.
                if (printer_has_job(new_state) && !printer_has_job(current_state) &&
                    preparing_job_.empty()) {
                    confirmed_start_.reset();
                }
                // RAW_PRINT_STATE_OK: M300 waits in Klipper's G-code queue, so the
                // question is whether the printer's own job is printing, not the
                // app's lifecycle (Preparing does not run the print's moves).
                SoundManager::instance().set_printer_busy(new_state == PrintJobState::PRINTING);
                publish_lifecycle_state();
                reconcile_preparing();
            }

            // A real print_stats.state frame, even one that repeats the state: this is
            // the proof the camera pacing needs, and publish_lifecycle_state() runs
            // only on a change.
            status_proven_.store(true, std::memory_order_relaxed);
            refresh_idle_proof(lv_subject_get_int(&machine_motion_blocked_) != 0);

            // Update string subject AFTER enum so observers see consistent state
            // (PrintSelectPanel observes print_state_ string but reads print_state_enum_)
            if (strcmp(lv_subject_get_string(&print_state_), state_str.c_str()) != 0) {
                lv_subject_copy_string(&print_state_, state_str.c_str());
            }

            // Update print_active (1 when PRINTING/PAUSED, 0 otherwise)
            // This derived subject simplifies XML bindings for card visibility.
            // Uses the shared pure predicate so the subject's definition of
            // "active" matches the discovery-time idle gate exactly.
            bool is_active = status_indicates_active_print(status);
            int active_val = is_active ? 1 : 0;
            if (lv_subject_get_int(&print_active_) != active_val) {
                lv_subject_set_int(&print_active_, active_val);
                identity_follows_job = printer_side_pre_start_;

                // Safety: When print becomes inactive, ensure print_start_phase is IDLE
                // This prevents "Preparing Print" from showing when print is finished
                if (!is_active && !has_preparing_job()) {
                    int phase = lv_subject_get_int(&print_start_phase_);
                    if (phase != static_cast<int>(PrintStartPhase::IDLE)) {
                        spdlog::warn(
                            "[PrinterPrintState] Safety reset: print inactive but phase={}, "
                            "resetting to IDLE",
                            phase);
                        lv_subject_set_int(&print_start_phase_,
                                           static_cast<int>(PrintStartPhase::IDLE));
                        lv_subject_set_int(&print_start_chamber_wait_, 0);
                        publish_lifecycle_state();
                        lv_subject_copy_string(&print_start_message_, "");
                        lv_subject_set_int(&print_start_progress_, 0);
                        update_display_message_visible();
                    }
                }
            }

            // Update combined subject for home panel progress card visibility
            update_print_show_progress();
            lv_subject_set_int(&print_state_report_seq_,
                               lv_subject_get_int(&print_state_report_seq_) + 1);
        }

        if (auto fn_it = stats.find("filename"); fn_it != stats.end() && fn_it->is_string()) {
            std::string filename = fn_it->get<std::string>();
            if (strcmp(lv_subject_get_string(&print_filename_), filename.c_str()) != 0) {
                // Order matters, exactly as it does in set_print_thumbnail():
                // the identity must be visible BEFORE any observer of
                // print_filename_ runs, or an immediate observer resolves the
                // new print through the previous one's name.
                recompute_effective_print_filename(filename);
                lv_subject_copy_string(&print_filename_, filename.c_str());
                identity_follows_job = false;
            }
            reconcile_preparing();
        }
        if (identity_follows_job) {
            recompute_effective_print_filename(lv_subject_get_string(&print_filename_));
        }

        // Structured pause cause. pause_descriptor owns which firmware publishes
        // one and its schema; a frame silent about it leaves the latched cause,
        // and an empty descriptor (a user pause, or the cause cleared) resets it.
        if (auto cause = helix::pause_descriptor::read(stats)) {
            if (frame_has_exception) {
                print_exception_frame_ = print_stats_frames_;
            }
            print_exception_id_ = cause->id;
            print_exception_code_ = cause->code;
            print_exception_message_ = std::move(cause->message);
            print_exception_runout_lane_ = cause->runout_lane;
        }
        if (lv_subject_get_int(&print_exception_) != print_exception_code_) {
            lv_subject_set_int(&print_exception_, print_exception_code_);
        }

        // Update layer info from print_stats.info (sent by Moonraker/mock client)
        // Note: Moonraker can send null values for layer fields when not available
        if (stats.contains("info") && stats["info"].is_object()) {
            const auto& info = stats["info"];
            spdlog::trace("[LayerTracker] print_stats.info received: {}",
                          helix::json_util::safe_dump(info));

            if (info.contains("current_layer") && info["current_layer"].is_number()) {
                int current_layer = info["current_layer"].get<int>();
                if (!has_real_layer_data_) {
                    spdlog::info("[LayerTracker] Receiving real layer data from print_stats.info");
                    has_real_layer_data_ = true;
                }
                printer_reports_layers_ = true; // sticky printer capability
                if (current_layer != lv_subject_get_int(&print_layer_current_)) {
                    spdlog::debug("[LayerTracker] current_layer={} (from print_stats.info)",
                                  current_layer);
                }
                apply_layer_current(current_layer, LayerSource::Reported, "print_stats.info");
                current_layer_from_info = true;
                slicer_layers_reported_ = true;
                slicer_current_layer_ = current_layer;
            }

            if (info.contains("total_layer") && info["total_layer"].is_number()) {
                int total_layer = info["total_layer"].get<int>();
                printer_reports_layers_ =
                    true; // sticky printer capability (U1 sends this at start)
                if (total_layer != lv_subject_get_int(&print_layer_total_)) {
                    spdlog::debug("[LayerTracker] total_layer={} (from print_stats.info)",
                                  total_layer);
                    lv_subject_set_int(&print_layer_total_, total_layer);
                }
                total_layer_from_info = true;
                slicer_layers_reported_ = true;
                slicer_total_layers_ = total_layer;
            }
        } else if (stats.contains("info")) {
            spdlog::debug("[LayerTracker] print_stats.info is null/missing - slicer may not emit "
                          "SET_PRINT_STATS_INFO");
        }

        // Accept estimated_time from status updates (mock includes this; real Moonraker
        // sends it via file metadata API instead, handled by print status panel callback)
        if (stats.contains("estimated_time") && stats["estimated_time"].is_number()) {
            int est = static_cast<int>(stats["estimated_time"].get<double>());
            if (est > 0 && estimated_print_time_ == 0) {
                estimated_print_time_ = est;
                spdlog::debug("[PrinterPrintState] Estimated time from status: {}s", est);
            }
        }

        // Track filament usage (Moonraker reports in mm)
        if (stats.contains("filament_used") && stats["filament_used"].is_number()) {
            int filament_mm = static_cast<int>(stats["filament_used"].get<double>());
            lv_subject_set_int(&print_filament_used_, filament_mm);
        }

        // Update print time tracking (elapsed and remaining)
        if (stats.contains("print_duration") && stats["print_duration"].is_number()) {
            print_clock_s_ = stats["print_duration"].get<double>();
            int print_seconds = static_cast<int>(print_clock_s_);
            lv_subject_set_int(&print_duration_, print_seconds);
        }

        // total_duration = wall-clock elapsed since job started (includes prep, pauses)
        if (stats.contains("total_duration") && stats["total_duration"].is_number()) {
            int total_elapsed = static_cast<int>(stats["total_duration"].get<double>());
            lv_subject_set_int(&print_elapsed_, total_elapsed);

            // Estimate remaining from progress using print_duration (actual print time),
            // NOT total_duration (which includes prep/preheat and inflates the estimate)
            int print_time = lv_subject_get_int(&print_duration_);
            int progress = lv_subject_get_int(&print_progress_);

            PrintEtaInputs eta_in;
            eta_in.progress_pct = progress;
            eta_in.progress_fraction =
                slicer_progress_active_ ? slicer_progress_ : file_progress_fraction_;
            eta_in.print_duration_s = print_time;
            eta_in.prep_clock_s = eta_prep_end_.clock_s;
            eta_in.prep_fraction = eta_prep_end_.fraction;
            eta_in.prep_on_slicer_scale = eta_prep_end_.on_slicer_scale;
            eta_in.slicer_estimate_s = estimated_print_time_;
            eta_in.preprint_remaining_s = lv_subject_get_int(&preprint_remaining_);

            const int remaining = eta_estimator_.remaining_seconds(eta_in);
            if (remaining != PrintEtaEstimator::kNoEstimate &&
                lv_subject_get_int(&print_time_left_) != remaining) {
                lv_subject_set_int(&print_time_left_, remaining);
            }
        }
    }

    if (status.contains("virtual_sdcard")) {
        const auto& sdcard = status["virtual_sdcard"];
        if (sdcard.contains("progress") && sdcard["progress"].is_number()) {
            reported_file_progress_ = sdcard["progress"].get<double>();
        }
    }

    // Parse display_status (M73 progress + M117 message)
    if (status.contains("display_status")) {
        const auto& display = status["display_status"];
        // Not while paused. Klipper expires the M73 value behind this field and
        // substitutes virtual_sdcard's byte position, and a pause is exactly when
        // M73 stops being refreshed. commit_progress() declines to publish during
        // the pause, but recording the substituted value here would outlive it: a
        // later display_status carrying only an M117 message leaves this member
        // untouched and still reaches the publish below, handing it the byte
        // position as though it were the slicer's estimate.
        if (display.contains("progress") && display["progress"].is_number() &&
            get_print_lifecycle() != PrintState::Paused) {
            note_display_progress(display["progress"].get<double>());
        }
        // Klipper keeps the last M117 after a job ends, so a subscription response for
        // an ended job usually carries a PRINT_START message that the live path
        // cleared at the end edge. A whole-object payload cannot say whether its text
        // came before or after the end, and a replayed one may be older than the live
        // frames, so it leaves the shown message alone. print_stats is parsed above,
        // so this is the state the frame reports.
        const bool job_ended =
            job_has_ended(static_cast<PrintJobState>(lv_subject_get_int(&print_state_enum_)));
        if (display.contains("message") && whole_objects && job_ended) {
            spdlog::debug("[PrinterPrintState] Subscription response for an ended job: "
                          "display message left as shown");
        } else if (display.contains("message")) {
            const char* msg = display["message"].is_string()
                                  ? display["message"].get_ref<const std::string&>().c_str()
                                  : ""; // null or non-string clears the message
            if (strcmp(lv_subject_get_string(&display_message_), msg) != 0) {
                lv_subject_copy_string(&display_message_, msg);
            }
            update_display_message_visible();
        }
    }

    // When slicer progress is active and display_status arrives without virtual_sdcard,
    // update print_progress_ directly from slicer value
    if (slicer_progress_active_ && status.contains("display_status") &&
        !status.contains("virtual_sdcard")) {
        commit_progress(static_cast<int>(slicer_progress_ * 100.0 + 0.5));
    }

    // Per-extruder filament_used (from Klipper's extruder/extruder1/... objects).
    // Keys live at the top level of the status payload, NOT under print_stats.
    // We scan a small fixed range (0..kMaxExtruderScan-1) — Klipper toolchanger
    // setups max out well below that. Missing keys are silently skipped.
    //
    // All map entries are pre-populated by init_subjects(). We do a direct
    // lookup and only mutate the int value inside the subject, so this runs
    // safely on the WebSocket background thread without racing the UI
    // accessor (no rehash, lv_subject_set_int is atomic on the int).
    for (int idx = 0; idx < kMaxExtruderScan; ++idx) {
        std::string key = (idx == 0) ? "extruder" : "extruder" + std::to_string(idx);
        auto json_it = status.find(key);
        if (json_it == status.end() || !json_it->is_object()) {
            continue;
        }
        if (!json_it->contains("filament_used") || !(*json_it)["filament_used"].is_number()) {
            continue;
        }
        int mm = static_cast<int>((*json_it)["filament_used"].get<double>());
        auto map_it = extruder_filament_used_.find(idx);
        if (map_it == extruder_filament_used_.end()) {
            // Cannot happen after init_subjects() pre-population; defensive log.
            spdlog::warn(
                "[PrinterPrintState] extruder{} filament_used entry missing (init skipped?)", idx);
            continue;
        }
        auto& info = map_it->second;
        if (info.subject && lv_subject_get_int(info.subject.get()) != mm) {
            lv_subject_set_int(info.subject.get(), mm);
        }
    }

    // Cache commanded Z (mm) from gcode_move for Z-height layer derivation.
    // gcode_position is [X, Y, Z, E] in raw mm (NOT centimm — only motion_state
    // converts). This lives at the top level of the status payload, so it may
    // arrive on an update that carries no virtual_sdcard. Cache it here so the
    // derivation below can run regardless of which fields this update carries.
    if (auto gm_it = status.find("gcode_move"); gm_it != status.end() && gm_it->is_object()) {
        if (auto pos_it = gm_it->find("gcode_position");
            pos_it != gm_it->end() && pos_it->is_array() && pos_it->size() >= 3 &&
            (*pos_it)[2].is_number()) {
            last_gcode_z_mm_ = (*pos_it)[2].get<double>();
            have_gcode_z_ = true;
        }
    }

    // Update print progress (virtual_sdcard) - processed AFTER print_stats
    if (status.contains("virtual_sdcard")) {
        const auto& sdcard = status["virtual_sdcard"];

        // SD playback active flag — drives prepare_for_resume's dirty-bed
        // restart UX. Coexists independently with PrintJobState; do not
        // gate on other fields being present.
        if (sdcard.contains("is_active") && sdcard["is_active"].is_boolean()) {
            sdcard_active_ = sdcard["is_active"].get<bool>();
        }

        // Power-loss recovery: plr_backend owns which keys carry the
        // validated-snapshot flag and the recovery file, and their type rules
        // (-1 / nullptr mean this frame says nothing about them).
        if (const int snapshot_valid = helix::plr_parse_snapshot_valid(status);
            snapshot_valid >= 0) {
            lv_subject_set_int(&plr_snapshot_valid_, snapshot_valid);
        }
        if (const std::string* fp = helix::plr_parse_recovery_file(status);
            fp != nullptr && pl_recovery_file_ != *fp) {
            pl_recovery_file_ = *fp;
        }

        if (sdcard.contains("progress") && sdcard["progress"].is_number()) {
            int file_progress_pct = helix::units::json_to_percent(sdcard, "progress");
            // Not while paused, for the reason display_status is not read then.
            if (get_print_lifecycle() != PrintState::Paused) {
                file_progress_fraction_ = sdcard["progress"].get<double>();
                // The byte position stands still through PRINT_START, so Moonraker
                // may not have resent it since this print's reset. Then the first
                // position after preparation ends is where printing began.
                if (eta_prep_end_.clock_s > 0 && eta_prep_end_.fraction < 0.0) {
                    eta_prep_end_.fraction = file_progress_fraction_;
                }
            }

            // Update print_progress_ subject (skipped when slicer is active
            // but only file progress arrived — slicer is authoritative)
            bool skip_progress_update =
                slicer_progress_active_ && !status.contains("display_status");

            if (!skip_progress_update) {
                int progress_pct = file_progress_pct;
                if (slicer_progress_active_) {
                    // Slicer active and display_status present — use slicer value
                    progress_pct = static_cast<int>(slicer_progress_ * 100.0 + 0.5);
                }
                commit_progress(progress_pct);
            }

            // virtual_sdcard.layer / layer_count are the FALLBACK source —
            // skip them when print_stats.info already provided the value in
            // this same update, since slicer-supplied values are
            // authoritative (cancel-stale-progress semantics during
            // pause/resume, etc.).
            if (!current_layer_from_info && sdcard.contains("layer") &&
                sdcard["layer"].is_number_integer()) {
                int vsd_layer = sdcard["layer"].get<int>();
                if (!has_real_layer_data_) {
                    spdlog::info("[LayerTracker] Receiving real layer data from virtual_sdcard");
                    has_real_layer_data_ = true;
                }
                printer_reports_layers_ = true; // sticky printer capability
                if (vsd_layer != lv_subject_get_int(&print_layer_current_)) {
                    spdlog::debug("[LayerTracker] current_layer={} (from virtual_sdcard)",
                                  vsd_layer);
                }
                apply_layer_current(vsd_layer, LayerSource::Reported, "virtual_sdcard");
            }
            if (!total_layer_from_info && sdcard.contains("layer_count") &&
                sdcard["layer_count"].is_number_integer()) {
                int vsd_total = sdcard["layer_count"].get<int>();
                printer_reports_layers_ = true; // sticky printer capability
                if (vsd_total != lv_subject_get_int(&print_layer_total_)) {
                    spdlog::debug("[LayerTracker] total_layer={} (from virtual_sdcard)", vsd_total);
                    lv_subject_set_int(&print_layer_total_, vsd_total);
                }
            }

            // Layer estimation fallback: linear interpolation from file progress.
            //
            // Gate on the STICKY printer_reports_layers_ capability, NOT the
            // per-print has_real_layer_data_ flag. A printer that has ever
            // reported a real layer field (the U1 sends total_layer in
            // print_stats.info from print start) must NEVER fabricate a layer
            // from progress: reset_for_new_print() clears has_real_layer_data_
            // at the start of each print, and Moonraker DELTA updates omit the
            // unchanged info.current_layer=0 throughout pre-print, so that flag
            // stays false while file progress climbs. The old gate then
            // estimated current_layer=1 from ~2% progress mid-pre-print, which
            // tripped the pre-print→printing hand-off
            // (MoonrakerManager::should_complete_preprint) ~24s in. With the
            // sticky gate, current_layer holds the authoritative info value (0
            // through pre-print) and only a genuine info.current_layer>=1
            // advances it. Estimation remains available for printers that never
            // report any real layer data (printer_reports_layers_ stays false).
            // Additionally require unknown slice geometry (layer_height_ <= 0):
            // when the layer height IS known, the Z-height derivation block below
            // owns the estimate (it tracks real geometry instead of the byte/time
            // progress fraction, which drifts high early in a print). This tier
            // stays for non-sliced jobs / prints with no height metadata.
            //
            // Gated on print_duration > 0: Klipper advances print_duration only
            // once real print/extrusion moves execute — never during PRINT_START
            // (bed mesh / purge line / Z-hop). File-position progress, however,
            // climbs while the START_PRINT macro streams through the file header,
            // so without this gate a fabricated layer appears (and self-corrects
            // only once printing begins). Deferring until print_duration > 0 shows
            // the pre-print default instead of a bogus number.
            if (!printer_reports_layers_ && layer_height_ <= 0.0 &&
                lv_subject_get_int(&print_duration_) > 0) {
                auto current_state =
                    static_cast<PrintJobState>(lv_subject_get_int(&print_state_enum_));
                bool is_terminal_state = job_has_ended(current_state);
                if (!is_terminal_state && file_progress_pct > 0) {
                    int total = lv_subject_get_int(&print_layer_total_);
                    if (total > 0) {
                        int estimated = (file_progress_pct * total + 50) / 100;
                        if (estimated < 1)
                            estimated = 1;
                        if (estimated > total)
                            estimated = total;
                        int current = lv_subject_get_int(&print_layer_current_);
                        // Progress-fraction guess — the display marks this "~".
                        layer_z_derived_ = false;
                        if (estimated != current) {
                            spdlog::debug("[LayerTracker] Estimated layer {}/{} from progress {}%",
                                          estimated, total, file_progress_pct);
                            apply_layer_current(estimated, LayerSource::Estimate,
                                                "progress estimate");
                        }
                    }
                }
            }
        }
    }

    // Power-loss recovery: plr_backend owns which status key carries the
    // interrupted flag and the boolean-only rule (-1 means this frame says
    // nothing about it; see plr_parse_interrupted_flag). The offer controller
    // resets the subject on the disconnect edge, like plr_snapshot_valid.
    helix::plr_parse_saved_file(status, plr_saved_file_);
    const int plr_flag = helix::plr_parse_interrupted_flag(status);
    if (plr_flag >= 0 && lv_subject_get_int(&plr_interrupted_flag_) != plr_flag) {
        spdlog::debug("[PrinterPrintState] PLR interrupted flag = {} (power-loss recovery)",
                      plr_flag);
        lv_subject_set_int(&plr_interrupted_flag_, plr_flag);
    }
    const int restore_saving = helix::plr_parse_firmware_restore_switch(status);
    if (restore_saving >= 0 &&
        lv_subject_get_int(&plr_firmware_restore_saving_) != restore_saving) {
        lv_subject_set_int(&plr_firmware_restore_saving_, restore_saving);
    }

    // Z-height current-layer derivation (Mainsail/Fluidd parity) — tier 3.
    //
    // For printers whose slicer never reports a layer number, derive the layer
    // from commanded Z instead of the byte/time progress fraction. Progress is
    // unrelated to layer count and drifts high early (12% of 75 layers => ~9
    // while the true layer is 5). Formula:
    //   round((z - first_layer_height) / layer_height) + 1
    // While printing layer N the commanded Z sits at first + (N-1)*height, so
    // rel = (z-first)/height = N-1 and round(rel)+1 = N. round() (not ceil)
    // absorbs +-1/2 layer of commanded-Z float noise. A Z-hop lifts Z several
    // layers for each travel move, so a new layer is shown only once Z has
    // held it for kHeightLayerDwellSeconds of print time
    // (decide_height_layer()); the first derived layer of a print shows at once.
    //
    // Gated on the STICKY printer_reports_layers_ (a printer that ever reports a
    // real layer field must never fabricate one), known geometry, and a cached
    // Z. has_real_layer_data_ / printer_reports_layers_ are deliberately NOT set
    // (this is not a slicer-reported field, so the pre-print completion gate
    // should_complete_preprint stays unaffected). It IS flagged layer_z_derived_,
    // which marks the value display-accurate (Mainsail parity) so the label drops
    // the "~" estimate prefix — the derivation tracks real commanded geometry.
    //
    // Gated on print_duration > 0 (see the Tier-2b note above): during
    // PRINT_START the commanded Z is driven by bed probing and Z-hop, NOT model
    // layers, so round((z - first) / height) + 1 fabricates a bogus layer
    // (e.g. Z=2mm with 0.2mm layers => "layer 10"). Worse, this tier sets
    // layer_z_derived_, so layer_is_accurate() would present that garbage WITHOUT
    // the "~" estimate prefix. Klipper holds print_duration at 0 until real
    // extrusion begins, so deferring the derivation until then keeps the layer at
    // the pre-print default through bed mesh / purge / Z-hop.
    if (!printer_reports_layers_ && layer_height_ > 0.0 && have_gcode_z_ &&
        lv_subject_get_int(&print_duration_) > 0) {
        auto current_state = static_cast<PrintJobState>(lv_subject_get_int(&print_state_enum_));
        bool is_terminal_state = job_has_ended(current_state);
        int total = lv_subject_get_int(&print_layer_total_);
        if (!is_terminal_state && total > 0) {
            int derived = static_cast<int>(std::lround((last_gcode_z_mm_ - first_layer_height_) /
                                                       layer_height_)) +
                          1;
            if (derived < 1)
                derived = 1;
            if (derived > total)
                derived = total;
            const int shown = lv_subject_get_int(&print_layer_current_);
            const HeightLayerDecision decision = decide_height_layer(
                !layer_z_derived_, shown, derived, height_layer_pending_, print_clock_s_);
            height_layer_pending_ = decision.pending;
            // Mark the source BEFORE writing the subject so the label observer
            // reads the correct accuracy state on the change it triggers.
            layer_z_derived_ = true;
            if (decision.show != shown) {
                spdlog::debug("[LayerTracker] Derived layer {}/{} from Z={:.3f}mm "
                              "(first={:.3f}, height={:.3f})",
                              decision.show, total, last_gcode_z_mm_, first_layer_height_,
                              layer_height_);
                apply_layer_current(decision.show, LayerSource::Estimate, "z-height derivation");
            }
        }
    }

    // The printer's own record of a scheduled layer pause, when it keeps one.
    if (!layer_pause_state_object_.empty()) {
        if (const auto* object =
                helix::json_util::find_member(status, layer_pause_state_object_.c_str())) {
            layer_pause_.apply_status(*object);
        }
    }
    refresh_layer_pause();
}

void PrinterPrintState::update_print_show_progress() {
    // Combined subject for home panel progress card visibility
    // Show progress card only when: print is active AND not in print start phase
    bool is_active = lv_subject_get_int(&print_active_) != 0;
    bool is_starting =
        lv_subject_get_int(&print_start_phase_) != static_cast<int>(PrintStartPhase::IDLE);
    int new_value = (is_active && !is_starting) ? 1 : 0;

    if (lv_subject_get_int(&print_show_progress_) != new_value) {
        lv_subject_set_int(&print_show_progress_, new_value);
        spdlog::trace(
            "[PrinterPrintState] print_show_progress updated: {} (active={}, starting={})",
            new_value, is_active, is_starting);
    }
}

void PrinterPrintState::set_print_stop_reason(const std::string& reason) {
    if (reason != lv_subject_get_string(&print_stop_reason_)) {
        lv_subject_copy_string(&print_stop_reason_, reason.c_str());
    }
    const int visible = reason.empty() ? 0 : 1;
    if (lv_subject_get_int(&print_stop_reason_visible_) != visible) {
        lv_subject_set_int(&print_stop_reason_visible_, visible);
    }
    update_display_message_visible();
}

void PrinterPrintState::update_display_message_visible() {
    // The row mirrors display_status.message and is shown whenever there is
    // text. Pre-print is deliberately included: PRINT_START macros are where
    // most M117 traffic originates. The collector's phase label lives in a
    // separate subject (print_start_message), so there is nothing to duplicate.
    // While a pause has a reason, that reason is the status: a macro's M117
    // ("Print starting...") left over from before the pause would read as if
    // the print were running.
    // RAW_PRINT_STATE_OK: the printer's own pause, which the reason explains.
    const bool paused_with_reason =
        static_cast<PrintJobState>(lv_subject_get_int(&print_state_enum_)) ==
            PrintJobState::PAUSED &&
        lv_subject_get_int(&print_stop_reason_visible_) != 0;
    int new_value =
        (!paused_with_reason && strcmp(lv_subject_get_string(&display_message_), "") != 0) ? 1 : 0;
    if (lv_subject_get_int(&display_message_visible_) != new_value) {
        lv_subject_set_int(&display_message_visible_, new_value);
    }
}

// ============================================================================
// Setters
// ============================================================================

void PrinterPrintState::set_print_outcome(PrintOutcome outcome) {
    int val = static_cast<int>(outcome);
    if (lv_subject_get_int(&print_outcome_) != val) {
        lv_subject_set_int(&print_outcome_, val);
        spdlog::debug("[PrinterPrintState] Print outcome set to: {}", val);
    }
}

void PrinterPrintState::recompute_effective_print_filename(const std::string& raw) {
    const std::string before = effective_print_filename_;

    // An override describes ONE print. Retire it once what the printer reports
    // stops being explainable by it, so print A's identity cannot bleed into
    // print B - the failure this whole authority exists to prevent. A preparing
    // job is exactly the case where the mismatch is legitimate: print_stats
    // still names the PREVIOUS job for the whole pre-start block, which is why
    // the identity is recorded at commit in the first place.
    if (!has_preparing_job() && !print_identity_override_.empty() && !raw.empty() &&
        !gcode::thumbnail_source_describes(raw, print_identity_override_)) {
        spdlog::debug("[PrinterPrintState] Identity override '{}' does not describe '{}' - "
                      "retiring it",
                      print_identity_override_, raw);
        print_identity_override_.clear();
    }

    if (printer_side_pre_start_ && lv_subject_get_int(&print_active_) == 0) {
        // Another app's start, before its file opens: print_stats still names the
        // previous job, and nothing names this one yet.
        effective_print_filename_.clear();
    } else if (!print_identity_override_.empty()) {
        effective_print_filename_ = print_identity_override_;
    } else {
        // No override: a rewritten path still has to resolve, because a print we
        // prepared can be reported by a process that never committed it - a
        // restart or reconnect mid-print, where nothing installed one at all. A
        // firmware's power-loss resume can name the job by a path outside the
        // gcodes root, which is mapped back first.
        effective_print_filename_ =
            gcode::resolve_gcode_filename(plr_resumed_job_name(raw, plr_job_copy_dir_));
    }

    publish_identity_if_changed(before);
}

void PrinterPrintState::publish_identity_if_changed(const std::string& before) {
    if (effective_print_filename_ == before) {
        return;
    }
    spdlog::debug("[PrinterPrintState] Effective print filename: '{}' -> '{}'", before,
                  effective_print_filename_);
    lv_subject_set_int(&print_identity_epoch_, ++print_identity_epoch_counter_);
}

void PrinterPrintState::set_printer_side_pre_start(bool live) {
    if (printer_side_pre_start_ == live) {
        return;
    }
    printer_side_pre_start_ = live;
    const std::string before = effective_print_filename_;
    recompute_effective_print_filename(lv_subject_get_string(&print_filename_));
    // After a Klipper restart the reported name is already empty, so the
    // identity string does not move, but what it means does: announce it.
    if (effective_print_filename_ == before) {
        lv_subject_set_int(&print_identity_epoch_, ++print_identity_epoch_counter_);
    }
}

void PrinterPrintState::set_print_identity_override(const std::string& name) {
    // Resolve on store: a caller may hand over the rewritten name directly
    // (Reprint replays whatever print_stats last reported), and storing that raw
    // would put `modified_1748..._orig` on screen. Identity for a clean name.
    print_identity_override_ = name.empty() ? name : gcode::resolve_gcode_filename(name);
    spdlog::debug("[PrinterPrintState] Identity override set to: {}",
                  print_identity_override_.empty() ? "(cleared)" : print_identity_override_);
    recompute_effective_print_filename(lv_subject_get_string(&print_filename_));
}

void PrinterPrintState::clear_print_identity_override() {
    if (print_identity_override_.empty()) {
        return;
    }
    print_identity_override_.clear();
    spdlog::debug("[PrinterPrintState] Identity override released");
    recompute_effective_print_filename(lv_subject_get_string(&print_filename_));
}

void PrinterPrintState::set_print_thumbnail(const std::string& for_file, const std::string& path) {
    // Callers marshal to the main thread (ui_queue_update / token.defer) before
    // reaching here, so the subject can be updated directly.
    if (path.empty()) {
        spdlog::debug("[PrinterPrintState] Clearing print thumbnail path for '{}'", for_file);
    } else {
        spdlog::debug("[PrinterPrintState] Setting print thumbnail path for '{}': {}", for_file,
                      path);
    }
    // Order matters: for_file must be visible BEFORE any observer of the path
    // subject runs, so observers can trust it describes the path they see.
    print_thumbnail_file_ = for_file;
    if (strcmp(lv_subject_get_string(&print_thumbnail_path_), path.c_str()) != 0) {
        lv_subject_copy_string(&print_thumbnail_path_, path.c_str());
    }
}

#if defined(HELIX_PLATFORM_ESP32)
void PrinterPrintState::set_print_psram_thumbnail(
    std::shared_ptr<helix::ui::EspPsramThumbnail> thumb) {
    // Main thread only (see header). The assignment below may run the previous
    // thumbnail's destructor, which calls lv_image_cache_drop().
    print_psram_thumbnail_ = std::move(thumb);
    spdlog::debug("[PrinterPrintState] PSRAM thumbnail {}",
                  print_psram_thumbnail_ ? "installed" : "cleared");
    lv_subject_set_int(&print_psram_thumb_gen_, lv_subject_get_int(&print_psram_thumb_gen_) + 1);
}
#endif

void PrinterPrintState::set_print_display_filename(const std::string& name) {
    // Display filename is set from PrintStatusPanel's main-thread callback.
    spdlog::trace("[PrinterPrintState] Setting print display filename: {}", name);
    if (strcmp(lv_subject_get_string(&print_display_filename_), name.c_str()) != 0) {
        lv_subject_copy_string(&print_display_filename_, name.c_str());
    }
}

void PrinterPrintState::set_print_layer_total(int total) {
    async_lifetime_.defer("PrinterPrintState::set_print_layer_total",
                          [this, total]() { lv_subject_set_int(&print_layer_total_, total); });
}

void PrinterPrintState::set_print_layer_heights(double layer_height, double first_layer_height) {
    async_lifetime_.defer(
        "PrinterPrintState::set_print_layer_heights", [this, layer_height, first_layer_height]() {
            layer_height_ = layer_height;
            first_layer_height_ = (first_layer_height > 0.0) ? first_layer_height : layer_height;
        });
}

void PrinterPrintState::set_print_materials(std::vector<std::string> materials) {
    async_lifetime_.defer("PrinterPrintState::set_print_materials",
                          [this, materials = std::move(materials)]() mutable {
                              print_materials_ = std::move(materials);
                          });
}

void PrinterPrintState::set_print_layer_current(int layer) {
    spdlog::debug("[LayerTracker] set_print_layer_current({}) via gcode fallback", layer);
    async_lifetime_.defer("PrinterPrintState::set_print_layer_current", [this, layer]() {
        if (!has_real_layer_data_) {
            spdlog::info("[LayerTracker] Receiving real layer data from gcode response");
            has_real_layer_data_ = true;
        }
        printer_reports_layers_ = true; // sticky printer capability
        apply_layer_current(layer, LayerSource::Echo, "gcode response");
    });
}

void PrinterPrintState::set_print_start_state(PrintStartPhase phase, const char* message,
                                              int progress) {
    spdlog::trace("[PrinterPrintState] Print start: phase={}, message='{}', progress={}%",
                  static_cast<int>(phase), message ? message : "", progress);

    // CRITICAL: Defer to main thread via ui_queue_update to avoid LVGL assertion
    // when subject updates trigger lv_obj_invalidate() during rendering.
    // This is called from WebSocket callbacks (background thread).
    std::string msg = message ? message : "";
    int clamped_progress = std::clamp(progress, 0, 100);
    async_lifetime_.defer("PrinterPrintState::set_print_start_state", [this, phase, msg,
                                                                       clamped_progress]() {
        // Guard: reject non-IDLE phase updates when print is no longer active,
        // UNLESS this is a new print starting (transitioning from IDLE phase).
        // This prevents a deferred COMPLETE callback from arriving after the print
        // has ended and the safety reset has already cleared the phase to IDLE,
        // while still allowing new prints to start from an inactive state.
        int current_phase = lv_subject_get_int(&print_start_phase_);
        bool is_new_print_start = (current_phase == static_cast<int>(PrintStartPhase::IDLE));
        // A live preparing job means WE started this and the printer has not
        // caught up yet - print_active is legitimately 0 for the whole
        // host-side pre-start block, and dropping these updates freezes the
        // overlay on its first phase. A start the printer announced itself is
        // in the same window without a job of ours.
        if (phase != PrintStartPhase::IDLE && lv_subject_get_int(&print_active_) == 0 &&
            !is_new_print_start && !has_preparing_job() && !printer_side_pre_start_) {
            spdlog::debug("[PrinterPrintState] Ignoring stale phase {} (print inactive)",
                          static_cast<int>(phase));
            return;
        }

        // Reset print progress when transitioning from IDLE to a preparing phase
        // (current_phase was already read above for the stale-update guard)
        if (is_new_print_start && phase != PrintStartPhase::IDLE) {
            reset_for_new_print();
            // Clear terminal outcome immediately so cancel button shows during pre-print.
            // Without this, print_outcome stays COMPLETE/CANCELLED/ERROR until Moonraker
            // reports state=PRINTING (after PRINT_START finishes), leaving the reprint
            // button visible for the entire pre-print duration.
            auto current_outcome = static_cast<PrintOutcome>(lv_subject_get_int(&print_outcome_));
            if (current_outcome != PrintOutcome::NONE) {
                spdlog::info("[PrinterPrintState] Preparing new print - clearing outcome");
                lv_subject_set_int(&print_outcome_, static_cast<int>(PrintOutcome::NONE));
            }
        }
        if (phase != PrintStartPhase::HEATING_CHAMBER) {
            set_print_start_chamber_wait(false);
        }
        if (lv_subject_get_int(&print_start_phase_) != static_cast<int>(phase)) {
            lv_subject_set_int(&print_start_phase_, static_cast<int>(phase));
            publish_lifecycle_state();
            update_display_message_visible();
        }
        if (!msg.empty() &&
            strcmp(lv_subject_get_string(&print_start_message_), msg.c_str()) != 0) {
            lv_subject_copy_string(&print_start_message_, msg.c_str());
        }
        lv_subject_set_int(&print_start_progress_, clamped_progress);
        update_print_show_progress();
    });
}

void PrinterPrintState::reset_print_start_state() {
    // CRITICAL: Defer to main thread via ui_queue_update
    async_lifetime_.defer("PrinterPrintState::reset_print_start_state", [this]() {
        int phase = lv_subject_get_int(&print_start_phase_);
        if (phase != static_cast<int>(PrintStartPhase::IDLE)) {
            spdlog::debug("[PrinterPrintState] Resetting print start state to IDLE");
            lv_subject_set_int(&print_start_phase_, static_cast<int>(PrintStartPhase::IDLE));
            lv_subject_set_int(&print_start_chamber_wait_, 0);
            publish_lifecycle_state();
            lv_subject_copy_string(&print_start_message_, "");
            lv_subject_set_int(&print_start_progress_, 0);
            update_print_show_progress();
            update_display_message_visible();
        }
    });
}

void PrinterPrintState::set_print_start_chamber_wait(bool waiting) {
    const int value = waiting ? 1 : 0;
    if (lv_subject_get_int(&print_start_chamber_wait_) != value) {
        lv_subject_set_int(&print_start_chamber_wait_, value);
    }
}

void PrinterPrintState::set_print_in_progress(bool in_progress) {
    // Thread-safe wrapper: defer LVGL subject updates to main thread
    async_lifetime_.defer("PrinterPrintState::set_print_in_progress",
                          [this, in_progress]() { set_print_in_progress_internal(in_progress); });
}

void PrinterPrintState::set_print_start_time_left(const char* text) {
    const char* new_text = (text && text[0] != '\0') ? text : "";
    if (strcmp(lv_subject_get_string(&print_start_time_left_), new_text) != 0) {
        lv_subject_copy_string(&print_start_time_left_, new_text);
    }
}

void PrinterPrintState::clear_print_start_time_left() {
    if (strcmp(lv_subject_get_string(&print_start_time_left_), "") != 0) {
        lv_subject_copy_string(&print_start_time_left_, "");
    }
    lv_subject_set_int(&preprint_remaining_, 0);
    lv_subject_set_int(&preprint_elapsed_, 0);
}

void PrinterPrintState::set_preprint_remaining_seconds(int seconds) {
    int val = std::max(0, seconds);
    lv_subject_set_int(&preprint_remaining_, val);
}

void PrinterPrintState::set_preprint_elapsed_seconds(int seconds) {
    int val = std::max(0, seconds);
    lv_subject_set_int(&preprint_elapsed_, val);
}

void PrinterPrintState::set_estimated_print_time(int seconds) {
    estimated_print_time_ = std::max(0, seconds);
    spdlog::debug("[PrinterPrintState] Slicer estimated print time: {}s", estimated_print_time_);

    // Defer subject update to main thread: called from metadata callback (background thread).
    // lv_subject_set_int triggers observer chain which touches LVGL objects.
    int est = estimated_print_time_;
    async_lifetime_.defer("PrinterPrintState::set_estimated_print_time", [this, est]() {
        // Seed/update time_left with slicer estimate when progress is still 0%.
        // Once progress-based calculation kicks in (>=1%), it takes over.
        if (est > 0 && lv_subject_get_int(&print_progress_) == 0) {
            lv_subject_set_int(&print_time_left_, est);
            spdlog::debug("[PrinterPrintState] Seeded time_left with slicer estimate: {}s", est);
        }
    });
}

int PrinterPrintState::get_estimated_print_time() const {
    return estimated_print_time_;
}

void PrinterPrintState::set_print_in_progress_internal(bool in_progress) {
    int new_value = in_progress ? 1 : 0;
    if (lv_subject_get_int(&print_in_progress_) != new_value) {
        spdlog::trace("[PrinterPrintState] Print in progress: {}", in_progress);
        lv_subject_set_int(&print_in_progress_, new_value);
    }
}

// ============================================================================
// State queries
// ============================================================================

// RAW_PRINT_STATE_OK: the wire accessor itself. get_print_lifecycle() below is
// the derived one, and each is paired with its own subject on purpose.
PrintJobState PrinterPrintState::get_print_job_state() const {
    // Note: lv_subject_get_int is thread-safe (atomic read)
    return static_cast<PrintJobState>(
        lv_subject_get_int(const_cast<lv_subject_t*>(&print_state_enum_)));
}

PrintState PrinterPrintState::get_print_lifecycle() const {
    return static_cast<PrintState>(
        lv_subject_get_int(const_cast<lv_subject_t*>(&print_lifecycle_)));
}

bool PrinterPrintState::can_start_new_print() const {
    // Check if a print workflow is already in progress (UI state)
    // This prevents double-tap issues during long G-code modification workflows
    if (is_print_in_progress()) {
        return false;
    }
    // The printer is running a start another app sent, before its file opens.
    if (printer_side_pre_start_) {
        return false;
    }

    // Check printer's physical state. RAW_PRINT_STATE_OK: the preparing window
    // is already covered by the is_print_in_progress() early-return above, so
    // this arm answers the narrower question of what the printer itself reports.
    PrintJobState state = get_print_job_state();
    // A new print can be started when printer is idle or previous print finished
    switch (state) {
    case PrintJobState::STANDBY:
    case PrintJobState::COMPLETE:
    case PrintJobState::CANCELLED:
    case PrintJobState::ERROR:
        return true;
    case PrintJobState::PRINTING:
    case PrintJobState::PAUSED:
        return false;
    default:
        // Unknown state - be conservative
        return false;
    }
}

bool PrinterPrintState::is_print_in_progress() const {
    return lv_subject_get_int(const_cast<lv_subject_t*>(&print_in_progress_)) != 0;
}

const char* preparing_exit_name(PreparingExit reason) {
    switch (reason) {
    case PreparingExit::Confirmed:
        return "confirmed";
    case PreparingExit::Superseded:
        return "superseded";
    case PreparingExit::Failed:
        return "failed";
    case PreparingExit::Cancelled:
        return "cancelled";
    case PreparingExit::TimedOut:
        return "timed out";
    case PreparingExit::EndedByPrinter:
        return "ended by the printer";
    }
    return "?";
}

void PrinterPrintState::reconcile_preparing() {
    if (preparing_job_.empty()) {
        return;
    }
    // Reconciliation asks the wire question deliberately: the claim is settled by
    // the PRINTER taking a job, which is exactly what printer_has_job() answers.
    // Widening to job_holds_machine() would count our own Preparing state and
    // settle the claim against itself.
    //
    // PAUSED settles it as surely as PRINTING. Klipper reaches paused only from
    // an accepted job, and a PRINT_START that pauses its own file - M25 while an
    // asynchronous soak runs from [delayed_gcode], firmware power-loss recovery
    // restoring a job, a runout during the purge line - is a job the printer is
    // holding. Requiring PRINTING left those claims armed until the half-hour
    // watchdog retired them as TimedOut, and that path cools both heaters: a
    // 65 minute ABS soak lost its bed 30 minutes in (#1365).
    const auto job_state = static_cast<PrintJobState>(lv_subject_get_int(&print_state_enum_));
    if (!printer_has_job(job_state)) {
        return; // Only a job the printer has taken settles this.
    }
    const char* reported = lv_subject_get_string(&print_filename_);
    if (!reported || reported[0] == '\0') {
        return; // Held, but not yet named - wait for the name.
    }

    // Compare on the bare name: the report may be path-qualified, and a
    // modification rewrite hands the printer a temp file standing in for the
    // file the user chose.
    auto bare = [](const std::string& p) {
        const std::string resolved = gcode::resolve_gcode_filename(p);
        return gcode::get_filename_basename(resolved);
    };

    const bool mine = bare(reported) == bare(preparing_job_.filename);
    retire_preparing(mine ? PreparingExit::Confirmed : PreparingExit::Superseded);
}

void PrinterPrintState::set_preparing_start(PreparingStart start) {
    if (lv_subject_get_int(&preparing_start_) != static_cast<int>(start)) {
        lv_subject_set_int(&preparing_start_, static_cast<int>(start));
    }
}

void PrinterPrintState::note_preparing_start_sent() {
    if (!preparing_job_.empty()) {
        set_preparing_start(PreparingStart::InFlight);
    }
}

void PrinterPrintState::note_start_plate(const std::string& printer_id, const std::string& filename,
                                         int plate) {
    if (preparing_job_.empty()) {
        return; // no job for the printer to confirm
    }
    pending_start_ = StartRecord{printer_id, filename, plate, preparing_epoch_counter_};
}

std::string PrinterPrintState::start_record_printer_id() {
    const Config* config = Config::get_instance();
    return config ? config->get_active_printer_id() : std::string();
}

std::optional<int> PrinterPrintState::confirmed_start_plate(const std::string& printer_id,
                                                            const std::string& filename) const {
    if (!confirmed_start_ || filename.empty() || confirmed_start_->printer_id != printer_id ||
        confirmed_start_->filename != filename) {
        return std::nullopt;
    }
    return confirmed_start_->plate;
}

void PrinterPrintState::note_preparing_start_answered(int epoch, bool accepted) {
    if (epoch == 0 || epoch != preparing_epoch_counter_ || preparing_job_.empty()) {
        return;
    }
    set_preparing_start(accepted ? PreparingStart::Accepted : PreparingStart::None);
    if (!accepted) {
        pending_start_.reset();
    }
}

bool PrinterPrintState::hold_unanswered_start(int epoch, const MoonrakerError& error) {
    if (epoch == 0 || epoch != preparing_epoch_counter_ || preparing_job_.empty()) {
        return false;
    }
    // A dropped connection may also be a start that never left the screen, so
    // only a Stop waiting to cancel it is reason to keep the job.
    const bool held =
        error.command_may_still_run() || (error.is_transport_loss() && preparing_cancel_requested_);
    if (!held) {
        return false;
    }
    spdlog::warn("[PrinterPrintState] Start of '{}' lost its answer ({}){} - keeping the job "
                 "until the printer reports it",
                 preparing_job_.filename, error.message,
                 preparing_cancel_requested_ ? " with a cancel requested" : "");
    set_preparing_start(PreparingStart::Unanswered);
    return true;
}

void PrinterPrintState::begin_preparing(const PrintJobRef& job) {
    if (job.empty()) {
        spdlog::warn("[PrinterPrintState] begin_preparing called with no job");
        return;
    }
    spdlog::info("[PrinterPrintState] Preparing '{}'", job.filename);
    preparing_job_ = job;
    preparing_cancel_requested_ = false;
    set_preparing_start(PreparingStart::None);

    // Adopt this job's identity NOW, not when the printer first reports a name.
    // print_stats still names the PREVIOUS job for the whole pre-start block, and
    // for a print we rewrote it will never name the original at all. Doing it
    // here rather than in each consumer's own epoch observer is the point: the
    // panel and the media manager each grew one, they diverged, and a print
    // started from the app resolved its media through the finished print
    // (prestonbrown/helixscreen#1339).
    set_print_identity_override(job.full_path());

    // Synchronous: see the header. The previous job's terminal state has to be
    // gone before any observer can paint a Preparing state beside it.
    reset_for_new_print();
    unfreeze_progress_display();
    if (static_cast<PrintOutcome>(lv_subject_get_int(&print_outcome_)) != PrintOutcome::NONE) {
        lv_subject_set_int(&print_outcome_, static_cast<int>(PrintOutcome::NONE));
    }
    lv_subject_set_int(&print_start_phase_, static_cast<int>(PrintStartPhase::INITIALIZING));
    lv_subject_set_int(&print_start_progress_, 0);
    publish_lifecycle_state();
    update_display_message_visible();

    // The preparing window IS what print_in_progress documents itself as - true
    // from the start request until the print actually starts or fails. It used
    // to be set by hand and cleared on eighteen separate exit paths in
    // PrintPreparationManager; a missed path latched it true and
    // can_start_new_print() then refused every later print for the session.
    set_print_in_progress_internal(true);
    arm_preparing_watchdog();

    // Published last: observers of the epoch read preparing_job() and the
    // cleared state, so everything they can see is already consistent.
    lv_subject_set_int(&preparing_epoch_, ++preparing_epoch_counter_);
}

PrinterPrintState::~PrinterPrintState() {
    cancel_preparing_watchdog();
}

void PrinterPrintState::arm_preparing_watchdog() {
    cancel_preparing_watchdog();
    preparing_watchdog_ = lv_timer_create(preparing_watchdog_cb, kPreparingWatchdogMs, this);
    if (preparing_watchdog_) {
        lv_timer_set_repeat_count(preparing_watchdog_, 1); // one-shot
    }
}

void PrinterPrintState::cancel_preparing_watchdog() {
    if (!preparing_watchdog_) {
        return;
    }
    // lv_timer_cancel_safe self-guards on lv_is_initialized() and neuters
    // instead of unlinking, so this is safe from a destructor and from inside
    // lv_timer_handler (#750/#751).
    helix::ui::lv_timer_cancel_safe(preparing_watchdog_);
    preparing_watchdog_ = nullptr;
}

void PrinterPrintState::preparing_watchdog_cb(lv_timer_t* timer) {
    auto* self = static_cast<PrinterPrintState*>(lv_timer_get_user_data(timer));
    if (!self) {
        return;
    }
    // One-shot: LVGL deletes the timer after this returns, so drop our handle
    // first rather than cancelling an object about to be freed.
    self->preparing_watchdog_ = nullptr;
    spdlog::warn("[PrinterPrintState] Preparing job '{}' never confirmed - timing out",
                 self->preparing_job_.filename);
    self->retire_preparing(PreparingExit::TimedOut);
}

void PrinterPrintState::retire_preparing(PreparingExit reason) {
    if (preparing_job_.empty()) {
        return;
    }
    spdlog::info("[PrinterPrintState] Retiring preparing job '{}': {}", preparing_job_.filename,
                 preparing_exit_name(reason));
    // The printer's last job is ours only when it confirms the one we sent;
    // a job it took instead replaces whatever ours was.
    if (reason == PreparingExit::Confirmed) {
        const bool sent = pending_start_ && pending_start_->epoch == preparing_epoch_counter_;
        confirmed_start_ = sent ? pending_start_ : std::nullopt;
    } else if (reason == PreparingExit::Superseded) {
        confirmed_start_.reset();
    }
    pending_start_.reset();
    preparing_job_ = {};
    preparing_cancel_requested_ = false;
    set_preparing_start(PreparingStart::None);
    last_preparing_exit_ = reason;
    cancel_preparing_watchdog();
    set_print_in_progress_internal(false);

    // Confirmed means the printer took OUR job, so the override still describes
    // what is printing - and for a rewritten copy it is the ONLY thing that
    // does, since print_stats reports the rewrite. Every other reason means the
    // job never ran, and leaving it set would resolve the next print through a
    // job that never happened.
    if (reason != PreparingExit::Confirmed) {
        clear_print_identity_override();
    }

    // Confirmed hands off to a real print, which owns the phase from here. Every
    // other reason means no print is coming, so the pre-print UI must come down.
    if (reason != PreparingExit::Confirmed) {
        lv_subject_set_int(&print_start_phase_, static_cast<int>(PrintStartPhase::IDLE));
        lv_subject_copy_string(&print_start_message_, "");
        lv_subject_set_int(&print_start_progress_, 0);
        update_display_message_visible();
    }
    publish_lifecycle_state();
    lv_subject_set_int(&preparing_epoch_, 0);
}

void PrinterPrintState::publish_lifecycle_state() {
    const auto job_state = static_cast<PrintJobState>(lv_subject_get_int(&print_state_enum_));
    const int phase = lv_subject_get_int(&print_start_phase_);
    const int derived = static_cast<int>(derive_print_state(job_state, phase));
    const int current = lv_subject_get_int(&print_lifecycle_);

    // Written BEFORE print_lifecycle, not after, and not from an observer on it.
    //
    // lv_subject_set_int() notifies synchronously, so any consumer reached by
    // print_lifecycle's observers runs before a later write here would land -
    // publishing the boolean second would let a widget built inside such an
    // observer see the stale value. Ordering it first closes that, and is safe
    // in the other direction because job_holds_machine has only XML consumers
    // (bind_state_if_eq), none of which reads print_lifecycle back.
    const int holds = job_holds_machine(static_cast<PrintState>(derived)) ? 1 : 0;
    job_holds_ = holds != 0;
    job_blocks_jog_ = helix::print_blocks_filament_op(static_cast<PrintState>(derived), false);
    lv_subject_set_int(&job_holds_machine_, holds);
    publish_machine_motion_blocked();

    // print_duration starts at the first extrusion, so a PRINT_START that
    // extrudes and then keeps preparing has put time on it that the rate must
    // leave out.
    if (current == static_cast<int>(PrintState::Preparing) &&
        derived == static_cast<int>(PrintState::Printing)) {
        eta_prep_end_ = {};
        eta_prep_end_.clock_s = lv_subject_get_int(&print_duration_);
        eta_prep_end_.fraction = file_progress_fraction_;
        // An M73 percent standing now may be a macro's, in a file that has none
        // of its own. The byte position drives until M73 sends a new value.
        if (slicer_progress_active_) {
            slicer_progress_active_ = false;
            commit_progress(helix::units::to_percent(std::max(reported_file_progress_, 0.0)));
        }
        spdlog::debug("[PrinterPrintState] Preparation ended at print_duration={}s, file {:.4f}",
                      eta_prep_end_.clock_s, file_progress_fraction_);
    }

    if (current != derived) {
        // Previous first, so an observer of the current value already sees a
        // consistent pair when it fires.
        lv_subject_set_int(&print_lifecycle_prev_, current);
        lv_subject_set_int(&print_lifecycle_, derived);
    }
}

void PrinterPrintState::publish_machine_motion_blocked() {
    const int blocked =
        (lv_subject_get_int(&job_holds_machine_) != 0 || spool_latch_active_.load()) ? 1 : 0;
    lv_subject_set_int(&machine_motion_blocked_, blocked);
    const int jog = (job_blocks_jog_ || spool_latch_active_.load()) ? 1 : 0;
    if (lv_subject_get_int(&user_jog_blocked_) != jog) {
        lv_subject_set_int(&user_jog_blocked_, jog);
    }
    refresh_idle_proof(blocked != 0);
}

void PrinterPrintState::refresh_idle_proof(bool motion_blocked) {
    idle_proven_.store(status_proven_.load(std::memory_order_relaxed) && !job_holds_ &&
                           !motion_blocked,
                       std::memory_order_relaxed);
}

void PrinterPrintState::mark_status_unproven() {
    status_proven_.store(false, std::memory_order_relaxed);
    idle_proven_.store(false, std::memory_order_relaxed);
}

void PrinterPrintState::set_spool_latch(bool on, std::vector<std::string> extra_tokens) {
    {
        std::lock_guard<std::mutex> lock(spool_latch_mutex_);
        spool_latch_tokens_ = on ? std::move(extra_tokens) : std::vector<std::string>{};
    }
    spool_latch_active_.store(on);
    lv_subject_set_int(&spool_latch_, on ? 1 : 0);
    publish_machine_motion_blocked();
}

bool PrinterPrintState::is_in_print_start() const {
    int phase = lv_subject_get_int(const_cast<lv_subject_t*>(&print_start_phase_));
    return phase != static_cast<int>(PrintStartPhase::IDLE);
}

} // namespace helix
