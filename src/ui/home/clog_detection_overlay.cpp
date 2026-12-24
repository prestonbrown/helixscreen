// SPDX-License-Identifier: GPL-3.0-or-later

#include "clog_detection_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_utils.h"

#include "ams_clog_detection.h"
#include "ams_state.h"
#include "app_globals.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "moonraker_error.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace helix {

namespace {

constexpr int kMinDetectionLengthMm = 2;
constexpr int kMaxDetectionLengthMm = 30;
constexpr int kMaxThresholdPercent = 90;

lv_obj_t* slider_of(lv_obj_t* root, const char* row_name) {
    lv_obj_t* row = root ? lv_obj_find_by_name(root, row_name) : nullptr;
    return row ? lv_obj_find_by_name(row, "slider") : nullptr;
}

} // namespace

void ClogDetectionOverlay::edit(const std::string& panel_id, const std::string& widget_id) {
    panel_id_ = panel_id;
    widget_id_ = widget_id;
}

void ClogDetectionOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(source_subject_, 0, "clog_cfg_source", subjects_);
    UI_MANAGED_SUBJECT_INT(mode_subject_, 2, "clog_cfg_mode", subjects_);
    UI_MANAGED_SUBJECT_INT(length_disabled_subject_, 1, "clog_cfg_length_disabled", subjects_);
    UI_MANAGED_SUBJECT_STRING_N(threshold_text_subject_, threshold_text_buf_.data(),
                                threshold_text_buf_.size(), lv_tr("Default"),
                                "clog_cfg_threshold_text", subjects_);
    UI_MANAGED_SUBJECT_STRING_N(det_length_text_subject_, det_length_text_buf_.data(),
                                det_length_text_buf_.size(), "---", "clog_cfg_det_length_text",
                                subjects_);
    // Default 0 (hidden): before_show() raises it only once the active backend is known to
    // take the detection-mode gcode. Failing closed keeps the controls out of the way when
    // there is no backend at all.
    UI_MANAGED_SUBJECT_INT(mode_supported_subject_, 0, "clog_cfg_mode_supported", subjects_);
    UI_MANAGED_SUBJECT_INT(src_encoder_available_, 0, "clog_src_encoder_available", subjects_);
    UI_MANAGED_SUBJECT_INT(src_flowguard_available_, 0, "clog_src_flowguard_available", subjects_);
    UI_MANAGED_SUBJECT_INT(src_afc_available_, 0, "clog_src_afc_available", subjects_);
}

void ClogDetectionOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_clog_source",
         [](lv_event_t* e) {
             auto* self = from_event<ClogDetectionOverlay>(e);
             const auto source = helix::ui::event_user_int(e);
             if (self && source) {
                 self->select_source(*source);
             }
         }},
        {"on_clog_mode",
         [](lv_event_t* e) {
             auto* self = from_event<ClogDetectionOverlay>(e);
             const auto mode = helix::ui::event_user_int(e);
             if (self && mode) {
                 self->select_mode(*mode);
             }
         }},
        {"on_clog_det_length_changed",
         [](lv_event_t* e) {
             if (auto* self = from_event<ClogDetectionOverlay>(e)) {
                 self->preview_det_length(
                     lv_slider_get_value(static_cast<lv_obj_t*>(lv_event_get_target(e))));
             }
         }},
        {"on_clog_det_length_released",
         [](lv_event_t* e) {
             if (auto* self = from_event<ClogDetectionOverlay>(e)) {
                 self->commit_det_length();
             }
         }},
        {"on_clog_threshold_changed",
         [](lv_event_t* e) {
             if (auto* self = from_event<ClogDetectionOverlay>(e)) {
                 self->preview_threshold(
                     lv_slider_get_value(static_cast<lv_obj_t*>(lv_event_get_target(e))));
             }
         }},
        {"on_clog_threshold_released",
         [](lv_event_t* e) {
             if (auto* self = from_event<ClogDetectionOverlay>(e)) {
                 self->commit_threshold();
             }
         }},
    });
}

