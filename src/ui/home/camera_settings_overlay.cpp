// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera_settings_overlay.h"

#include "lvgl.h"
#include "printer_capabilities_state.h"

#if HELIX_HAS_CAMERA

#include "ui_callback_helpers.h"
#include "ui_nav.h"
#include "ui_next_tick.h"
#include "ui_picker_option_row.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "camera_view_settings.h"
#include "core/observer_factory.h"
#include "json_utils.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "printer_state.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"
#include "webcam_selection.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>

namespace helix {

namespace {

constexpr const char* kSourceChoice = "cam_source_choice";

} // namespace

CameraSettingsOverlay::~CameraSettingsOverlay() {
    stop_picture();
}

void CameraSettingsOverlay::edit(const std::string& panel_id, const std::string& widget_id) {
    panel_id_ = panel_id;
    widget_id_ = widget_id;
}

void CameraSettingsOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(source_count_, 0, "cam_source_count", subjects_);
    UI_MANAGED_SUBJECT_INT(source_list_min_, 0, "cam_source_list_min", subjects_);
    UI_MANAGED_SUBJECT_INT(source_list_max_, 0, "cam_source_list_max", subjects_);
    UI_MANAGED_SUBJECT_INT(rotation_subject_, 0, "cam_rotation", subjects_);
    UI_MANAGED_SUBJECT_INT(flip_h_subject_, 0, "cam_flip_h", subjects_);
    UI_MANAGED_SUBJECT_INT(flip_v_subject_, 0, "cam_flip_v", subjects_);
    UI_MANAGED_SUBJECT_INT(view_for_shown_, 0, "cam_view_for_shown", subjects_);
    UI_MANAGED_SUBJECT_STRING_N(view_for_text_, view_for_buf_.data(), view_for_buf_.size(), "",
                                "cam_view_for", subjects_);
    UI_MANAGED_SUBJECT_INT(why_shown_, 0, "cam_source_why_shown", subjects_);
    UI_MANAGED_SUBJECT_STRING_N(why_text_, why_buf_.data(), why_buf_.size(), "", "cam_source_why",
                                subjects_);
    UI_MANAGED_SUBJECT_INT(picture_shown_, 0, "cam_picture_shown", subjects_);
    UI_MANAGED_SUBJECT_STRING_N(picture_status_, picture_status_buf_.data(),
                                picture_status_buf_.size(), "", "cam_picture_status", subjects_);
}

void CameraSettingsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_cam_rotate",
         [](lv_event_t* e) {
             auto* self = from_event<CameraSettingsOverlay>(e);
             const auto degrees = helix::ui::event_user_int(e);
             if (self && degrees) {
                 self->rotation_ = *degrees;
                 self->save_view();
             }
         }},
        {"on_cam_flip_h",
         [](lv_event_t* e) {
             if (auto* self = from_event<CameraSettingsOverlay>(e)) {
                 self->flip_h_ = !self->flip_h_;
                 self->save_view();
             }
         }},
        {"on_cam_flip_v",
         [](lv_event_t* e) {
             if (auto* self = from_event<CameraSettingsOverlay>(e)) {
                 self->flip_v_ = !self->flip_v_;
                 self->save_view();
             }
         }},
    });
}

lv_obj_t* CameraSettingsOverlay::create(lv_obj_t* parent) {
    lv_obj_t* root = OverlayBase::create(parent);
    image_ = root ? helix::ui::find_required(root, "cam_picture", get_name()) : nullptr;
    for (const char* name : {"cam_picture_part", "cam_source_why"}) {
        if (lv_obj_t* obj = root ? helix::ui::find_required(root, name, get_name()) : nullptr) {
            lv_obj_add_event_cb(
                obj,
                [](lv_event_t* e) {
                    static_cast<CameraSettingsOverlay*>(lv_event_get_user_data(e))->fit_picture();
                },
                LV_EVENT_SIZE_CHANGED, this);
        }
    }
    return root;
}

void CameraSettingsOverlay::before_show() {
    load_config(
        PanelWidgetManager::instance().get_widget_config(panel_id_).get_widget_config(widget_id_));
    publish_sources(get_printer_state().capabilities_state().get_webcams());
    // Before the push, which makes the tile leave its stream: this view joins it first.
    start_picture();
    spdlog::debug("[{}] Editing '{}': source='{}'", get_name(), widget_id_, source_);
}

void CameraSettingsOverlay::repopulate() {
    publish_sources(cams_);
}

