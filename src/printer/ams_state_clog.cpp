// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file ams_state_clog.cpp
 * @brief AmsState: the clog detection meter subjects
 *
 * One of the files AmsState's definitions are split across by concern; the
 * class and its threading contract are in ams_state.h.
 */

#include "ams_state.h"
#include "ams_state_internal.h"
#include "app_globals.h"
#include "clog_meter_geometry.h"
#include "core/observer_factory.h"
#include "core/text_io.h"
#include "filament_sensor_manager.h"
#include "lvgl.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace helix {
using ams_state_detail::assert_main_thread;
using ams_state_detail::copy_string_if_changed;

namespace {

/// One clog-meter sample, before it is published. The text buffers are sized
/// with the subject buffers they feed: translated mode names and endpoint
/// labels run past the ASCII lengths (ru "Засор: вручную" = 24B, "СПУТЫВАНИЕ" =
/// 20B) and snprintf would clip mid-codepoint.
struct ClogReading {
    int mode = 0;
    int value = 0;
    int warning = 0;
    int danger_pct = 75;
    int peak_pct = 0;
    int peak_lo_pct = 0;
    char mode_text[32] = "";
    char center[32] = "";
    char left[24] = "";
    char right[24] = "";
};

/// Copy @p src into @p dst, clipped on a codepoint boundary rather than
/// mid-character the way snprintf would clip a long translation.
template <size_t N> void copy_utf8(char (&dst)[N], std::string_view src) {
    const auto clipped = text_io::utf8_prefix(src, N - 1);
    std::memcpy(dst, clipped.data(), clipped.size());
    dst[clipped.size()] = '\0';
}

/// The clog detector's reading. Priority: flowguard > encoder > buffer_fault >
/// legacy > motion sensor > none. Source override: 0=auto (use priority),
/// 1=encoder, 2=flowguard, 3=buffer fault; a forced source is used only if this snapshot
/// has it. The motion sensor is not a pickable source: it stands in only on a
/// printer with no detector the backend reports, whatever the override says.
ClogReading detector_reading(const AmsState::ClogInputs& in, int source_override) {
    // Every text slot below has exactly one job, and no slot repeats another:
    //   mode_text   what is measuring, and nothing else. It is drawn beside a
    //               15%-wide swatch in ams_loaded_card, where the column is
    //               content-sized: anything appended here (a detection length,
    //               a buffer state) steals width from the material name
    //               and clips it. Keep it to the source's name.
    //   center      the one number that matters
    //   left/right  the two ends of the axis the fill moves along, and only
    //               where those ends mean different things — a linear mode
    //               fills from nothing, which the empty labels leave unsaid so
    //               the track gets the width instead
    // Severity is not a slot at all: clog_meter_status drives a glyph.
    ClogReading r;
    const auto& sources = in.sources;
    const bool forced = source_override >= 1 && source_override <= 3;
    const bool use_encoder = sources.encoder && (!forced || source_override == 1);
    const bool use_flowguard = sources.flowguard && (!forced || source_override == 2);
    const bool use_buffer_fault = sources.buffer_fault && (!forced || source_override == 3);

    if (use_flowguard) {
        // Flowguard mode: bidirectional (-100 to +100)
        r.mode = 2;
        r.value = static_cast<int>(in.flowguard.level * 100.0f);
        r.value = std::clamp(r.value, -100, 100);

        // A named trigger is Flowguard saying it has tripped.
        if (!in.flowguard.trigger.empty()) {
            r.warning = 1;
        }

        snprintf(r.mode_text, sizeof(r.mode_text), "FlowGuard");

        r.danger_pct = 80;
        // Each end keeps its own high-water mark: max_clog toward CLOG on the
        // right, max_tangle (reported negative) toward TANGLE on the left.
        r.peak_pct = static_cast<int>(std::abs(in.flowguard.max_clog) * 100);
        r.peak_lo_pct = static_cast<int>(std::abs(in.flowguard.max_tangle) * 100);
        snprintf(r.center, sizeof(r.center), "%+d%%", static_cast<int>(in.flowguard.level * 100));
        snprintf(r.left, sizeof(r.left), "%s", lv_tr("TANGLE"));
        snprintf(r.right, sizeof(r.right), "%s", lv_tr("CLOG"));

    } else if (use_encoder) {
        // Encoder mode: 0-100 clog percentage
        r.mode = 1;
        r.value = in.encoder.get_clog_pct();
        r.warning = in.encoder.is_warning() ? 1 : 0;

        // Source, then how it is armed. The detection length is appended below
        // once it is known to be real — it is configuration, not a scale end.
        if (in.encoder.detection_mode == 2) {
            snprintf(r.mode_text, sizeof(r.mode_text), "%s", lv_tr("Clog Auto"));
        } else if (in.encoder.detection_mode == 1) {
            snprintf(r.mode_text, sizeof(r.mode_text), "%s", lv_tr("Clog Manual"));
        } else {
            snprintf(r.mode_text, sizeof(r.mode_text), "%s", lv_tr("Clog"));
        }

        float det_len = in.encoder.detection_length;
        float headroom = in.encoder.headroom;
        float desired = in.encoder.desired_headroom;
        float min_headroom = in.encoder.min_headroom;
        if (!in.encoder.tracking && !in.encoder.triggered) {
            // Enabled but not counting: a clog now would go unnoticed.
            // Nothing is approaching a threshold, so no danger band either.
            r.value = helix::ui::kClogMeterOffValue;
            r.warning = 0;
            r.danger_pct = 100;
            r.peak_pct = 0;
            copy_utf8(r.center, lv_tr("Disarmed"));
        } else if (det_len > 0) {
            r.danger_pct = static_cast<int>((1.0f - desired / det_len) * 100);
            r.peak_pct = static_cast<int>((1.0f - min_headroom / det_len) * 100);
            snprintf(r.center, sizeof(r.center), "%.1fmm", headroom);
        } else {
            r.danger_pct = 75;
            r.peak_pct = r.value;
            snprintf(r.center, sizeof(r.center), "---");
        }
        // Linear: the fill grows from nothing, so the ends say nothing.

    } else {
        // Buffer fault detection (buffer_health is per-unit, not per-slot)
        if (use_buffer_fault && in.fault_buffer) {
            const BufferHealth& health = *in.fault_buffer;
            r.mode = 3;
            float dist = health.distance_to_fault;

            const bool tracking = health.is_tracking();
            if (!tracking) {
                // Negative = fault timer stopped, counter stale (normal operation)
                // Above max = just reset or not yet tracking
                r.value = 0;
                r.warning = 0;
            } else {
                // Actively counting down: 0=fault imminent, max_dist=safe
                r.value = health.danger_value();
                r.warning = health.is_warning() ? 1 : 0;
            }

            const char* label = ams_type_traits(in.type).buffer_fault_label;
            snprintf(r.mode_text, sizeof(r.mode_text), "%s",
                     label ? lv_tr(label) : lv_tr("Buffer"));

            r.danger_pct = BufferHealth::kWarningDangerPct;
            r.peak_pct = r.value;
            // Not tracking leaves the centre empty, which is the state
            // clog_meter_is_safe() stands the check icon in for.
            if (tracking) {
                snprintf(r.center, sizeof(r.center), "%.0fmm", dist);
            }
            // Linear: the fill grows from nothing, so the ends say nothing.
        }

        // Legacy fallback: clog_detection enabled but no encoder_info
        if (r.mode == 0 && in.clog_detection > 0) {
            r.mode = 1;
            r.value = 0; // No headroom data, so there is no clog% to plot
            if (in.clog_detection == 2) {
                snprintf(r.mode_text, sizeof(r.mode_text), "%s", lv_tr("Clog Auto"));
            } else {
                snprintf(r.mode_text, sizeof(r.mode_text), "%s", lv_tr("Clog Manual"));
            }
            // Flow rate is all this path has; it is the reading, so it goes in
            // the centre rather than into a slot of its own.
            if (in.encoder_flow_rate >= 0) {
                snprintf(r.center, sizeof(r.center), "%d%%", in.encoder_flow_rate);
            } else {
                snprintf(r.center, sizeof(r.center), "---");
            }
            // Legacy: use defaults (danger_pct=75, peak_pct=0, empty labels)
        }
    }

    const bool backend_detector = sources.flowguard || sources.encoder || sources.buffer_fault;
    const auto& motion = in.motion;
    if (r.mode == 0 && !backend_detector && motion) {
        // A state, not a gauge (#1823): Klipper reports only whether the
        // sensor is armed and whether it has seen filament move.
        using helix::ui::ClogMeterMode;
        r.mode = static_cast<int>(ClogMeterMode::Motion);
        r.danger_pct = 0;
        r.peak_pct = 0;
        copy_utf8(r.mode_text, motion->sensor_name);
        r.value = helix::ui::motion_sensor_value(motion->armed, motion->filament_moving,
                                                 in.print_running);
        if (r.value == helix::ui::kMotionDisarmedValue) {
            copy_utf8(r.center, lv_tr("Disarmed"));
        } else if (r.value == helix::ui::kMotionJammedValue) {
            r.warning = 1;
            // Nothing moves because the spool ran out, not because it is stuck.
            copy_utf8(r.center, in.feeder_empty ? lv_tr("Empty") : lv_tr("Jammed"));
        }
        // Moving: the status glyph's check says it, so the centre stays empty.
    }

    return r;
}

/// detector_reading() under a meter's config: @p danger_threshold, when set,
/// moves where a gauge's danger zone starts; a state has no zone to move.
ClogReading configured_reading(const AmsState::ClogInputs& in, int source, int danger_threshold) {
    ClogReading r = detector_reading(in, source);
    // An Off reading approaches nothing, so it keeps its empty danger band.
    const bool off = helix::ui::clog_meter_status(r.mode, r.value, r.warning, r.danger_pct) ==
                     helix::ui::ClogMeterStatus::Off;
    if (danger_threshold > 0 && !helix::ui::clog_meter_is_state(r.mode) && !off) {
        r.danger_pct = danger_threshold;
    }
    return r;
}

void publish(const AmsState::ClogMeterSubjects& s, const ClogReading& r) {
    lv_subject_set_int(s.mode, r.mode);
    lv_subject_set_int(s.value, r.value);
    lv_subject_set_int(s.warning, r.warning);
    // Severity is derived, not authored per source, so every source lands on
    // the same rule, with any threshold override already folded in.
    lv_subject_set_int(s.status, static_cast<int>(helix::ui::clog_meter_status(
                                     r.mode, r.value, r.warning, r.danger_pct)));
    lv_subject_set_int(s.safe, helix::ui::clog_meter_is_safe(r.mode, r.value) ? 1 : 0);
    copy_string_if_changed(s.mode_text, r.mode_text);
    lv_subject_set_int(s.danger_pct, r.danger_pct);
    lv_subject_set_int(s.peak_pct, r.peak_pct);
    if (s.peak_lo_pct) {
        lv_subject_set_int(s.peak_lo_pct, r.peak_lo_pct);
    }
    copy_string_if_changed(s.center_text, r.center);
    copy_string_if_changed(s.label_left, r.left);
    copy_string_if_changed(s.label_right, r.right);
}

} // namespace

