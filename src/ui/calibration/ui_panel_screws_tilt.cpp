// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_screws_tilt.h"

#include "ui_calibration_time.h"
#include "ui_callback_helpers.h"
#include "ui_nav.h"
#include "ui_screws_tilt_share_modal.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "bed_mesh_gradient.h"
#include "bed_plate_context.h"
#include "calibration_catalog.h"
#include "calibration_history_store.h"
#include "calibration_intro_text.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "i18n_plural.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lv_draw_buf_guard.h"
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "screw_tilt_surface.h"
#include "screws_tilt_dialect.h"
#include "theme_manager.h"
#include "toolhead_homing.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>

#include "hv/json.hpp"

using namespace helix;

// GLOBAL INSTANCE AND ROW CLICK HANDLER

IMoonrakerClient* get_moonraker_client();
IMoonrakerAPI* get_moonraker_api();

void init_screws_tilt_row_handler() {
    register_xml_callbacks({
        {"on_screws_tilt_row_clicked",
         [](lv_event_t*) {
             spdlog::debug("[ScrewsTilt] Bed leveling row clicked");
             auto& panel = get_global_screws_tilt_panel();
             panel.set_client(get_moonraker_client(), get_moonraker_api());
             panel.show(lv_screen_active());
         }},
    });
    spdlog::trace("[ScrewsTilt] Row click callback registered");
}

// XML EVENT CALLBACK REGISTRATION

void ui_panel_screws_tilt_register_callbacks() {
    register_xml_callbacks({
        {"screws_tilt_start_cb",
         [](lv_event_t* /*e*/) { get_global_screws_tilt_panel().handle_start_clicked(); }},
        {"screws_tilt_cancel_cb",
         [](lv_event_t* /*e*/) { get_global_screws_tilt_panel().handle_cancel_clicked(); }},
        {"screws_tilt_done_cb",
         [](lv_event_t* /*e*/) { get_global_screws_tilt_panel().handle_done_clicked(); }},
        {"screws_tilt_reprobe_cb",
         [](lv_event_t* /*e*/) { get_global_screws_tilt_panel().handle_reprobe_clicked(); }},
        {"screws_tilt_retry_cb",
         [](lv_event_t* /*e*/) { get_global_screws_tilt_panel().handle_retry_clicked(); }},
        {"screws_tilt_share_cb",
         [](lv_event_t* /*e*/) { get_global_screws_tilt_panel().handle_share_clicked(); }},
    });

    // Initialize subjects BEFORE XML creation (bindings resolve at parse time)
    auto& panel = get_global_screws_tilt_panel();
    panel.init_subjects();

    spdlog::debug("[ScrewsTilt] Registered XML event callbacks");
}

// SUBJECT INITIALIZATION (must run BEFORE XML creation)