void CameraSettingsOverlay::on_activate() {
    OverlayBase::on_activate();
    start_picture();
    view_.set_max_fps(view_.target_fps());
    if (!webcam_list_observer_) {
        if (lv_subject_t* list = lv_xml_get_subject(nullptr, "webcam_count")) {
            webcam_list_observer_ = helix::ui::observe<int>(
                list, this,
                [](CameraSettingsOverlay* self, int /*count*/) {
                    self->publish_sources(get_printer_state().capabilities_state().get_webcams());
                    self->start_picture();
                },
                get_printer_state().get_subjects_lifetime());
        }
    }
}

void CameraSettingsOverlay::on_deactivating(DeactivateReason reason) {
    webcam_list_observer_.reset();
    if (reason != DeactivateReason::NavigateAway) {
        // The image goes, or the screen sleeps. No tile takes the stream over, and an
        // app sent to the background may be frozen before another tick runs.
        stop_picture();
        return;
    }
    // Paused rather than left: on a close the tile joins the stream as the home screen
    // comes back, within this same navigation, and on_dismissed() leaves it once the
    // panel has slid out. Covered by another screen, nothing comes to join: the
    // camera is let go on the next tick, and on_activate() connects again.
    view_.set_max_fps(0);
    helix::ui::run_next_tick(object_lifetime_.token(), [this]() {
        if (!is_visible() && overlay_root_ && helix::nav::is_in_stack(overlay_root_)) {
            stop_picture();
        }
    });
}

void CameraSettingsOverlay::on_dismissed() {
    stop_picture();
}

void CameraSettingsOverlay::start_picture() {
    if (!image_) {
        return;
    }
    if (view_.has_stream() && view_.feed_changed(source_)) {
        stop_picture();
    }
    if (view_.is_running()) {
        return;
    }
    lv_subject_set_int(&picture_shown_, 0);
    lv_subject_set_string(&picture_status_, lv_tr("Connecting Camera..."));
    const bool started = view_.start(
        source_, {image_},
        [this](lv_draw_buf_t* frame) {
            if (image_) {
                lv_image_set_src(image_, frame);
                const auto w = static_cast<int32_t>(frame->header.w);
                const auto h = static_cast<int32_t>(frame->header.h);
                if (w != picture_w_ || h != picture_h_) {
                    picture_w_ = w;
                    picture_h_ = h;
                    fit_picture();
                }
                lv_subject_set_int(&picture_shown_, 1);
            }
        },
        [this](const std::string& status) {
            lv_subject_set_string(&picture_status_, status.c_str());
        });
    if (!started) {
        lv_subject_set_string(&picture_status_, lv_tr("No Camera"));
    }
}

void CameraSettingsOverlay::stop_picture() {
    view_.stop({image_});
}

void CameraSettingsOverlay::fit_picture() {
    lv_obj_t* frame = image_ ? lv_obj_get_parent(image_) : nullptr;
    if (!frame || picture_w_ <= 0 || picture_h_ <= 0) {
        return;
    }
    lv_obj_t* part = lv_obj_get_parent(frame);
    const int32_t room_w = lv_obj_get_content_width(part);
    int32_t room_h = lv_obj_get_content_height(part);
    lv_obj_t* note = lv_obj_find_by_name(part, "cam_source_why");
    if (note && !lv_obj_is_hidden(note)) {
        room_h -= lv_obj_get_height(note) + lv_obj_get_style_pad_row(part, LV_PART_MAIN);
    }
    if (room_w <= 0 || room_h <= 0) {
        return;
    }
    const int32_t h = std::min(room_h, room_w * picture_h_ / picture_w_);
    lv_obj_set_size(frame, std::min(room_w, h * picture_w_ / picture_h_), h);
}

void CameraSettingsOverlay::load_config(const nlohmann::json& config) {
    base_config_ = config.is_object() ? config : nlohmann::json::object();
    source_ = json_util::read_field<std::string>(base_config_, "source").value_or("");
}

void CameraSettingsOverlay::load_view() {
    shown_ = webcam::select_webcam(cams_, source_);
    const CameraViewSetting s = shown_ ? camera_views::setting_for(*shown_) : CameraViewSetting{};
    rotation_ = s.rotation;
    flip_h_ = s.flip_h;
    flip_v_ = s.flip_v;
    lv_subject_set_int(&rotation_subject_, rotation_);
    lv_subject_set_int(&flip_h_subject_, flip_h_ ? 1 : 0);
    lv_subject_set_int(&flip_v_subject_, flip_v_ ? 1 : 0);

    char buf[128] = "";
    if (shown_ && !shown_->name.empty()) {
        std::snprintf(buf, sizeof(buf), lv_tr("Rotation and flip for %s"), shown_->name.c_str());
    }
    lv_subject_set_string(&view_for_text_, buf);
    lv_subject_set_int(&view_for_shown_, buf[0] != '\0' ? 1 : 0);
}

