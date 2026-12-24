// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_types.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <array>
#include <optional>
#include <string>

#include "hv/json.hpp" // JSON_HPP_OK: base_config_ held by value

namespace helix {
class AmsBackend;

/**
 * @brief The Clog Detection tile's settings panel
 *
 * - Source (Auto/Encoder/Flowguard/AFC), saved with the tile
 * - Detection mode (Auto/Manual) and detection length (manual mode), written to the
 *   printer with whatever command the active backend names
 *   (IClogDetectionConfig::clog_detection_mode_gcode)
 * - Danger zone: a percentage that replaces the computed one
 *
 * GridEditMode opens it from the gear (PanelWidget::edit_settings_overlay()). Every
 * change applies as it is made: a source or a danger zone is saved with the tile, a mode
 * or length goes to the printer once, on the tap or when the slider is let go. The tile
 * is offered whenever clog_meter_mode > 0, which includes AFC buffer fault detection, so
 * a backend that names no detection-mode command gets no mode and length controls.
 */
class ClogDetectionOverlay : public OverlayBase {
  public:
    ClogDetectionOverlay() = default;
    HELIX_KIND_TAG(ClogDetectionOverlay)

    const char* get_name() const override {
        return "Clog Detection Config";
    }
    const char* xml_component() const override {
        return "clog_detection_overlay";
    }

    /// Edit tile @p widget_id of @p panel_id at the next show().
    void edit(const std::string& panel_id, const std::string& widget_id);

    void init_subjects() override;
    void register_callbacks() override;
    bool rebuild_safe() const override {
        return true;
    }

    /**
     * @brief Build the detection-mode gcode for a backend, if it has one.
     *
     * The backend answers (IClogDetectionConfig::clog_detection_mode_gcode); one
     * without that capability gets nullopt so the caller sends nothing.
     *
     * @param backend    Active AMS backend, or nullptr
     * @param mode       0=off, 1=manual, 2=auto
     * @param det_length Detection length in mm (only used in manual mode)
     * @return The gcode to send, or nullopt when the backend has no equivalent
     */
    [[nodiscard]] static std::optional<std::string>
    build_detection_mode_gcode(const AmsBackend* backend, int mode, float det_length);

    /**
     * @brief What a change sends: nothing unless the mode changed or, in manual
     *        mode, the length moved; the length only when it moved.
     */
    [[nodiscard]] static std::optional<std::string>
    detection_save_gcode(const AmsBackend* backend, int mode, int original_mode, float det_length,
                         float original_det_length);

  protected:
    void before_show() override;

  private:
    /// Save the tile's source and danger zone.
    void save_config();
    void select_source(int source);
    void select_mode(int mode);
    /// The length slider moved: show it. commit_det_length() sends it on release.
    void preview_det_length(int mm);
    void commit_det_length();
    void preview_threshold(int percent);
    void commit_threshold();
    /// Send the mode and length when they differ from what the printer has.
    void send_detection_mode();
    void sync_threshold_text();
    void sync_det_length_text();

    std::string panel_id_;
    std::string widget_id_;
    nlohmann::json base_config_;
    int source_ = 0;             ///< 0=auto, 1=encoder, 2=flowguard, 3=afc
    int detection_mode_ = 2;     ///< 0=off, 1=manual, 2=auto
    int danger_threshold_ = 0;   ///< 0=use computed default
    float detection_length_ = 0; ///< mm
    /// What was last asked of the printer (the comparison for the next send), and what it
    /// last accepted (where a failed send puts the panel back). Each send has a number;
    /// before_show() raises it so an answer from an earlier open changes nothing.
    int requested_detection_mode_ = 2;
    float requested_detection_length_ = 0;
    int confirmed_detection_mode_ = 2;
    float confirmed_detection_length_ = 0;
    uint32_t send_seq_ = 0;
    uint32_t confirmed_seq_ = 0;

    SubjectManager subjects_;
    helix::Subject source_subject_{};          ///< int: the source picked
    helix::Subject mode_subject_{};            ///< int: detection mode (1=manual, 2=auto)
    helix::Subject length_disabled_subject_{}; ///< int: 1 while the length has no say (auto)
    helix::Subject threshold_text_subject_{};  ///< string: "Default" or "75%"
    // "Default" renders translated; ru "По умолчанию" is 23 bytes.
    std::array<char, 24> threshold_text_buf_{};
    helix::Subject det_length_text_subject_{}; ///< string: "10mm"
    std::array<char, 16> det_length_text_buf_{};
    helix::Subject mode_supported_subject_{}; ///< int: 1=backend takes detection-mode gcode
    /// 1 when the backend reports that source: its button shows
    helix::Subject src_encoder_available_{};
    helix::Subject src_flowguard_available_{};
    helix::Subject src_afc_available_{};
};

inline ClogDetectionOverlay& get_clog_detection_overlay() {
    return lazy_global<ClogDetectionOverlay>("ClogDetectionOverlay");
}

} // namespace helix
