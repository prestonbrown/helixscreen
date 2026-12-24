// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "ui_widget_ref.h"

#include "camera_view.h"
#include "core/observer_guard.h"
#include "view_gestures.h"

#include <functional>
#include <string>

namespace helix {

/**
 * @brief The fullscreen camera view.
 *
 * Every entry point opens this one: a Camera tile, the Print Status screen,
 * Settings -> Devices -> Camera. Its stream is a CameraView of its own, so it
 * shares the stream of other views of the same camera and switching it never
 * disturbs them. One is open at a time.
 */
class CameraFullscreen {
  public:
    /// Told the webcam name the user switched to.
    using PickFn = std::function<void(const std::string& camera)>;

    /// Show camera @p source (a webcam name; "" = the automatic pick) over the
    /// active screen. @p on_pick runs for every switch made while it is open.
    /// @return false when no camera resolves or one is already open.
    static bool open(const std::string& source, PickFn on_pick = {});

    /// Stop the stream, delete the overlay and free the open viewer; no-op when
    /// none is open. A printer teardown calls it before the panels go: the
    /// overlay is on the screen, outside the app layout that teardown deletes,
    /// and @p on_pick may point into a panel.
    static void close();

    /// Register the XML callbacks of the camera_fullscreen component.
    static void register_callbacks();

    CameraFullscreen(const CameraFullscreen&) = delete;
    CameraFullscreen& operator=(const CameraFullscreen&) = delete;

  private:
    CameraFullscreen() = default;
    ~CameraFullscreen() = default;

    /// Show the camera source_ resolves to, spinner up until its first frame.
    void start();
    /// Name the shown camera, and offer the switch when there is another.
    void update_switch();
    /// The webcam list changed: follow it, and go back to source_ when it returns.
    void on_cameras_changed();
    void show_camera(const std::string& name);

    // Pinch to zoom, drag to pan while zoomed. Only the picture moves.
    /// Zoom the picture by @p factor about the screen point @p anchor, after
    /// moving it by @p dx, @p dy.
    void zoom_picture(float factor, float dx, float dy, lv_point_t anchor);
    /// Size and place the image for zoom_ and pan_, holding the picture's edges
    /// at or beyond the screen's.
    void place_picture();
    void reset_zoom();
    static void on_pressed(lv_event_t* e);
    static void on_pressing(lv_event_t* e);
#if LV_USE_GESTURE_RECOGNITION
    static void on_gesture(lv_event_t* e);
#endif

    /// A screen teardown frees the overlay without running the
    /// NavigationManager close callback (#1430).
    static void on_overlay_deleted(lv_event_t* e);
    static void on_close_clicked(lv_event_t* e);
    static void on_switch_clicked(lv_event_t* e);

    helix::ui::WidgetRef overlay_;
    helix::ui::WidgetRef image_;
    std::string source_;
    PickFn on_pick_;
    CameraView view_;
    float zoom_ = 1.0f; ///< 1 to 4
    float pan_x_ = 0.0f;
    float pan_y_ = 0.0f;
    int frame_w_ = 0; ///< The shown frame's size
    int frame_h_ = 0;
    ui::TwoFingerState two_finger_;
    bool two_finger_occurred_ = false; ///< Holds off the drag until every finger lifts
    ObserverGuard webcam_list_observer_;

    static CameraFullscreen* s_open_;

    friend class CameraWidgetTestAccess;
};

/// CameraFullscreen::open() on the automatic pick, for callers that only
/// forward-declare it. No-op without a webcam.
bool open_standalone_camera_fullscreen(lv_obj_t* parent_screen);

} // namespace helix

#endif // HELIX_HAS_CAMERA
