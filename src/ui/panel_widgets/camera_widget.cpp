// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera_widget.h"

#include "ui_panel_common.h"

#include "lvgl.h"
#include "observe_language.h"
#include "ui/ui_widget_helpers.h"

#if HELIX_HAS_CAMERA

#include "ui_nav_manager.h"

#include "app_globals.h"
#include "camera_fullscreen.h"
#include "camera_settings_overlay.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "printer_state.h"
#include "subject_debug_registry.h"
#include "translation_loader.h"
#include "ui/ui_cleanup_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

static const char* const kDefaultCameraStatusKey = TR_NOOP("No Camera");
static constexpr size_t kStatusCapacity = 64;

static void set_camera_subject(lv_subject_t* subject, int value) {
    if (subject) {
        lv_subject_set_int(subject, value);
    }
}

namespace helix {
void register_camera_widget() {
    register_widget_factory("camera", [](const std::string& instance_id) {
        return std::make_unique<CameraWidget>(instance_id);
    });
    lv_xml_register_event_cb(nullptr, "on_camera_clicked", CameraWidget::on_camera_clicked);
    CameraFullscreen::register_callbacks();
}

void CameraWidget::on_camera_clicked(lv_event_t* e) {
    auto* self = panel_widget_from_event<CameraWidget>(e);
    if (!self)
        return;
    self->record_interaction();
    self->open_fullscreen();
}

// The icon form's content, measured like any icon tile: the glyph over a
// caption that follows show_widget_labels.
CameraWidget::CameraWidget(const std::string& instance_id)
    : TiledPanelWidget(instance_id, TileSizing::Content{"", "", "Camera", false}) {
    // Before the manager parses the component, which drops a binding whose
    // subject is missing at parse time.
    icon_form_subject_ = instance_subjects().add_int("icon_form", 0);
    // 1 while the tile shows its icon-and-status overlay instead of a frame.
    overlay_shown_subject_ = instance_subjects().add_int("overlay_shown", 1);
    // 1 while the tile is too narrow to stream, which hides the status line.
    compact_subject_ = instance_subjects().add_int("compact", 0);
    status_key_ = kDefaultCameraStatusKey;
    status_subject_ =
        instance_subjects().add_string("status_text", kStatusCapacity, lv_tr(status_key_));
}

CameraWidget::~CameraWidget() {
    // detach() handles LVGL pointer cleanup and observer release
    detach();
    // Full cleanup beyond detach: the stream detach() keeps running
    stop_stream();
}

void CameraWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    // A raw lv_obj_delete() of the home page container frees this tile without
    // any detach() call; without the hook the cached child pointers below
    // dangle while the running MJPEG stream keeps deferring frames into them.
    install_delete_hook(widget_obj);

    camera_image_ = lv_obj_find_by_name(widget_obj_, "camera_image");
    // A fresh tile has no frame yet. A stream that outlived the old one has its last.
    set_camera_subject(overlay_shown_subject_, 1);
    view_.redraw();

    language_observer_ = helix::ui::observe_language_change(this, [](CameraWidget* self) {
        if (self->status_key_) {
            self->set_status_key(self->status_key_);
        }
    });

    // Observe printer_has_webcam — URLs may not be available yet at attach
    // time (Moonraker sends webcam list asynchronously). When the subject
    // transitions to 1, try starting the stream if we're active.
    lv_subject_t* gate = lv_xml_get_subject(nullptr, "printer_has_webcam");
    if (gate) {
        webcam_observer_ = helix::ui::observe<int>(
            gate, this,
            [](CameraWidget* self, int val) {
                if (val > 0) {
                    if (self->compact_) {
                        // Compact mode: icon only, status text already hidden
                    } else {
                        self->set_status_key(TR_NOOP("Connecting Camera..."));
                        if (self->active_) {
                            self->start_stream();
                        }
                    }
                } else {
                    // Only stop if the stream isn't being actively displayed.
                    // observe<int> defers via queue_update(), so this callback can
                    // fire AFTER on_activate() already restarted the stream — killing it
                    // and leaving a gray rectangle.
                    if (!self->active_) {
                        self->stop_stream();
                        self->set_status_key(kDefaultCameraStatusKey);
                    }
                }
            },
            get_printer_state().get_subjects_lifetime());
    }

    // A change in the list itself — has_webcam may stay 1 while the camera
    // this widget is configured to show appears or disappears.
    lv_subject_t* list = lv_xml_get_subject(nullptr, "webcam_list_generation");
    if (list) {
        webcam_list_observer_ = helix::ui::observe<int>(
            list, this, [](CameraWidget* self, int /*generation*/) { self->resync_source(); },
            get_printer_state().get_subjects_lifetime());
    }

    spdlog::debug("[CameraWidget] Attached");
}