void CameraSettingsOverlay::save_source() {
    nlohmann::json config = base_config_;
    if (source_.empty()) {
        config.erase("source");
    } else {
        config["source"] = source_;
    }
    PanelWidgetManager::instance().save_widget_config(panel_id_, widget_id_, config);
    load_config(config);
    load_view();
    start_picture();
    spdlog::info("[{}] Saved '{}': source='{}'", get_name(), widget_id_, source_);
}

void CameraSettingsOverlay::save_view() {
    if (shown_) {
        camera_views::save(shown_->name, {rotation_, flip_h_, flip_v_});
        CameraView::refresh_all_transforms();
        spdlog::info("[{}] Camera '{}': rotation={}, flip_h={}, flip_v={}", get_name(),
                     shown_->name, rotation_, flip_h_, flip_v_);
    }
    load_view();
}

void CameraSettingsOverlay::publish_sources(const std::vector<WebcamInfo>& cams) {
    lv_obj_t* list = overlay_root_
                         ? helix::ui::find_required(overlay_root_, "cam_source_list", get_name())
                         : nullptr;
    helix::ui::safe_clean_children(list);
    source_names_.clear();
    const auto add_row = [this, list](const char* label, const char* note) {
        const int index = static_cast<int>(source_names_.size());
        if (list) {
            helix::ui::create_picker_option_row(list, label, kSourceChoice, index,
                                                [this, index] { select_source(index); },
                                                {"value", note, "flex_grow", "1"});
        }
    };
    // Row 0 is the discovery auto-pick.
    add_row(lv_tr("Automatic"), "");
    for (const auto& cam : cams) {
        if (cam.name.empty()) {
            continue; // The local-probe entry has no name; nothing to pick
        }
        source_names_.push_back(cam.name);
        // What picking it gets: a live stream (no note), snapshots of a video
        // CameraStream cannot decode, or for now nothing.
        const char* note = "";
        if (!cam.unavailable_reason.empty()) {
            note = lv_tr("Unavailable");
        } else if (!webcam::is_mjpeg_service(cam.service)) {
            note = lv_tr("Snapshot only");
        }
        add_row(cam.name.c_str(), note);
    }
    cams_ = cams;
    load_view();
    const int rows = static_cast<int>(source_names_.size()) + 1;
    // Rows of a full touch height, shared out smaller where the screen lacks the room
    // for that beside the buttons. Stacked, the picture gives way instead.
    const int most = rows * theme_manager_get_spacing("touch_target_min");
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    const bool stacked = portrait && lv_subject_get_int(portrait) != 0;
    lv_subject_set_int(&source_list_max_, most);
    lv_subject_set_int(&source_list_min_,
                       stacked ? most : rows * theme_manager_get_spacing("button_height_sm"));
    lv_subject_set_int(&source_count_, rows);
    sync_source();
}

void CameraSettingsOverlay::select_source(int index) {
    const bool named = index > 0 && static_cast<size_t>(index) <= source_names_.size();
    source_ = named ? source_names_[static_cast<size_t>(index) - 1] : std::string();
    sync_source();
    save_source();
}

void CameraSettingsOverlay::sync_source() {
    // A saved name no row carries (camera gone from Moonraker) shows as
    // Automatic, which is the feed the tile falls back to.
    const auto it = std::find(source_names_.begin(), source_names_.end(), source_);
    helix::ui::set_choice(kSourceChoice, source_.empty() || it == source_names_.end()
                                             ? 0
                                             : static_cast<int>(it - source_names_.begin()) + 1);

    const auto pick = webcam::select_webcam(cams_, source_);
    std::string why;
    if (pick && !webcam::is_mjpeg_service(pick->service)) {
        const std::string type = webcam::video_type_name(pick->service);
        if (type.empty()) {
            why = lv_tr("This camera's video type isn't supported, so it shows snapshots.");
        } else {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          lv_tr("This camera sends %s video, which HelixScreen can't play, so it "
                                "shows snapshots."),
                          type.c_str());
            why = buf;
        }
    }
    lv_subject_set_string(&why_text_, why.c_str());
    lv_subject_set_int(&why_shown_, why.empty() ? 0 : 1);
    fit_picture(); // a note coming or going changes no size of its own
}

} // namespace helix

#endif // HELIX_HAS_CAMERA