void ClogDetectionOverlay::before_show() {
    base_config_ =
        PanelWidgetManager::instance().get_widget_config(panel_id_).get_widget_config(widget_id_);
    if (!base_config_.is_object()) {
        base_config_ = nlohmann::json::object();
    }
    source_ = json_util::read_integer_field(base_config_, "source").value_or(0);
    danger_threshold_ = json_util::read_integer_field(base_config_, "danger_threshold").value_or(0);
    danger_threshold_ = std::clamp(danger_threshold_, 0, kMaxThresholdPercent);

    bool has_encoder = false;
    bool has_flowguard = false;
    bool has_afc = false;
    auto* backend = AmsState::instance().get_backend();
    if (backend) {
        auto info = backend->get_system_info();
        detection_mode_ = info.encoder_info.detection_mode;
        // The length a manual-mode write sets, where the backend reports it;
        // the live encoder length is a different number on some firmware.
        const auto* clog = backend->as<IClogDetectionConfig>();
        const std::optional<float> setting =
            clog ? clog->clog_detection_length_setting() : std::nullopt;
        detection_length_ = setting.value_or(info.encoder_info.detection_length);

        has_encoder = info.encoder_info.enabled;
        has_flowguard = info.flowguard_info.enabled;
        for (const auto& unit : info.units) {
            if (unit.buffer_health && unit.buffer_health->fault_detection_enabled) {
                has_afc = true;
                break;
            }
        }
    }
    confirmed_seq_ = ++send_seq_;
    requested_detection_mode_ = confirmed_detection_mode_ = detection_mode_;

    if (detection_length_ < static_cast<float>(kMinDetectionLengthMm)) {
        detection_length_ = 10.0f;
    }
    detection_length_ = std::min(detection_length_, static_cast<float>(kMaxDetectionLengthMm));
    requested_detection_length_ = confirmed_detection_length_ = detection_length_;

    // A source the backend lacks hides its button, and a saved one it lacks reads as Auto.
    lv_subject_set_int(&src_encoder_available_, has_encoder ? 1 : 0);
    lv_subject_set_int(&src_flowguard_available_, has_flowguard ? 1 : 0);
    lv_subject_set_int(&src_afc_available_, has_afc ? 1 : 0);
    if ((source_ == 1 && !has_encoder) || (source_ == 2 && !has_flowguard) ||
        (source_ == 3 && !has_afc)) {
        source_ = 0;
    }
    lv_subject_set_int(&source_subject_, source_);

    if (auto* slider = slider_of(overlay_root_, "clog_threshold_row")) {
        lv_slider_set_value(slider, danger_threshold_, LV_ANIM_OFF);
    }
    if (auto* slider = slider_of(overlay_root_, "clog_det_length_row")) {
        lv_slider_set_value(slider, static_cast<int>(detection_length_ + 0.5f), LV_ANIM_OFF);
    }

    lv_subject_set_int(&mode_subject_, detection_mode_);
    lv_subject_set_int(&length_disabled_subject_, detection_mode_ == 1 ? 0 : 1);
    // Hide mode and length on backends with no such setting rather than send gcode they
    // cannot run.
    const bool mode_supported = build_detection_mode_gcode(backend, 2, 0.0f).has_value();
    lv_subject_set_int(&mode_supported_subject_, mode_supported ? 1 : 0);
    sync_threshold_text();
    sync_det_length_text();

    spdlog::debug("[ClogConfig] Opened: source={}, mode={}, threshold={}, det_length={:.1f}mm",
                  source_, detection_mode_, danger_threshold_, detection_length_);
}

void ClogDetectionOverlay::save_config() {
    nlohmann::json config = base_config_;
    config["source"] = source_;
    config["danger_threshold"] = danger_threshold_;
    PanelWidgetManager::instance().save_widget_config(panel_id_, widget_id_, config);
    base_config_ = std::move(config);
    spdlog::info("[ClogConfig] Saved: source={}, threshold={}", source_, danger_threshold_);
}

void ClogDetectionOverlay::select_source(int source) {
    source_ = source;
    lv_subject_set_int(&source_subject_, source_);
    save_config();
}

void ClogDetectionOverlay::select_mode(int mode) {
    detection_mode_ = mode;
    lv_subject_set_int(&mode_subject_, mode);
    lv_subject_set_int(&length_disabled_subject_, mode == 1 ? 0 : 1);
    send_detection_mode();
}

void ClogDetectionOverlay::preview_det_length(int mm) {
    detection_length_ =
        static_cast<float>(std::clamp(mm, kMinDetectionLengthMm, kMaxDetectionLengthMm));
    sync_det_length_text();
}

void ClogDetectionOverlay::commit_det_length() {
    send_detection_mode();
}

void ClogDetectionOverlay::preview_threshold(int percent) {
    danger_threshold_ = std::clamp(percent, 0, kMaxThresholdPercent);
    sync_threshold_text();
}

void ClogDetectionOverlay::commit_threshold() {
    save_config();
}