void ScrewsTiltPanel::init_subjects() {
    if (subjects_initialized_) {
        return;
    }

    // Initialize state subject for state machine visibility
    UI_MANAGED_SUBJECT_INT(state_subject_, 0, "screws_tilt_state", subjects_);

    // Initialize subjects for reactive list rows (4 slots max)
    for (size_t i = 0; i < kMaxScrews; i++) {
        // Initialize char buffers to empty
        screw_name_bufs_[i][0] = '\0';
        screw_adj_bufs_[i][0] = '\0';

        // Build registration names
        char visible_name[32];
        char name_name[32];
        char adj_name[32];
        snprintf(visible_name, sizeof(visible_name), "screw_%zu_visible", i);
        snprintf(name_name, sizeof(name_name), "screw_%zu_name", i);
        snprintf(adj_name, sizeof(adj_name), "screw_%zu_adjustment", i);

        // Init subjects using managed macros - visible defaults to 0 (hidden)
        UI_MANAGED_SUBJECT_INT(screw_visible_subjects_[i], 0, visible_name, subjects_);
        UI_MANAGED_SUBJECT_STRING_N(screw_name_subjects_[i], screw_name_bufs_[i], kScrewNameBufSize,
                                    "", name_name, subjects_);
        UI_MANAGED_SUBJECT_STRING_N(screw_adjustment_subjects_[i], screw_adj_bufs_[i],
                                    kScrewAdjBufSize, "", adj_name, subjects_);
    }

    // Initialize status label subjects
    UI_MANAGED_SUBJECT_STRING(probe_count_subject_, probe_count_buf_, "", "probe_count_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(error_message_subject_, error_message_buf_, "", "error_message_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(recenter_hint_subject_, recenter_hint_buf_, "",
                              "screws_tilt_recenter_hint", subjects_);
    UI_MANAGED_SUBJECT_INT(recenter_hint_available_, 0, "screws_tilt_recenter_available",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(results_is_leveled_subject_, 0, "results_is_leveled", subjects_);
    UI_MANAGED_SUBJECT_STRING(tilt_spread_subject_, tilt_spread_buf_, "", "screws_tilt_spread_text",
                              subjects_);

    UI_MANAGED_SUBJECT_INT(intro_screw_count_, 0, "screws_tilt_intro_count", subjects_);
    // Klipper's own default until the configfile query answers.
    UI_MANAGED_SUBJECT_STRING(intro_thread_, intro_thread_buf_, "CW-M3", "screws_tilt_intro_thread",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(intro_caption_, intro_caption_buf_, "", "screws_tilt_intro_caption",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(intro_time_, intro_time_buf_, "", "screws_tilt_intro_time",
                              subjects_);
    UI_MANAGED_SUBJECT_INT(intro_plate_off_, 0, "screws_tilt_plate_off", subjects_);
    UI_MANAGED_SUBJECT_STRING(intro_step_nums_[0], intro_step_num_bufs_[0], "1",
                              "screws_tilt_step_num_0", subjects_);
    UI_MANAGED_SUBJECT_STRING(intro_step_nums_[1], intro_step_num_bufs_[1], "2",
                              "screws_tilt_step_num_1", subjects_);
    UI_MANAGED_SUBJECT_STRING(intro_step_nums_[2], intro_step_num_bufs_[2], "3",
                              "screws_tilt_step_num_2", subjects_);

    subjects_initialized_ = true;
    spdlog::debug("[ScrewsTilt] Subjects initialized and registered");
}

void ScrewsTiltPanel::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    // SubjectManager handles all subject cleanup via RAII
    subjects_.deinit_all();

    subjects_initialized_ = false;
    spdlog::debug("[ScrewsTiltPanel] Subjects deinitialized");
}

// DESTRUCTOR

ScrewsTiltPanel::~ScrewsTiltPanel() {
    // cleanup() unregisters the overlay instance and sets the cleanup_called_ flag
    // that the panel's deferred probe callbacks check before touching widgets.
    cleanup();

    // Deinitialize subjects to disconnect observers before we're destroyed
    deinit_subjects();
}

// OVERLAYBASE INTERFACE

lv_obj_t* ScrewsTiltPanel::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }
    setup_widgets();
    return overlay_root_;
}

void ScrewsTiltPanel::setup_widgets() {
    if (!overlay_root_) {
        return;
    }

    // Find display elements
    bed_diagram_container_ =
        helix::ui::find_required(overlay_root_, "bed_diagram_container", get_name());
    results_instruction_ =
        helix::ui::find_required(overlay_root_, "results_instruction", get_name());

    screw_dots_[0] = helix::ui::find_required(overlay_root_, "screw_dot_0", get_name());
    screw_dots_[1] = helix::ui::find_required(overlay_root_, "screw_dot_1", get_name());
    screw_dots_[2] = helix::ui::find_required(overlay_root_, "screw_dot_2", get_name());
    screw_dots_[3] = helix::ui::find_required(overlay_root_, "screw_dot_3", get_name());
}

void ScrewsTiltPanel::on_activate() {
    OverlayBase::on_activate();

    // A wake from the screensaver keeps the session: the probe ran on behind
    // it, and on_deactivating() only took down the drawn results.
    if (take_wake()) {
        if (state_ == State::RESULTS) {
            populate_results(screw_results_);
            create_tilt_surface();
        }
        return;
    }

    // Reset for fresh session
    probe_count_ = 0;
    lv_subject_set_int(&results_is_leveled_subject_, 0);
    set_state(State::IDLE);
    clear_results();
    refresh_intro();

    // Refresh the thread pitch each time: it decides how wide the level window
    // is, and the answer arrives well before the first probe completes.
    query_screw_thread();

    spdlog::info("[ScrewsTilt] Activated (probe count reset)");

    // Auto-start probing for testing (env var)
    if (std::getenv("SCREWS_AUTO_START")) {
        spdlog::info("[ScrewsTilt] Auto-starting probe (SCREWS_AUTO_START set)");
        start_probing();
    }
}

void ScrewsTiltPanel::on_deactivating(DeactivateReason reason) {
    // An idle screen is not a walk-away, so the probe keeps running - but the
    // indicators below carry LV_ANIM_REPEAT_INFINITE rotations, and clearing
    // them is what stops those. Leaving them spinning behind the screensaver
    // would burn exactly the CPU the suspend exists to free.
    if (state_ == State::PROBING && reason != DeactivateReason::Suspended) {
        // Cancel ongoing probe via Moonraker
        if (api_) {
            spdlog::info("[ScrewsTilt] Aborting probe on deactivate");
            api_->execute_gcode("ABORT", nullptr, nullptr);
        }
        // Printers whose firmware holds an explicit calibration state (the
        // U1) must be told to leave it, or unrelated operations stay refused.
        // Gated on the dialect so other printers spend no query on a cancel.
        if (client_) {
            screws_tilt::request_exit(*client_, client_->hardware());
        }
    }

    // Leaving for real drops the E-stop and keep-awake holds; a suspend keeps
    // them, since the results (and the turning screws) are still the user's.
    if (reason != DeactivateReason::Suspended) {
        holds_.release();
    }

    // Clean up dynamic indicators. On a suspend this is what stops their
    // rotations; screw_results_ stays, and the wake draws it again.
    clear_results();
    spdlog::debug("[ScrewsTilt] Deactivated");
}

void ScrewsTiltPanel::cleanup() {
    spdlog::debug("[ScrewsTilt] Cleanup called");
    holds_.release();

    // Unregister from NavigationManager
    if (overlay_root_) {
        helix::nav::unregister_overlay(overlay_root_);
    }

    OverlayBase::cleanup();
}

// STATE MANAGEMENT

helix::calibration::StageNeeds ScrewsTiltPanel::stage_needs(State state) {
    return {/*machine_busy=*/state == State::PROBING, /*hands_on=*/state == State::RESULTS};
}

void ScrewsTiltPanel::set_state(State new_state) {
    spdlog::debug("[ScrewsTilt] State change: {} -> {}", static_cast<int>(state_),
                  static_cast<int>(new_state));
    state_ = new_state;
    holds_.apply(stage_needs(new_state));

    // Update subject - XML bindings handle visibility automatically
    // State mapping: 0=IDLE, 1=PROBING, 2=RESULTS, 3=ERROR
    lv_subject_set_int(&state_subject_, static_cast<int>(new_state));
}

// COMMAND HELPERS

void ScrewsTiltPanel::start_probing() {
    ensure_bed_clear_then(lifetime_.token(), [this]() { probe_once_bed_clear(); });
}

void ScrewsTiltPanel::probe_once_bed_clear() {
    if (!api_) {
        spdlog::error("[ScrewsTilt] No API - cannot probe");
        on_screws_tilt_error(lv_tr("Internal error: API not available"));
        return;
    }

    probe_count_++;
    set_state(State::PROBING);

    spdlog::info("[ScrewsTilt] Starting probe #{}", probe_count_);

    if (client_ && screws_tilt::homes_itself(client_->hardware())) {
        start_screws_tilt_command();
        return;
    }

    ensure_homed_then(
        api_, lifetime_,
        [this]() {
            if (cleanup_called())
                return;
            if (state_ != State::PROBING)
                return;
            spdlog::info("[ScrewsTilt] Proceeding to screws tilt");
            start_screws_tilt_command();
        },
        [this](const MoonrakerError& err) {
            if (cleanup_called())
                return;
            if (state_ != State::PROBING)
                return;
            std::string msg = (err.type == MoonrakerErrorType::TIMEOUT)
                                  ? lv_tr("Homing timed out — printer may still be homing")
                                  : std::string(lv_tr("Homing failed: ")) + err.message;
            on_screws_tilt_error(msg);
        },
        // Every probe after the first follows screw turns, which move the bed
        // under a Z that still reads homed. Only Z needs measuring again.
        HomingPolicy::RehomeZ);
}

void ScrewsTiltPanel::start_screws_tilt_command() {
    auto token = lifetime_.token();
    api_->advanced().calculate_screws_tilt(
        [this, token](const std::vector<ScrewTiltResult>& results) {
            token.defer("ScrewsTilt::results", [this, results]() {
                if (cleanup_called())
                    return;
                if (state_ != State::PROBING)
                    return;
                on_screws_tilt_results(results);
            });
        },
        [this, token](const MoonrakerError& err) {
            auto msg = err.message;
            token.defer("ScrewsTilt::error", [this, msg]() {
                if (cleanup_called())
                    return;
                if (state_ != State::PROBING)
                    return;
                on_screws_tilt_error(msg);
            });
        });
}

void ScrewsTiltPanel::cancel_probing() {
    spdlog::info("[ScrewsTilt] Probing cancelled by user");
    // The run is cancelled from the UI side; a firmware that holds an
    // explicit calibration state (the U1) needs the gated exit or it stays
    // in it, refusing unrelated operations. Gated on the dialect so other
    // printers spend no query per cancel.
    if (client_) {
        screws_tilt::request_exit(*client_, client_->hardware());
    }
    set_state(State::IDLE);
}

// RESULT CALLBACKS

void ScrewsTiltPanel::on_screws_tilt_results(const std::vector<ScrewTiltResult>& results) {
    spdlog::info("[ScrewsTilt] Received {} screw results", results.size());

    screw_results_ = results;
    level_report_ = evaluate_screw_level(results, screw_pitch_mm_);

    // Surface an unreadable adjustment rather than skipping the screw, which
    // would read as a level bed — we cannot judge a bed we cannot parse.
    if (level_report_.verdict == ScrewLevelVerdict::PARSE_ERROR) {
        spdlog::error("[ScrewsTilt] Unreadable screw result ({}) — cannot judge level",
                      level_report_.parse_error);
        on_screws_tilt_error(lv_tr("Could not read the screw adjustments from the printer"));
        return;
    }

    spdlog::info("[ScrewsTilt] Spread {} min vs {} min tolerance (pitch {:.1f}mm/turn)",
                 level_report_.spread_minutes, level_report_.tolerance_minutes, screw_pitch_mm_);

    // Behind the screensaver nothing is drawn (the indicators spin forever);
    // the wake draws screw_results_.
    if (!suspended()) {
        populate_results(results);
    }

    // Always show RESULTS state — success banner shown via results_is_leveled subject
    bool all_level = level_report_.is_level();
    lv_subject_set_int(&results_is_leveled_subject_, all_level ? 1 : 0);

    if (all_level) {
        char buf[64];
        snprintf(buf, sizeof(buf),
                 helix::ui::tr_plural("Completed in %d probe", "Completed in %d probes",
                                      static_cast<uint64_t>(probe_count_)),
                 probe_count_);
        lv_subject_set_string(&probe_count_subject_, buf);
    }

    set_state(State::RESULTS);
    if (api_) {
        helix::calibration::CalibrationHistory::instance().record(*api_, "bed_screws", "",
                                                                  nlohmann::json::object());
    }
    // Only once the results view is shown does the diagram have a size to render at.
    if (!suspended()) {
        create_tilt_surface();
    }
}

void ScrewsTiltPanel::on_screws_tilt_error(const std::string& message) {
    spdlog::error("[ScrewsTilt] Error: {}", message);

    std::string clean = MoonrakerError::friendly_error_line(message);
    // The XML label binds to this subject and carries no static text, so an
    // empty string would render a blank body under "Probing Failed". Klipper can
    // hand us a message that sanitizes away to nothing, and a stale message from
    // the previous run must not survive either.
    if (clean.empty()) {
        clean = lv_tr("An error occurred during probing.");
    }
    lv_subject_set_string(&error_message_subject_, clean.c_str());
    // A run that failed produced no results, so Retry is not a second probe.
    if (probe_count_ > 0) {
        probe_count_--;
    }
    set_state(State::ERROR);
}

// UI UPDATE HELPERS

void ScrewsTiltPanel::populate_results(const std::vector<ScrewTiltResult>& results) {
    clear_results();

    // Store results first so the level report lines up with them
    screw_results_ = results;

    // Klipper reports every screw against screw1 and treats that as fixed, but the
    // adjustment vector is only defined up to a uniform translation. When the other
    // screws already agree with each other, moving the datum alone does the same job
    // with one turn instead of three. Shown ALONGSIDE Klipper's numbers, never
    // instead of them, so the panel stays cross-checkable against Fluidd/console.
    const ScrewRecenterHint hint = suggest_screw_recentering(results, level_report_);
    if (hint.available && hint.screw_index < results.size()) {
        snprintf(recenter_hint_buf_, kRecenterHintBufSize, "%s: %s %s",
                 lv_tr("Or instead of turning the others"),
                 results[hint.screw_index].display_name().c_str(),
                 describe_screw_turn(hint.signed_minutes, hint.tighten).c_str());
        lv_subject_set_string(&recenter_hint_subject_, recenter_hint_buf_);
        spdlog::info("[ScrewsTilt] Re-centring hint: {} instead of {} screws", recenter_hint_buf_,
                     hint.replaces);
    }
    lv_subject_set_int(&recenter_hint_available_, hint.available ? 1 : 0);

    // Update subjects for reactive list rows (XML handles the UI)
    const std::optional<float> reference_z = reference_screw_z(results);
    for (size_t i = 0; i < kMaxScrews; i++) {
        if (i < results.size()) {
            const auto& screw = results[i];
            bool in_spec = i < level_report_.in_spec.size() && level_report_.in_spec[i];
            bool is_worst = (i == level_report_.worst_index && !screw.is_reference && !in_spec);

            // Copy strings into fixed buffers (LVGL string subjects require stable storage)
            snprintf(screw_name_bufs_[i], kScrewNameBufSize, "%s", screw.display_name().c_str());
            // Use friendly adjustment text (e.g., "Tighten 1/4 turn" instead of "CW 00:18")
            snprintf(screw_adj_bufs_[i], kScrewAdjBufSize, "%s",
                     screw.friendly_adjustment(in_spec, reference_z).c_str());

            // Update subjects - this triggers XML binding updates
            lv_subject_set_int(&screw_visible_subjects_[i], 1); // Show row
            lv_subject_set_string(&screw_name_subjects_[i], screw_name_bufs_[i]);
            lv_subject_set_string(&screw_adjustment_subjects_[i], screw_adj_bufs_[i]);

            // Update dot color (not bindable via subject, so do directly)
            if (screw_dots_[i]) {
                lv_obj_set_style_bg_color(screw_dots_[i],
                                          get_adjustment_color(screw, in_spec, is_worst), 0);
            }

            // Create bed diagram indicator (position varies, so still dynamic)
            create_screw_indicator(i, screw, in_spec, is_worst);
        } else {
            // Hide unused rows
            lv_subject_set_int(&screw_visible_subjects_[i], 0);
        }
    }

    update_screw_diagram();
}

void ScrewsTiltPanel::clear_results() {
    // Deferred: results arrive inside a queued UI-update batch, where a
    // synchronous delete corrupts LVGL's event list.
    helix::ui::safe_delete_deferred(tilt_surface_);
    lv_subject_set_string(&tilt_spread_subject_, "");

    // Clear bed diagram indicators (dynamically positioned)
    for (auto& indicator : screw_indicators_) {
        helix::ui::safe_delete_deferred(indicator);
    }
    screw_indicators_.clear();

    // Hide all list rows via subjects (reactive pattern)
    for (size_t i = 0; i < kMaxScrews; i++) {
        lv_subject_set_int(&screw_visible_subjects_[i], 0);
    }
}

namespace {

/// Grid cells per side: a sense of scale across the bed, not real positions.
constexpr int kTiltGridDivisions = 6;

void tilt_surface_delete_cb(lv_event_t* e) {
    lv_obj_t* image = lv_event_get_target_obj(e);
    auto* buf = static_cast<lv_draw_buf_t*>(const_cast<void*>(lv_image_get_src(image)));
    helix::safe_draw_buf_destroy(buf, "tilt_surface_buf");
}

} // namespace

void ScrewsTiltPanel::create_tilt_surface() {
    if (!bed_diagram_container_) {
        return;
    }
    const double tolerance_mm = static_cast<double>(level_report_.tolerance_minutes) /
                                kScrewMinutesPerTurn * screw_pitch_mm_;
    const helix::ScrewTiltSurface surface =
        helix::fit_screw_tilt_surface(screw_results_, tolerance_mm);
    if (!surface.valid) {
        return;
    }
    snprintf(tilt_spread_buf_, kTiltSpreadBufSize, "%s",
             fmt::format(fmt::runtime(lv_tr("Corners differ by {} mm")),
                         fmt::format("{:.2f}", surface.spread_mm))
                 .c_str());
    lv_subject_set_string(&tilt_spread_subject_, tilt_spread_buf_);

    // Rendered at the box's own size: a stretched image samples past its edges
    // and bleeds the opposite corner's colour into each one.
    lv_obj_update_layout(bed_diagram_container_);
    const int32_t w = lv_obj_get_content_width(bed_diagram_container_);
    const int32_t h = lv_obj_get_content_height(bed_diagram_container_);
    if (w < 2 || h < 2) {
        return;
    }
    lv_draw_buf_t* buf = lv_draw_buf_create(w, h, LV_COLOR_FORMAT_RGB565, 0);
    if (!buf) {
        spdlog::error("[ScrewsTilt] Failed to create {}x{} tilt surface buffer", w, h);
        return;
    }
    // Interior lines only: the box edge already frames the bed.
    auto on_grid_line = [](int32_t pos, int32_t size) {
        for (int i = 1; i < kTiltGridDivisions; i++) {
            if (pos == size * i / kTiltGridDivisions) {
                return true;
            }
        }
        return false;
    };
    for (int32_t y = 0; y < h; y++) {
        auto* row = reinterpret_cast<uint16_t*>(buf->data + y * buf->header.stride);
        const double v = 1.0 - static_cast<double>(y) / (h - 1); // rear of the bed on top
        const bool grid_row = on_grid_line(y, h);
        for (int32_t x = 0; x < w; x++) {
            lv_color_t c =
                bed_mesh_gradient_height_to_color(surface.z_at(static_cast<double>(x) / (w - 1), v),
                                                  surface.color_min, surface.color_max);
            if (grid_row || on_grid_line(x, w)) {
                c = lv_color_mix(lv_color_black(), c, LV_OPA_40);
            }
            row[x] = lv_color_to_u16(c);
        }
    }

    tilt_surface_ = lv_image_create(bed_diagram_container_);
    lv_obj_add_event_cb(tilt_surface_, tilt_surface_delete_cb, LV_EVENT_DELETE, nullptr);
    lv_image_set_src(tilt_surface_, buf);
    lv_obj_set_style_radius(tilt_surface_,
                            lv_obj_get_style_radius(bed_diagram_container_, LV_PART_MAIN), 0);
    lv_obj_set_style_image_opa(tilt_surface_, LV_OPA_50, 0); // a backdrop to the screw icons
    lv_obj_set_clickable(tilt_surface_, false);
    lv_obj_move_to_index(tilt_surface_, 0); // beneath the screw indicators
}

/**
 * @brief Create a screw indicator widget for the bed diagram
 *
 * Uses LVGL alignment to position indicators at corners rather than
 * complex coordinate math. This is more robust and works regardless
 * of container size.
 */
// Animation callback for rotating icons
static void rotation_anim_cb(void* var, int32_t value) {
    lv_obj_set_style_transform_rotation(static_cast<lv_obj_t*>(var), value, 0);
}

void ScrewsTiltPanel::create_screw_indicator(size_t index, const ScrewTiltResult& screw,
                                             bool in_spec, bool is_worst) {
    if (!bed_diagram_container_) {
        return;
    }

    const lv_color_t fill = get_adjustment_color(screw, in_spec, is_worst);
    // The severity fill is an accent, so the glyph starts from the palette text color
    // and shifts toward its pole as 4:1 needs
    const lv_color_t glyph_color =
        theme_manager_get_contrast_adjusted_text(theme_manager_get_color("text"), fill);
    const std::string fill_hex = fmt::format("0x{:06x}", lv_color_to_u32(fill) & 0xFFFFFF);
    const std::string glyph_hex = fmt::format("0x{:06x}", lv_color_to_u32(glyph_color) & 0xFFFFFF);

    // Nothing for the user to turn on a settled screw: the reference screw, or one
    // already inside the level window. NOT `in_spec` alone - the reference is
    // measured against the spread's midpoint and lands out of spec on a one-sided
    // tilt, where it would draw as a spinning "loosen" arrow inside a green circle.
    const bool settled = screw_is_settled(screw, in_spec);
    // Klipper's CW/CCW, which does not say tighten or loosen
    const bool is_clockwise = screw.adjustment.find("CW") == 0 && screw.adjustment.find("CCW") != 0;
    const char* glyph =
        settled ? "#icon_check" : (is_clockwise ? "#icon_rotate_right" : "#icon_rotate_left");

    const char* attrs[] = {
        "fill",         fill_hex.c_str(),     "glyph_color", glyph_hex.c_str(), "glyph", glyph,
        "border_width", is_worst ? "3" : "2", nullptr};
    auto* indicator =
        static_cast<lv_obj_t*>(lv_xml_create(bed_diagram_container_, "screw_indicator", attrs));
    if (!indicator) {
        spdlog::warn("[ScrewsTilt] screw_indicator create failed for {}", screw.screw_name);
        return;
    }

    spdlog::debug("[ScrewsTilt] Indicator {} ({}): color={}, is_worst={}", index, screw.screw_name,
                  fill_hex, is_worst);

    lv_obj_t* label = lv_obj_find_by_name(indicator, "screw_glyph");
    if (!settled && label) {
        // Spin the arrow continuously with linear easing, in its own direction
        lv_anim_t anim;
        lv_anim_init(&anim);
        lv_anim_set_var(&anim, label);
        lv_anim_set_exec_cb(&anim, rotation_anim_cb);
        lv_anim_set_path_cb(&anim, lv_anim_path_linear);
        lv_anim_set_duration(&anim, 2000); // 2 seconds per rotation
        lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);

        if (is_clockwise) {
            lv_anim_set_values(&anim, 0, 3600); // 0 to 360 degrees (LVGL uses 0.1 degree units)
        } else {
            lv_anim_set_values(&anim, 3600, 0); // 360 to 0 degrees (reverse)
        }

        lv_anim_start(&anim);
    }

    screw_indicators_.emplace_back(indicator);
}