void CameraWidget::detach() {
    // No early return on a null widget_obj_. on_hooked_root_deleted() nulls the
    // tile pointers when the tree dies raw, and the destructor's detach() is
    // then the only path left that reaches the fps timer and the observers - so
    // every step guards its own pointer instead, the same shape
    // ThermistorWidget::detach() uses.

    // Lightweight detach: release observers and LVGL pointers but preserve
    // the camera stream. The stream token is intentionally NOT expired here
    // (unlike other widgets) — the stream keeps running during the
    // detach→reattach gap. Frame callbacks check camera_image_ (null
    // after detach) and safely no-op until re-attach.
    webcam_observer_.reset();
    webcam_list_observer_.reset();
    edit_mode_observer_.reset();
    language_observer_.reset();
    if (fps_recheck_timer_) {
        lv_timer_delete(fps_recheck_timer_);
        fps_recheck_timer_ = nullptr;
    }

    // Off before the caller condemns this tree: every detach() call site hands
    // the container to safe_clean_children() straight after, and that late
    // delete must not fire on_hooked_root_deleted() into a widget that has
    // since been re-attached.
    uninstall_delete_hook();

    // The tile outlives this call until the caller's deferred clean, and a
    // frame of a new size frees the buffers of the old one once every image
    // this widget feeds has moved on: this one must not still show one.
    if (camera_image_ && lv_is_initialized()) {
        lv_image_set_src(camera_image_, nullptr);
    }
    forget_tile_widgets();

    spdlog::debug("[CameraWidget] Detached (stream preserved)");
}

void CameraWidget::on_hooked_root_deleted() {
    // Runs inside LVGL's delete event for the tile: drop the cached tile
    // pointers ONLY.
    //
    // Do NOT expire the stream token (view_.stream_token()) here. It guards the MJPEG frame and
    // status deferrals of a stream that outlives the tree, and a token the running stream captured
    // at start_stream() never recovers from an invalidate(): LifetimeToken::expired() compares its
    // snapshot against the bumped generation, so every later frame is dropped for the life of that
    // stream.
    //
    // Dropping camera_image_ is what makes the deferrals safe instead: the frame
    // lambda no-ops on a null image, so a frame arriving after the tile died
    // writes nothing.
    forget_tile_widgets();
}

void CameraWidget::forget_tile_widgets() {
    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
    camera_image_ = nullptr;
}

void CameraWidget::on_activate() {
    spdlog::debug("[CameraWidget] on_activate (was active={})", active_);
    active_ = true;

    // Suspend the camera stream while the screen is off (saves ~20% CPU on Pi).
    // The handler lives in view_, so it dies with this widget.
    view_.on_display_sleep([this](bool sleeping) {
        asleep_ = sleeping;
        if (sleeping) {
            spdlog::debug("[CameraWidget] Display sleeping — stopping camera stream");
            stop_stream();
        } else if (active_ && !compact_) {
            spdlog::debug("[CameraWidget] Display waking — restarting camera stream");
            start_stream();
            update_stream_fps();
        }
    });

    // Observe edit mode changes to throttle camera fps
    if (!edit_mode_observer_) {
        lv_subject_t* edit_subj = &get_home_edit_mode_subject();
        edit_mode_observer_ = helix::ui::observe<int>(
            edit_subj, this, [](CameraWidget* self, int /*val*/) { self->update_stream_fps(); },
            get_app_globals_subjects_lifetime());
    }

    if (!compact_) {
        start_stream();
    } else {
        // Compact mode: just show the icon overlay, no stream
        set_camera_subject(overlay_shown_subject_, 1);
    }
}

void CameraWidget::on_deactivate() {
    spdlog::debug("[CameraWidget] on_deactivate (was active={})", active_);
    active_ = false;
    stop_stream();
}

bool CameraWidget::fits_at(int width_px, int height_px) const {
    const int cell = sizing_.whole_cell_px();
    return (width_px >= cell && height_px >= cell) || sizing_.fits(width_px, height_px);
}

void CameraWidget::on_size_changed(int colspan, int rowspan, int width_px, int height_px) {
    sizing_.measure_and_publish(width_px, height_px);
    // Spans are in tracks: under one whole cell on either axis is the icon
    // form, a button that opens the fullscreen view and streams nothing.
    icon_form_ = colspan < kTracksPerCell || rowspan < kTracksPerCell;
    lv_subject_set_int(icon_form_subject_, icon_form_ ? 1 : 0);

    bool was_compact = compact_;
    // Width-only: the live view fills its cell edge-to-edge either way
    // (LV_IMAGE_ALIGN_COVER), so extra height alone never earns the widget
    // a stream it wouldn't otherwise get — only a second column does, same
    // as fan_stack's row layout.
    compact_ = icon_form_ || (width_px < widget_size::w_normal());
    set_camera_subject(compact_subject_, compact_ ? 1 : 0);

    if (camera_image_) {
        lv_image_set_inner_align(camera_image_, LV_IMAGE_ALIGN_COVER);
    }

    if (compact_ && !was_compact) {
        stop_stream();
        if (camera_image_) {
            lv_image_set_src(camera_image_, nullptr);
        }
        set_camera_subject(overlay_shown_subject_, 1);
    } else if (!compact_ && was_compact) {
        // Transitioning from compact to larger: the status text shows again
        // with camera_compact; start streaming
        if (active_) {
            start_stream();
        }
    }
}