void ClogDetectionOverlay::send_detection_mode() {
    auto* backend = AmsState::instance().get_backend();
    const auto cmd = detection_save_gcode(backend, detection_mode_, requested_detection_mode_,
                                          detection_length_, requested_detection_length_);
    if (!cmd) {
        return;
    }
    auto* api = get_moonraker_api();
    if (!api) {
        spdlog::warn("[ClogConfig] No API available to send detection mode gcode");
        return;
    }
    const int mode = detection_mode_;
    const float length = detection_length_;
    // The comparison runs against what was last asked for, so a second tap before the first
    // answer still sends. The panel goes back to what the printer confirmed only when the
    // failing send is the newest one.
    if (mode == 1 && std::abs(length - requested_detection_length_) >= 0.5f) {
        requested_detection_length_ = length;
    }
    requested_detection_mode_ = mode;
    const uint32_t seq = ++send_seq_;
    const float sent_length = requested_detection_length_;
    api->execute_gcode(
        *cmd,
        [this, tok = object_lifetime_.token(), mode, sent_length, seq]() {
            spdlog::info("[ClogConfig] Detection mode set to {}", mode);
            tok.defer("ClogDetectionOverlay::confirmed", [this, mode, sent_length, seq]() {
                if (seq < confirmed_seq_) {
                    return;
                }
                confirmed_seq_ = seq;
                confirmed_detection_mode_ = mode;
                confirmed_detection_length_ = sent_length;
            });
        },
        // The report itself stays with GcodeErrorRouter's `!!` broadcast
        // (include/rpc_error_policy.h); this puts the controls back.
        [this, tok = object_lifetime_.token(), seq](const MoonrakerError& err) {
            spdlog::error("[ClogConfig] Detection mode gcode failed: {}", err.message);
            tok.defer("ClogDetectionOverlay::revert", [this, seq]() {
                if (seq != send_seq_) {
                    return;
                }
                requested_detection_mode_ = detection_mode_ = confirmed_detection_mode_;
                requested_detection_length_ = detection_length_ = confirmed_detection_length_;
                lv_subject_set_int(&mode_subject_, detection_mode_);
                lv_subject_set_int(&length_disabled_subject_, detection_mode_ == 1 ? 0 : 1);
                sync_det_length_text();
                if (auto* slider = slider_of(overlay_root_, "clog_det_length_row")) {
                    lv_slider_set_value(slider, static_cast<int>(detection_length_ + 0.5f),
                                        LV_ANIM_OFF);
                }
            });
        },
        /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false);
}

void ClogDetectionOverlay::sync_threshold_text() {
    if (danger_threshold_ == 0) {
        std::snprintf(threshold_text_buf_.data(), threshold_text_buf_.size(), "%s",
                      lv_tr("Default"));
    } else {
        std::snprintf(threshold_text_buf_.data(), threshold_text_buf_.size(), "%d%%",
                      danger_threshold_);
    }
    lv_subject_set_string(&threshold_text_subject_, threshold_text_buf_.data());
}

void ClogDetectionOverlay::sync_det_length_text() {
    std::snprintf(det_length_text_buf_.data(), det_length_text_buf_.size(), "%.0fmm",
                  detection_length_);
    lv_subject_set_string(&det_length_text_subject_, det_length_text_buf_.data());
}

std::optional<std::string>
ClogDetectionOverlay::build_detection_mode_gcode(const AmsBackend* backend, int mode,
                                                 float det_length) {
    // The clog tile is offered whenever clog_meter_mode > 0, which includes AFC buffer
    // fault detection, so backends with no detection mode reach this panel too; they have
    // no IClogDetectionConfig and send nothing.
    const auto* clog = backend ? backend->as<IClogDetectionConfig>() : nullptr;
    return clog ? clog->clog_detection_mode_gcode(mode, det_length) : std::nullopt;
}

std::optional<std::string> ClogDetectionOverlay::detection_save_gcode(const AmsBackend* backend,
                                                                      int mode, int original_mode,
                                                                      float det_length,
                                                                      float original_det_length) {
    // The length goes out only when the user moved it: never write back a length that
    // was not read from the setting it overwrites.
    const bool length_changed = std::abs(det_length - original_det_length) >= 0.5f;
    if (mode == original_mode && !(mode == 1 && length_changed)) {
        return std::nullopt;
    }
    return build_detection_mode_gcode(backend, mode,
                                      mode == 1 && length_changed ? det_length : 0.0f);
}

} // namespace helix