/**
 * @brief Position screw indicators using LVGL alignment
 *
 * Maps screw positions to corner alignments based on their relative positions
 * on the bed. This is simpler and more reliable than coordinate math.
 */
void ScrewsTiltPanel::update_screw_diagram() {
    if (!bed_diagram_container_ || screw_results_.empty()) {
        return;
    }

    // Force layout calculation
    lv_obj_update_layout(bed_diagram_container_);

    // Find bed bounds
    float min_x = screw_results_[0].x_pos;
    float max_x = screw_results_[0].x_pos;
    float min_y = screw_results_[0].y_pos;
    float max_y = screw_results_[0].y_pos;

    for (const auto& screw : screw_results_) {
        min_x = std::min(min_x, screw.x_pos);
        max_x = std::max(max_x, screw.x_pos);
        min_y = std::min(min_y, screw.y_pos);
        max_y = std::max(max_y, screw.y_pos);
    }

    float center_x = (min_x + max_x) / 2.0f;
    float center_y = (min_y + max_y) / 2.0f;

    // Position indicators using alignment based on quadrant
    for (size_t i = 0; i < screw_results_.size() && i < screw_indicators_.size(); i++) {
        const auto& screw = screw_results_[i];
        lv_obj_t* indicator = screw_indicators_[i];

        // Determine quadrant and set alignment
        bool is_left = screw.x_pos < center_x;
        bool is_front = screw.y_pos < center_y; // Front = lower Y in bed coords

        lv_align_t align;
        if (is_left && is_front) {
            align = LV_ALIGN_BOTTOM_LEFT;
        } else if (!is_left && is_front) {
            align = LV_ALIGN_BOTTOM_RIGHT;
        } else if (is_left && !is_front) {
            align = LV_ALIGN_TOP_LEFT;
        } else {
            align = LV_ALIGN_TOP_RIGHT;
        }

        // Apply alignment with small offset from edges
        lv_obj_align(indicator, align, 0, 0);

        spdlog::debug("[ScrewsTilt] {} -> {} (x:{:.0f}, y:{:.0f})", screw.screw_name,
                      is_left ? (is_front ? "bottom_left" : "top_left")
                              : (is_front ? "bottom_right" : "top_right"),
                      screw.x_pos, screw.y_pos);
    }
}

