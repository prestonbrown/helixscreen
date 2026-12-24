// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "ui_widget_ref.h"

#include "camera_view.h"
#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "moonraker_types.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: base_config_ held by value

namespace helix {

/**
 * @brief The Camera tile's settings panel: the tile's source, and the shown
 *        camera's rotation and flips, beside the live picture they apply to.
 *
 * GridEditMode opens it from the gear on a camera tile
 * (PanelWidget::edit_settings_overlay()). Each change is saved as it is made, so
 * every way out keeps it. The source is saved in the tile's config, whose other
 * keys pass through a save untouched; rotation and flips are saved to the camera
 * (camera_view_settings.h).
 *
 * The picture is a CameraView like the tile's. It joins the tile's stream before
 * the tile leaves it and holds it until the tile is back, so opening the panel
 * never makes a second connection to a camera, and it asks for no more frames
 * than the tile does. Covered by another screen or asleep, it lets the camera go.
 */
class CameraSettingsOverlay : public OverlayBase {
  public:
    CameraSettingsOverlay() = default;
    /// The picture lets go of its frame before the view frees it.
    ~CameraSettingsOverlay() override;
    HELIX_KIND_TAG(CameraSettingsOverlay)

    const char* get_name() const override {
        return "Camera Settings";
    }
    const char* xml_component() const override {
        return "camera_settings_overlay";
    }

    /// Edit tile @p widget_id of @p panel_id at the next show().
    void edit(const std::string& panel_id, const std::string& widget_id);

    void init_subjects() override;
    void register_callbacks() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    void on_activate() override;
    void repopulate() override;
    /// A rebuild only restarts the picture.
    bool rebuild_safe() const override {
        return true;
    }

  protected:
    void before_show() override;
    void on_dismissed() override;
    void on_deactivating(DeactivateReason reason) override;

  private:
    /// Take the tile's saved config.
    void load_config(const nlohmann::json& config);
    /// Show the rotation and flips of the camera the source resolves to.
    void load_view();
    /// Save the source to the tile and show it.
    void save_source();
    /// Save the rotation and flips to the shown camera and turn its views.
    void save_view();
    /// List Automatic and the printer's named webcams.
    void publish_sources(const std::vector<WebcamInfo>& cams);
    /// Pick row @p index (0 = Automatic, i = source_names_[i - 1]).
    void select_source(int index);
    /// Light the source's row, and say why it shows snapshots when it does.
    void sync_source();
    /// Show the chosen camera, leaving a stream of another one first.
    void start_picture();
    void stop_picture();
    /// Give the picture's frame the picture's own shape, as large as its part holds
    /// above the note. Only the frame and the note move: no control shares their part.
    void fit_picture();

    std::string panel_id_;
    std::string widget_id_;
    nlohmann::json base_config_;
    int rotation_ = 0; ///< 0, 90, 180, 270
    bool flip_h_ = false;
    bool flip_v_ = false;
    std::string source_;                    ///< Webcam name; "" = Automatic
    std::optional<WebcamInfo> shown_;       ///< The camera source_ resolves to
    std::vector<std::string> source_names_; ///< Row index - 1 -> webcam name
    std::vector<WebcamInfo> cams_;          ///< The list the rows were built from

    CameraView view_;
    helix::ui::WidgetRef image_;
    /// The last frame's size; a camera's usual shape until one comes.
    int32_t picture_w_ = 16;
    int32_t picture_h_ = 9;
    ObserverGuard webcam_list_observer_;

    SubjectManager subjects_;
    helix::Subject source_count_{};    ///< Rows listed; under 2 there is nothing to choose
    helix::Subject source_list_min_{}; ///< Least and most height of the rows together
    helix::Subject source_list_max_{};
    helix::Subject rotation_subject_{};
    helix::Subject flip_h_subject_{};
    helix::Subject flip_v_subject_{};
    helix::Subject view_for_shown_{}; ///< 1 while the shown camera has a name to say
    helix::Subject view_for_text_{};
    std::array<char, 128> view_for_buf_{};
    helix::Subject why_shown_{}; ///< 1 while the chosen camera shows snapshots
    helix::Subject why_text_{};
    std::array<char, 256> why_buf_{};
    helix::Subject picture_shown_{}; ///< 1 once a frame of the chosen camera is up
    helix::Subject picture_status_{};
    std::array<char, 64> picture_status_buf_{};

    friend class CameraSettingsOverlayTestAccess;
};

inline CameraSettingsOverlay& get_camera_settings_overlay() {
    return lazy_global<CameraSettingsOverlay>("CameraSettingsOverlay");
}

} // namespace helix

#endif // HELIX_HAS_CAMERA
