// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "ui_widget_ref.h"

#include "camera_view.h"
#include "core/observer_guard.h"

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

    /// Stop the stream, delete the overlay and free the open viewer.
    static void close();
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
    ObserverGuard webcam_list_observer_;

    static CameraFullscreen* s_open_;

    friend class CameraWidgetTestAccess;
};

/// CameraFullscreen::open() on the automatic pick, for callers that only
/// forward-declare it. No-op without a webcam.
bool open_standalone_camera_fullscreen(lv_obj_t* parent_screen);

} // namespace helix

#endif // HELIX_HAS_CAMERA