lv_color_t ScrewsTiltPanel::get_adjustment_color(const ScrewTiltResult& screw, bool in_spec,
                                                 bool is_worst_screw) const {
    // Helper to get color from globals.xml constant
    auto get_theme_color = [](const char* const_name) -> lv_color_t {
        const char* hex = lv_xml_get_const(nullptr, const_name);
        if (hex) {
            return theme_manager_parse_hex_color(hex);
        }
        return theme_manager_get_color(const_name); // Fallback to direct token lookup
    };

    if (screw_is_settled(screw, in_spec)) {
        return get_theme_color("success");
    }

    if (is_worst_screw) {
        // Highlight the worst screw with primary color (bright, attention-grabbing)
        return get_theme_color("primary");
    }

    // Both thresholds derive from the same pitch-aware helper, so a coarse
    // thread never gets a wider window than a fine one.
    if (screw.adjustment_minutes() <= screw_severe_adjustment_minutes(screw_pitch_mm_)) {
        return get_theme_color("warning");
    }

    return get_theme_color("danger");
}

// CONFIG QUERY

void ScrewsTiltPanel::query_screw_thread() {
    if (!client_) {
        return;
    }

    // Query configfile.settings.screws_tilt_adjust for the bed screw thread.
    // `settings` (not `config`) so Klipper's own default is present even when
    // the user never spelled screw_thread out in printer.cfg.
    json params = {{"objects", json::object({{"configfile", {"settings"}}})}};

    auto token = lifetime_.token();
    client_->send_jsonrpc("printer.objects.query", params, [this, token](const json& response) {
        // L081 Mechanism C: hop to the main thread before touching members.
        token.defer("ScrewsTilt::screw_thread", [this, response = std::move(response)]() {
            if (cleanup_called()) {
                return;
            }
            // const operator[] on a missing key asserts rather than throws,
            // so the chain has to be guarded level by level.
            const json* settings_obj =
                helix::json_util::find_path(response, "result", "status", "configfile", "settings");
            if (!settings_obj || !settings_obj->is_object()) {
                spdlog::debug("[ScrewsTilt] No configfile settings — assuming {:.1f}mm/turn",
                              screw_pitch_mm_);
                return;
            }

            const auto& settings = *settings_obj;
            // Upstream first, then the U1's own module, which carries the
            // same screw_thread key. No U1 config spells it yet; the default
            // stands until one does, and only the displayed turn count would
            // move - the level verdict is pitch-invariant.
            const json* thread_value = nullptr;
            int screws = 0;
            for (const char* section_name : screws_tilt::config_section_names()) {
                auto* section = helix::json_util::find_object(settings, section_name);
                if (section == nullptr) {
                    continue;
                }
                screws = std::max(screws, screws_tilt::config_screw_count(*section));
                const auto screw_thread = section->find("screw_thread");
                if (!thread_value && screw_thread != section->end() && screw_thread->is_string()) {
                    thread_value = &*screw_thread;
                }
            }
            lv_subject_set_int(&intro_screw_count_, screws);
            if (!thread_value) {
                spdlog::debug("[ScrewsTilt] No screw_thread key — assuming {:.1f}mm/turn",
                              screw_pitch_mm_);
                return;
            }

            std::string thread = thread_value->get<std::string>();
            screw_pitch_mm_ = screw_thread_pitch_mm(thread);
            snprintf(intro_thread_buf_, sizeof(intro_thread_buf_), "%s", thread.c_str());
            lv_subject_set_string(&intro_thread_, intro_thread_buf_);
            spdlog::info("[ScrewsTilt] screw_thread={} -> {:.1f}mm/turn, level window {} min",
                         thread, screw_pitch_mm_, screw_level_tolerance_minutes(screw_pitch_mm_));
        });
    });
}

