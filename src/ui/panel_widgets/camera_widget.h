// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#include "hv/json.hpp" // JSON_HPP_OK: config_ held by value

#if HELIX_HAS_CAMERA

#include "async_lifetime_guard.h"
#include "camera_view.h"
#include "core/observer_factory.h"
#include "moonraker_types.h"
#include "src/ui/panel_widgets/tiled_panel_widget.h"

#include <memory>

namespace helix {

/// The live camera tile. Below one whole cell on either axis it is the icon
/// form: a camera glyph sized like any icon tile, which opens the fullscreen
/// view on tap and runs no stream of its own.
class CameraWidget : public TiledPanelWidget {
  public:
    explicit CameraWidget(const std::string& instance_id);
    ~CameraWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void set_config(const nlohmann::json& config) override;
    bool has_edit_configure() const override {
        return true;
    }
    OverlayBase* edit_settings_overlay() override;

    void on_activate() override;
    void on_deactivate() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    /// A whole cell or more always fits: the live view covers any box. Below
    /// that the glyph must fit, as on any icon tile.
    bool fits_at(int width_px, int height_px) const override;
    /// Whether the tile holds a camera stream (connecting, live or given up).
    bool streaming() const {
        return view_.has_stream();
    }

    void open_fullscreen();

    /// Event callback for camera click (static to access protected record_interaction)
    static void on_camera_clicked(lv_event_t* e);

  private:
    void start_stream();
    /// The overlay shows while the camera is down, the picture otherwise.
    void show_feed_state();
    void stop_stream();
    std::string configured_source() const; // `source` key of config_ (webcam name), or ""
    /// Restart the stream when the feed configured_source() resolves to is no
    /// longer the one running — after a config save, or when the webcam list
    /// changes under a running stream (the named camera gone, or back).
    void resync_source();
    void update_stream_fps(); // Re-evaluate and set max_fps based on current state
    void set_status_text(const char* text);
    /// Show the translation of @p key, a string literal, and keep it translated.
    void set_status_key(const char* key);
    /// Null the tile-tree pointers (root, screen, image) without touching
    /// the stream or the observers. Shared by
    /// detach() and the raw-delete hook.
    void forget_tile_widgets();

    /// Drop the cached tile pointers when the tile tree dies without a
    /// detach() - a raw lv_obj_delete() of the home page container.
    void on_hooked_root_deleted() override;

    lv_obj_t* widget_obj_ = nullptr;
    lv_obj_t* parent_screen_ = nullptr;
    lv_obj_t* camera_image_ = nullptr;

    CameraView view_;
    bool active_ = false;    // true when on_activate() has been called
    bool compact_ = false;   // narrower than w_normal(), or the icon form: no live stream
    bool icon_form_ = false; // under one whole cell on either axis: glyph button only
    /// 1 while the tile shows the icon form, bound as `${inst}_icon_form`.
    lv_subject_t* icon_form_subject_ = nullptr;
    /// 1 while the tile shows its icon-and-status overlay, `${inst}_overlay_shown`.
    lv_subject_t* overlay_shown_subject_ = nullptr;
    /// 1 while the tile is too narrow to stream, `${inst}_compact`.
    lv_subject_t* compact_subject_ = nullptr;
    /// The tile's status line, `${inst}_status_text`.
    lv_subject_t* status_subject_ = nullptr;
    /// The translation key the status text was produced from, so a language
    /// switch can render it again; nullptr while it shows text that is not a key.
    const char* status_key_ = nullptr;

    // Observer for webcam availability — starts stream when URLs arrive
    ObserverGuard webcam_observer_;
    // Observer for the webcam list — re-resolves a named source when it changes
    ObserverGuard webcam_list_observer_;
    // Observer for home edit mode — throttles camera fps during editing
    ObserverGuard edit_mode_observer_;
    ObserverGuard language_observer_;

    lv_timer_t* fps_recheck_timer_ = nullptr; // Periodic re-eval when paused
    bool asleep_ = false;                     // Display off: no fps rule may resume fetching

    // The tile's persisted config
    nlohmann::json config_;

    // Test-observable call counts for the stream lifecycle. start_stream()/
    // stop_stream() sit behind their own guard (active_)
    // strictly narrower than the on_size_changed() edge-trigger conditions
    // that invoke them, and with no camera configured the view never holds a stream
    // after either call — so "has a stream" cannot distinguish
    // "the call happened and no-op'd" from "the call never happened". A raw
    // count of invocations can, without needing a real camera. See
    // tests/test_helpers/camera_widget_test_access.h.
    int start_stream_calls_ = 0;
    int stop_stream_calls_ = 0;

    friend class CameraWidgetTestAccess;
};

} // namespace helix

#endif // HELIX_HAS_CAMERA
