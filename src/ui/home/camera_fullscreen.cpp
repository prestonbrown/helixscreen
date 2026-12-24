// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera_fullscreen.h"

#if HELIX_HAS_CAMERA

#include "ui_camera_switch_menu.h"
#include "ui_nav.h"
#include "ui_panel_common.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "ui/ui_cleanup_helpers.h"
#include "ui/ui_widget_helpers.h"
#include "webcam_selection.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace helix {

namespace {

// Static: one fullscreen view is open at a time.
// 1 until the open view draws a frame of the camera it shows.
helix::Subject s_connecting;
// What the view is showing: "Live" or the snapshot pace.
helix::Subject s_feed_label;
char s_feed_label_buf[64];
helix::Subject s_camera_name;
char s_camera_name_buf[64];
// 1 while there is another camera to switch to.
helix::Subject s_switch_shown;
helix::WidgetSubjects s_subjects{"CameraFullscreenSubjects"};
constexpr float kMaxZoom = 4.0f;
// The largest picture a zoom asks the stream to decode: full HD.
constexpr float kMaxDecodePixels = 1920.0f * 1080.0f;

void init_subjects() {
    s_subjects.ensure_init([] {
        s_connecting.init_int(1);
        s_subjects.publish("camera_fullscreen_connecting", &s_connecting);
        s_feed_label.init_string(s_feed_label_buf, nullptr, sizeof(s_feed_label_buf), "");
        s_subjects.publish("camera_fullscreen_feed_label", &s_feed_label);
        s_camera_name.init_string(s_camera_name_buf, nullptr, sizeof(s_camera_name_buf), "");
        s_subjects.publish("camera_fullscreen_name", &s_camera_name);
        s_switch_shown.init_int(0);
        s_subjects.publish("camera_fullscreen_switch_shown", &s_switch_shown);
    });
}

// Shows what @p view's stream is doing, once per change.
void show_feed_label(const CameraView& view) {
    if (!s_subjects.initialized()) {
        return;
    }
    const std::string label = view.feed_label();
    if (label != s_feed_label_buf) {
        lv_subject_set_string(s_feed_label.get(), label.c_str());
    }
}

void set_int(helix::Subject& subject, int value) {
    if (s_subjects.initialized()) {
        lv_subject_set_int(subject.get(), value);
    }
}

} // namespace

CameraFullscreen* CameraFullscreen::s_open_ = nullptr;

void CameraFullscreen::register_callbacks() {
    lv_xml_register_event_cb(nullptr, "on_camera_fullscreen_close", on_close_clicked);
    lv_xml_register_event_cb(nullptr, "on_camera_fullscreen_switch", on_switch_clicked);
}

void CameraFullscreen::on_close_clicked(lv_event_t* /*e*/) {
    helix::nav::go_back();
}

void CameraFullscreen::on_switch_clicked(lv_event_t* e) {
    if (!s_open_) {
        return;
    }
    helix::ui::switch_camera(s_open_->view_.feed().name,
                             static_cast<lv_obj_t*>(lv_event_get_current_target(e)),
                             [](const std::string& name) {
                                 if (s_open_) {
                                     s_open_->show_camera(name);
                                 }
                             });
}

void CameraFullscreen::show_camera(const std::string& name) {
    source_ = name;
    view_.stop({image_});
    start();
    if (on_pick_) {
        on_pick_(name);
    }
}

void CameraFullscreen::zoom_picture(float factor, float dx, float dy, lv_point_t anchor) {
    if (!image_ || !overlay_) {
        return;
    }
    const float before = zoom_;
    zoom_ = std::clamp(zoom_ * factor, 1.0f, kMaxZoom);
    // The point under the fingers stays under them.
    lv_area_t screen;
    lv_obj_get_coords(overlay_, &screen);
    const float ax = static_cast<float>(anchor.x - (screen.x1 + screen.x2) / 2);
    const float ay = static_cast<float>(anchor.y - (screen.y1 + screen.y2) / 2);
    const float ratio = zoom_ / before;
    pan_x_ = ax - (ax - (pan_x_ + dx)) * ratio;
    pan_y_ = ay - (ay - (pan_y_ + dy)) * ratio;
    place_picture();
}