AmsState::ClogMeterSubjects AmsState::clog_meter_subjects() {
    return {&clog_meter_mode_,       &clog_meter_value_,       &clog_meter_warning_,
            &clog_meter_status_,     &clog_meter_mode_text_,   &clog_meter_danger_pct_,
            &clog_meter_peak_pct_,   &clog_meter_peak_lo_pct_, &clog_meter_center_text_,
            &clog_meter_label_left_, &clog_meter_label_right_, &clog_meter_safe_};
}

void AmsState::sync_clog_meter_from_info(const AmsSystemInfo& info) {
    // During a load half nothing is seated: the lane being loaded is the one moving.
    const int active_lane = info.current_slot >= 0     ? info.current_slot
                            : info.loading_slot() >= 0 ? info.loading_slot()
                                                       : info.current_tool;
    ClogInputs in;
    in.sources = info.clog_sources();
    in.flowguard = info.flowguard_info;
    in.encoder = info.encoder_info;
    for (const auto& unit : info.units) {
        if (unit.buffer_health && unit.buffer_health->fault_detection_enabled) {
            in.fault_buffer = unit.buffer_health;
            break;
        }
    }
    in.type = info.type;
    in.clog_detection = info.clog_detection;
    in.encoder_flow_rate = info.encoder_flow_rate;
    in.motion =
        FilamentSensorManager::instance().clog_motion_sensor(active_lane, info.external_spool_only);
    in.print_running = print_job_running(get_printer_state().print_state().get_print_lifecycle());
    in.feeder_empty = lv_subject_get_int(&active_tool_port_present_) == 0;
    clog_inputs_ = std::move(in);

    const ClogReading r = configured_reading(clog_inputs_, 0, 0);
    publish(clog_meter_subjects(), r);

    const auto& fg = info.flowguard_info;
    const auto& tp = info.tangle_prevention;
    const auto note = helix::ui::clog_meter_note(!fg.trigger.empty(), !fg.reason.empty(),
                                                 tp.present && tp.active, tp.present && tp.boosted);
    // Only the trip reason is data; the tangle phrases are translated in the XML.
    const char* note_text = note == helix::ui::ClogNote::TripReason ? fg.reason.c_str() : "";
    lv_subject_set_int(&clog_meter_note_kind_, static_cast<int>(note));
    copy_string_if_changed(&clog_meter_note_text_, note_text);

    spdlog::trace("[AMS State] Synced clog meter - mode={}, value={}, warning={}", r.mode, r.value,
                  r.warning);
    lv_subject_set_int(&clog_meter_revision_, lv_subject_get_int(&clog_meter_revision_) + 1);
}

void AmsState::publish_clog_meter(const ClogMeterSubjects& out, int source, int danger_threshold) {
    assert_main_thread();
    publish(out, configured_reading(clog_inputs_, source, danger_threshold));
}

void AmsState::resync_clog_meter() {
    auto* backend = get_backend();
    sync_clog_meter_from_info(backend ? backend->get_system_info() : AmsSystemInfo{});
}

void AmsState::install_print_lifecycle_observer() {
    print_lifecycle_observer_.reset();
    auto& print = get_printer_state().print_state();
    print_lifecycle_observer_ = helix::ui::observe<int>(
        print.get_print_lifecycle_subject(), this,
        [](AmsState* self, int /*lifecycle*/) { self->resync_clog_meter(); },
        print.get_static_subjects_lifetime());
}

void AmsState::install_motion_sensor_observer() {
    assert_main_thread();
    motion_sensor_observer_.reset();
    auto& sensors = FilamentSensorManager::instance();
    motion_sensor_observer_ = helix::ui::observe<int>(
        sensors.get_motion_signature_subject(), this,
        [](AmsState* self, int /*signature*/) { self->resync_clog_meter(); },
        sensors.subjects_lifetime());
}

} // namespace helix