void ScrewsTiltPanel::refresh_intro() {
    // Text set from C++ follows the language each time the intro opens.
    const auto when = helix::calibration::last_run_month_day("bed_screws");
    const std::string caption =
        when ? fmt::format(lv_tr("Checked {} · shows how far to turn each screw"), *when)
             : std::string(lv_tr("Shows how far to turn each screw"));
    snprintf(intro_caption_buf_, sizeof(intro_caption_buf_), "%s", caption.c_str());
    lv_subject_set_string(&intro_caption_, intro_caption_buf_);

    const std::string time = helix::calibration::time_you_line(
        helix::calibration::step_default_minutes(helix::calibration::StepKind::BedScrews));
    snprintf(intro_time_buf_, sizeof(intro_time_buf_), "%s", time.c_str());
    lv_subject_set_string(&intro_time_, intro_time_buf_);

    // The plate step leads the list, so the steps after it count from 2.
    const bool plate_off = client_ && screws_tilt::plate_must_be_off(client_->hardware());
    lv_subject_set_int(&intro_plate_off_, plate_off ? 1 : 0);
    for (int i = 0; i < 3; ++i) {
        snprintf(intro_step_num_bufs_[i], sizeof(intro_step_num_bufs_[i]), "%d",
                 i + (plate_off ? 2 : 1));
        lv_subject_set_string(&intro_step_nums_[i], intro_step_num_bufs_[i]);
    }
}