void CameraFullscreen::place_picture() {
    if (!image_ || !overlay_) {
        return;
    }
    if (zoom_ <= 1.0f || frame_w_ <= 0 || frame_h_ <= 0) {
        pan_x_ = pan_y_ = 0.0f;
        view_.set_target_size(lv_obj_get_width(overlay_), lv_obj_get_height(overlay_));
        lv_obj_set_size(image_, lv_pct(100), lv_pct(100));
        lv_obj_set_pos(image_, 0, 0);
        return;
    }
    const float w = static_cast<float>(lv_obj_get_width(overlay_));
    const float h = static_cast<float>(lv_obj_get_height(overlay_));
    // The picture's own size once contained, then zoomed.
    const float fit = std::min(w / frame_w_, h / frame_h_) * zoom_;
    const float max_x = std::max(0.0f, (frame_w_ * fit - w) / 2.0f);
    const float max_y = std::max(0.0f, (frame_h_ * fit - h) / 2.0f);
    pan_x_ = std::clamp(pan_x_, -max_x, max_x);
    pan_y_ = std::clamp(pan_y_, -max_y, max_y);
    // Decode for the zoomed picture, in whole steps so a pinch resizes rarely.
    const float contained = std::min(w / frame_w_, h / frame_h_);
    const float largest = std::sqrt(std::max(kMaxDecodePixels, w * h) /
                                    (static_cast<float>(frame_w_) * static_cast<float>(frame_h_)));
    const float decode = std::min(contained * std::ceil(zoom_), largest);
    view_.set_target_size(static_cast<int>(frame_w_ * decode), static_cast<int>(frame_h_ * decode));
    lv_obj_set_size(image_, static_cast<int32_t>(w * zoom_), static_cast<int32_t>(h * zoom_));
    lv_obj_set_pos(image_, static_cast<int32_t>((w - w * zoom_) / 2.0f + pan_x_),
                   static_cast<int32_t>((h - h * zoom_) / 2.0f + pan_y_));
}

void CameraFullscreen::reset_zoom() {
    zoom_ = 1.0f;
    place_picture();
}

void CameraFullscreen::on_pressed(lv_event_t* /*e*/) {
    if (s_open_) {
        s_open_->two_finger_ = {};
        s_open_->two_finger_occurred_ = false;
    }
}

void CameraFullscreen::on_pressing(lv_event_t* /*e*/) {
    lv_indev_t* indev = lv_indev_active();
    if (!s_open_ || s_open_->two_finger_occurred_ || s_open_->zoom_ <= 1.0f || !indev) {
        return;
    }
    lv_point_t moved;
    lv_indev_get_vect(indev, &moved);
    s_open_->pan_x_ += static_cast<float>(moved.x);
    s_open_->pan_y_ += static_cast<float>(moved.y);
    s_open_->place_picture();
}

#if LV_USE_GESTURE_RECOGNITION
void CameraFullscreen::on_gesture(lv_event_t* e) {
    if (!s_open_) {
        return;
    }
    const auto sample = helix::ui::read_two_finger_sample(e);
    if (!sample) {
        return;
    }
    const auto step = helix::ui::two_finger_step(*sample, s_open_->two_finger_);
    if (step.active) {
        s_open_->two_finger_occurred_ = true;
        s_open_->zoom_picture(step.zoom, step.pan_dx, step.pan_dy, {step.anchor_x, step.anchor_y});
    }
}
#endif

void CameraFullscreen::start() {
    reset_zoom();
    set_int(s_connecting, 1);
    view_.start(
        source_, {image_},
        [this](lv_draw_buf_t* frame) {
            if (!image_) {
                return;
            }
            lv_image_set_src(image_, frame);
            frame_w_ = static_cast<int>(frame->header.w);
            frame_h_ = static_cast<int>(frame->header.h);
            show_feed_label(view_);
            // A repeat of the last picture is no sign of life.
            set_int(s_connecting, view_.is_feed_down() ? 1 : 0);
        },
        [this](const std::string& status) {
            spdlog::debug("[CameraFullscreen] Stream status: {}", status);
            if (view_.is_feed_down()) {
                set_int(s_connecting, 1);
            }
            show_feed_label(view_);
        });
    show_feed_label(view_);
    update_switch();
}

void CameraFullscreen::update_switch() {
    if (!s_subjects.initialized()) {
        return;
    }
    const std::string name = view_.has_stream() ? view_.feed().name : std::string();
    lv_subject_set_string(s_camera_name.get(), name.c_str());
    const auto step =
        webcam::next_camera(get_printer_state().capabilities_state().get_webcams(), name);
    lv_subject_set_int(s_switch_shown.get(), step.kind != webcam::CameraStep::Kind::None ? 1 : 0);
}