void CameraWidget::start_stream() {
    ++start_stream_calls_;
    if (view_.is_running()) {
        spdlog::debug("[CameraWidget] start_stream: already running, skipping");
        return;
    }

    const bool started = view_.start(
        configured_source(), {camera_image_},
        [this](lv_draw_buf_t* frame) {
            // Re-evaluate fps on the UI thread (overlay/edit state is UI-thread only)
            update_stream_fps();
            if (camera_image_) {
                lv_image_set_src(camera_image_, frame);
                show_feed_state();
            }
        },
        [this](const std::string& status) {
            if (view_.is_feed_down()) {
                show_feed_state();
                return;
            }
            set_status_text(status.c_str());
        });
    if (!started) {
        spdlog::debug("[CameraWidget] start_stream: no URLs available yet, waiting for observer");
        return;
    }
    update_stream_fps();

    set_status_key(TR_NOOP("Connecting Camera..."));

    // Show the overlay again so the user sees "Connecting Camera..." instead
    // of a bare gray rectangle: the previous stream's first frame hid it.
    set_camera_subject(overlay_shown_subject_, 1);
}

void CameraWidget::show_feed_state() {
    // The last picture of a camera that is down would pass for a live one, a
    // repeat of it included, so the overlay covers it.
    const bool down = view_.is_feed_down();
    if (down) {
        set_status_key(TR_NOOP("Connecting Camera..."));
    } else {
        set_status_text("");
    }
    set_camera_subject(overlay_shown_subject_, down ? 1 : 0);
}

void CameraWidget::stop_stream() {
    ++stop_stream_calls_;
    if (!view_.has_stream()) {
        spdlog::trace("[CameraWidget] stop_stream: no stream to stop");
        return;
    }
    spdlog::debug("[CameraWidget] stop_stream: stopping active stream (active={})", active_);
    view_.stop({camera_image_});
    // The re-check only serves a paused stream.
    if (fps_recheck_timer_) {
        lv_timer_delete(fps_recheck_timer_);
        fps_recheck_timer_ = nullptr;
    }
}

void CameraWidget::set_config(const nlohmann::json& config) {
    config_ = config;
    resync_source();
}

std::string CameraWidget::configured_source() const {
    return helix::json_util::safe_string(config_, "source");
}

void CameraWidget::resync_source() {
    if (!view_.has_stream())
        return; // Nothing running: start_stream() reads the config when it does
    if (!view_.feed_changed(configured_source())) {
        return;
    }
    auto feed = CameraStream::resolve_from_printer(configured_source());
    spdlog::info("[CameraWidget] Camera feed changed to '{}' — restarting stream",
                 !feed ? "<none>" : (feed->name.empty() ? "<auto>" : feed->name));
    const bool keep_running = active_ && !compact_;
    stop_stream();
    if (!feed) {
        set_status_key(kDefaultCameraStatusKey);
        return;
    }
    if (keep_running) {
        start_stream();
    }
}

OverlayBase* CameraWidget::edit_settings_overlay() {
    auto& overlay = get_camera_settings_overlay();
    overlay.edit(panel_id(), id());
    return &overlay;
}

void CameraWidget::update_stream_fps() {
    if (!view_.has_stream())
        return;

    if (asleep_) {
        view_.set_max_fps(0);
        return;
    }

    if (NavigationManager::instance().has_open_overlays()) {
        view_.set_max_fps(0); // Paused — overlay covering us
        // Schedule periodic re-check so we resume when overlay closes.
        // When paused, no frames deliver → no callback → no re-evaluation.
        if (!fps_recheck_timer_) {
            fps_recheck_timer_ = lv_timer_create(
                [](lv_timer_t* t) {
                    static_cast<CameraWidget*>(lv_timer_get_user_data(t))->update_stream_fps();
                },
                500, this);
        }
        return;
    }

    if (fps_recheck_timer_) {
        lv_timer_delete(fps_recheck_timer_);
        fps_recheck_timer_ = nullptr;
    }

    lv_subject_t* edit_subj = &get_home_edit_mode_subject();
    if (lv_subject_get_int(edit_subj) != 0) {
        view_.set_max_fps(2); // Reduced — edit mode
        return;
    }

    view_.set_max_fps(view_.target_fps()); // Normal — capped at configured fps
}

void CameraWidget::set_status_text(const char* text) {
    status_key_ = nullptr;
    if (status_subject_) {
        lv_subject_set_string(status_subject_, text);
    }
}

void CameraWidget::set_status_key(const char* key) {
    set_status_text(lv_tr(key));
    status_key_ = key;
}

void CameraWidget::open_fullscreen() {
    // A view of its own on this tile's camera: what is switched there stays there.
    CameraFullscreen::open(configured_source());
}

} // namespace helix

#endif // HELIX_HAS_CAMERA