// EVENT HANDLERS

void ScrewsTiltPanel::handle_start_clicked() {
    spdlog::debug("[ScrewsTilt] Start clicked");
    start_probing();
}

void ScrewsTiltPanel::handle_cancel_clicked() {
    spdlog::debug("[ScrewsTilt] Cancel clicked");
    cancel_probing();
}

void ScrewsTiltPanel::handle_reprobe_clicked() {
    spdlog::debug("[ScrewsTilt] Re-probe clicked");
    start_probing();
}

void ScrewsTiltPanel::handle_done_clicked() {
    spdlog::debug("[ScrewsTilt] Done clicked");
    probe_count_ = 0;
    clear_results();
    set_state(State::IDLE);
    helix::nav::go_back();
}

void ScrewsTiltPanel::handle_retry_clicked() {
    spdlog::debug("[ScrewsTilt] Retry clicked");
    start_probing();
}

void ScrewsTiltPanel::handle_share_clicked() {
    spdlog::debug("[ScrewsTilt] Share clicked ({} results)", screw_results_.size());
    if (screw_results_.empty()) {
        return;
    }
    // One-shot modal owned by ModalStack: freed when its entry goes (#1382).
    auto modal = std::make_unique<helix::ui::ScrewsTiltShareModal>(screw_results_);
    if (modal->show_modal(nullptr)) {
        lv_obj_t* backdrop = modal->backdrop();
        ModalStack::instance().assume_ownership(backdrop, std::move(modal));
    }
    // A failed show leaves the unique_ptr to free the instance.
}

ScrewsTiltPanel& get_global_screws_tilt_panel() {
    return helix::lazy_global<ScrewsTiltPanel>("ScrewsTiltPanel");
}

namespace helix::ui {

void open_screws_tilt_panel(lv_obj_t* parent_screen) {
    auto& panel = get_global_screws_tilt_panel();
    panel.set_client(get_moonraker_client(), get_moonraker_api());
    panel.show(parent_screen);
}

} // namespace helix::ui