void CameraFullscreen::on_cameras_changed() {
    // Without a stream the list was empty until now.
    if (!view_.has_stream() || view_.feed_changed(source_)) {
        view_.stop({image_});
        start();
    } else {
        update_switch();
    }
}

bool CameraFullscreen::open(const std::string& source, PickFn on_pick) {
    if (s_open_) {
        spdlog::debug("[CameraFullscreen] Already open");
        return false;
    }
    if (!get_printer_state().has_webcam()) {
        spdlog::debug("[CameraFullscreen] No webcam configured");
        return false;
    }
    lv_obj_t* screen = lv_screen_active();
    if (!screen) {
        return false;
    }

    // Before the component, whose bindings are dropped without their subjects.
    init_subjects();
    set_int(s_connecting, 1);
    auto* overlay = helix::ui::create_xml_hidden(screen, "camera_fullscreen");
    if (!overlay) {
        spdlog::warn("[CameraFullscreen] Failed to create camera_fullscreen component");
        return false;
    }

    auto* viewer = new CameraFullscreen();
    viewer->overlay_ = overlay;
    viewer->image_ =
        helix::ui::find_required(overlay, "fullscreen_camera_image", "CameraFullscreen");
    viewer->source_ = source;
    viewer->on_pick_ = std::move(on_pick);
    viewer->start();
    if (!viewer->view_.has_stream()) {
        spdlog::warn("[CameraFullscreen] No webcam URLs available");
        delete viewer;
        helix::ui::safe_delete_obj(overlay);
        return false;
    }
    s_open_ = viewer;
    viewer->view_.on_display_sleep([viewer](bool sleeping) {
        viewer->view_.set_max_fps(sleeping ? 0 : viewer->view_.target_fps());
    });
    if (lv_subject_t* list = lv_xml_get_subject(nullptr, "webcam_list_generation")) {
        viewer->webcam_list_observer_ = helix::ui::observe<int>(
            list, viewer,
            [](CameraFullscreen* self, int /*generation*/) { self->on_cameras_changed(); },
            get_printer_state().get_subjects_lifetime());
    }

    lv_obj_add_event_cb(overlay, on_pressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(overlay, on_pressing, LV_EVENT_PRESSING, nullptr);
#if LV_USE_GESTURE_RECOGNITION
    lv_obj_add_event_cb(overlay, on_gesture, LV_EVENT_GESTURE, nullptr);
#endif

    helix::nav::register_overlay(overlay, nullptr);
    lv_obj_add_event_cb(overlay, on_overlay_deleted, LV_EVENT_DELETE, nullptr);
    // The close is queued; a stale one must not shut a viewer opened since.
    helix::nav::on_close(overlay, [overlay]() {
        if (s_open_ && s_open_->overlay_ == overlay) {
            close();
        }
    });

    // It fills the screen by its own XML: the overlay geometry calculator would
    // give it a partial width, offset to one side.
    helix::nav::set_overlay_width_unmanaged(overlay);
    helix::nav::push_overlay(overlay);
    spdlog::info("[CameraFullscreen] Opened (stream={}, snapshot={})",
                 viewer->view_.feed().stream_url, viewer->view_.feed().snapshot_url);
    return true;
}

void CameraFullscreen::close() {
    CameraFullscreen* viewer = std::exchange(s_open_, nullptr);
    if (!viewer) {
        return;
    }
    helix::ui::hide_camera_switch_menu();
    viewer->webcam_list_observer_.reset();
    // Clears the image and waits out the render thread before the frame
    // buffers go, and joins the stream off the main thread.
    viewer->view_.stop({viewer->image_});

    // Taken out first: deleting it fires on_overlay_deleted(), which must see
    // this close already under way.
    lv_obj_t* overlay = viewer->overlay_;
    viewer->overlay_ = nullptr;
    helix::ui::safe_delete_obj(overlay);

    delete viewer;
    spdlog::debug("[CameraFullscreen] Closed");
}

void CameraFullscreen::on_overlay_deleted(lv_event_t* e) {
    if (!s_open_ || !s_open_->overlay_.names_dying(lv_event_get_target_obj(e))) {
        return;
    }
    s_open_->overlay_ = nullptr;
    s_open_->image_ = nullptr;
    close();
}

bool open_standalone_camera_fullscreen(lv_obj_t* parent_screen) {
    return parent_screen && CameraFullscreen::open("");
}

} // namespace helix

#endif // HELIX_HAS_CAMERA
