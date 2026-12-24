// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera_widget.h"

#include "ui_panel_common.h"

#include "lvgl.h"
#include "observe_language.h"
#include "ui/ui_widget_helpers.h"

#if HELIX_HAS_CAMERA

#include "ui_nav_manager.h"

#include "app_globals.h"
#include "camera_config_modal.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "display_manager.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "printer_state.h"
#include "subject_debug_registry.h"
#include "subject_managed_panel.h"
#include "system/telemetry_manager.h"
#include "translation_loader.h"
#include "ui/ui_cleanup_helpers.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <utility>
#include <vector>

// The fullscreen view's subject. Static: one fullscreen view is open at a
// time. Each tile's own subjects are per instance (see CameraWidget()).
// 1 until the open fullscreen view draws its first frame.
static helix::Subject s_camera_fullscreen_connecting_subject;
// What the fullscreen view is showing: "Live" or the snapshot pace.
static helix::Subject s_camera_fullscreen_feed_label_subject;
static char s_feed_label_buf[64];
static helix::WidgetSubjects s_subjects{"CameraWidgetSubjects"};
static const char* const kDefaultCameraStatusKey = TR_NOOP("No Camera");
static constexpr size_t kStatusCapacity = 64;

static void camera_widget_init_subjects() {
    s_subjects.ensure_init([] {
        s_camera_fullscreen_connecting_subject.init_int(1);
        s_subjects.publish("camera_fullscreen_connecting", &s_camera_fullscreen_connecting_subject);
        s_camera_fullscreen_feed_label_subject.init_string(s_feed_label_buf, nullptr,
                                                           sizeof(s_feed_label_buf), "");
        s_subjects.publish("camera_fullscreen_feed_label", &s_camera_fullscreen_feed_label_subject);

        spdlog::debug("[CameraWidget] Subjects initialized");
    });
}

// Shows what @p view's stream is doing, once per change.
static void show_feed_label(const helix::CameraView& view) {
    if (!s_subjects.initialized()) {
        return;
    }
    const std::string label = view.feed_label();
    if (label != s_feed_label_buf) {
        lv_subject_set_string(s_camera_fullscreen_feed_label_subject.get(), label.c_str());
    }
}

static void set_camera_subject(lv_subject_t* subject, int value) {
    if (subject &&
        (subject != s_camera_fullscreen_connecting_subject.get() || s_subjects.initialized())) {
        lv_subject_set_int(subject, value);
    }
}

// Only one fullscreen camera overlay can be open at a time
static helix::CameraWidget* s_fullscreen_owner = nullptr;

// All currently-attached CameraWidget instances. Used by the standalone
// fullscreen viewer to delegate to an existing widget's stream rather than
// open a second concurrent connection (which most MJPEG streamers reject).
static std::vector<helix::CameraWidget*> s_attached_widgets;

static void on_camera_fullscreen_close(lv_event_t* /*e*/) {
    if (s_fullscreen_owner) {
        s_fullscreen_owner->close_fullscreen();
    } else {
        // Standalone fullscreen viewer (no owning CameraWidget) — the
        // NavigationManager-registered close callback handles cleanup.
        helix::nav::go_back();
    }
}

namespace helix {
void register_camera_widget() {
    register_widget_factory("camera", [](const std::string& instance_id) {
        return std::make_unique<CameraWidget>(instance_id);
    });
    register_widget_subjects("camera", camera_widget_init_subjects);
    lv_xml_register_event_cb(nullptr, "on_camera_clicked", CameraWidget::on_camera_clicked);
    lv_xml_register_event_cb(nullptr, "on_camera_fullscreen_close", on_camera_fullscreen_close);

    // Camera config modal callbacks (registered once, not per-modal-instance)
    lv_xml_register_event_cb(nullptr, "on_cam_rotate_0", CameraConfigModal::on_rotate_0);
    lv_xml_register_event_cb(nullptr, "on_cam_rotate_90", CameraConfigModal::on_rotate_90);
    lv_xml_register_event_cb(nullptr, "on_cam_rotate_180", CameraConfigModal::on_rotate_180);
    lv_xml_register_event_cb(nullptr, "on_cam_rotate_270", CameraConfigModal::on_rotate_270);
    lv_xml_register_event_cb(nullptr, "on_cam_flip_h_toggled",
                             CameraConfigModal::on_flip_h_toggled);
    lv_xml_register_event_cb(nullptr, "on_cam_flip_v_toggled",
                             CameraConfigModal::on_flip_v_toggled);
    lv_xml_register_event_cb(nullptr, "on_cam_source_clicked",
                             CameraConfigModal::on_source_clicked);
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
    // detach() handles LVGL pointer cleanup, observer release, fullscreen close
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
    // A fresh tile has no frame yet, even when the stream outlived the old one.
    set_camera_subject(overlay_shown_subject_, 1);

    language_observer_ = helix::ui::observe_language_change(this, [](CameraWidget* self) {
        if (self->status_key_) {
            self->set_status_key(self->status_key_);
        }
    });

    if (std::find(s_attached_widgets.begin(), s_attached_widgets.end(), this) ==
        s_attached_widgets.end()) {
        s_attached_widgets.push_back(this);
    }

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
                    // and leaving a gray rectangle. Also skip if fullscreen overlay is
                    // open — the stream must keep running for the fullscreen view.
                    if (!self->active_ && !self->fullscreen_overlay_) {
                        self->stop_stream();
                        self->set_status_key(kDefaultCameraStatusKey);
                    }
                }
            },
            get_printer_state().get_subjects_lifetime());
    }

    // A change in the list itself — has_webcam may stay 1 while the camera
    // this widget is configured to show appears or disappears.
    lv_subject_t* list = lv_xml_get_subject(nullptr, "webcam_count");
    if (list) {
        webcam_list_observer_ = helix::ui::observe<int>(
            list, this, [](CameraWidget* self, int /*count*/) { self->resync_source(); },
            get_printer_state().get_subjects_lifetime());
    }

    spdlog::debug("[CameraWidget] Attached");
}

void CameraWidget::detach() {
    // No early return on a null widget_obj_. on_hooked_root_deleted() nulls the
    // tile pointers when the tree dies raw, and the destructor's detach() is
    // then the only path left that reaches the fps timer, the observers and the
    // fullscreen overlay - so every step guards its own pointer instead, the
    // same shape ThermistorWidget::detach() uses.

    // Synchronously destroy fullscreen overlay. Cannot use close_fullscreen()
    // because go_back() is deferred and 'this' may be destroyed before it fires.
    destroy_fullscreen();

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

    auto it = std::find(s_attached_widgets.begin(), s_attached_widgets.end(), this);
    if (it != s_attached_widgets.end()) {
        s_attached_widgets.erase(it);
    }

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
    // stream. The fullscreen overlay is a child of the screen, not of the tile, so a page-container
    // delete leaves it live and still being fed - invalidating here freezes a fullscreen view the
    // user is watching.
    //
    // Dropping camera_image_ is what makes the deferrals safe instead: the
    // frame lambda resolves its target as
    // `fullscreen_image_ ? fullscreen_image_ : camera_image_` and no-ops on a
    // null target, so a frame arriving after the tile died writes nothing.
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
            // Don't stop the stream if fullscreen overlay is open — the
            // user is actively viewing the camera feed.
            if (!fullscreen_overlay_) {
                spdlog::debug("[CameraWidget] Display sleeping — stopping camera stream");
                stop_stream();
            } else {
                // Nobody sees the picture, so stop fetching it.
                view_.set_max_fps(0);
            }
        } else if (fullscreen_overlay_ || (active_ && !compact_)) {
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
    spdlog::debug("[CameraWidget] on_deactivate (was active={}, fullscreen={})", active_,
                  fullscreen_overlay_ != nullptr);
    active_ = false;
    // Don't stop the stream if fullscreen is open — we're still showing frames
    if (!fullscreen_overlay_) {
        stop_stream();
    }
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
        if (!fullscreen_overlay_) {
            stop_stream();
        }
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
        configured_source(), config_, {fullscreen_image_, camera_image_},
        [this](lv_draw_buf_t* frame) {
            // Re-evaluate fps on the UI thread (overlay/edit state is UI-thread only)
            update_stream_fps();

            // The tile under an open fullscreen view follows too: CameraView
            // frees the buffers of an earlier frame size once every image has
            // moved on, and it keeps the tile current for when the view closes.
            if (fullscreen_image_ && camera_image_) {
                lv_image_set_src(camera_image_, frame);
            }
            if (fullscreen_image_) {
                show_feed_label(view_);
            }
            lv_obj_t* target = fullscreen_image_ ? fullscreen_image_ : camera_image_;
            if (target) {
                lv_image_set_src(target, frame);
                set_status_text("");
                // Drop the "Connecting" indicator of the view this frame went
                // to: the fullscreen one while it is open, else the tile's.
                set_camera_subject(fullscreen_image_ ? s_camera_fullscreen_connecting_subject.get()
                                                     : overlay_shown_subject_,
                                   0);
            }
        },
        [this](const std::string& status) {
            set_status_text(status.c_str());
            // A stream that gave up on MJPEG changes the kind of feed.
            if (fullscreen_image_) {
                show_feed_label(view_);
            }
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

void CameraWidget::stop_stream() {
    ++stop_stream_calls_;
    if (!view_.has_stream()) {
        spdlog::trace("[CameraWidget] stop_stream: no stream to stop");
        return;
    }
    spdlog::debug("[CameraWidget] stop_stream: stopping active stream (active={})", active_);
    view_.stop({fullscreen_image_, camera_image_});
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
    auto feed = CameraStream::resolve_from_printer(configured_source());
    if (feed && feed->stream_url == view_.feed().stream_url &&
        feed->snapshot_url == view_.feed().snapshot_url) {
        return;
    }
    spdlog::info("[CameraWidget] Camera feed changed to '{}' — restarting stream",
                 !feed ? "<none>" : (feed->name.empty() ? "<auto>" : feed->name));
    bool keep_running = fullscreen_overlay_ || (active_ && !compact_);
    stop_stream();
    if (!feed) {
        set_status_key(kDefaultCameraStatusKey);
        return;
    }
    if (keep_running) {
        start_stream();
    }
}

bool CameraWidget::on_edit_configure() {
    spdlog::info("[CameraWidget] Configure requested - showing config modal");
    config_modal_ =
        std::make_unique<CameraConfigModal>(id(), panel_id(), [this](const nlohmann::json& config) {
            config_ = config;
            apply_transform();
            resync_source();
        });
    config_modal_->show(lv_screen_active());
    return false;
}

void CameraWidget::apply_transform() {
    view_.apply_transform(config_);
}

void CameraWidget::update_stream_fps() {
    if (!view_.has_stream())
        return;

    if (asleep_) {
        view_.set_max_fps(0);
        return;
    }

    if (!fullscreen_overlay_ && NavigationManager::instance().has_open_overlays()) {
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
    if (fullscreen_overlay_ || !parent_screen_) {
        return;
    }

    // In compact mode, the stream isn't running yet — start it now
    if (!view_.has_stream()) {
        start_stream();
    }
    if (!view_.has_stream()) {
        return; // No URLs available
    }
    show_fullscreen_overlay();
}

void CameraWidget::show_fullscreen_overlay() {
    // Only one fullscreen camera at a time across all instances
    if (s_fullscreen_owner) {
        return;
    }

    lv_obj_t* screen = lv_screen_active();
    if (!screen) {
        return;
    }

    // Hidden until push_overlay shows it, and connecting until its first frame
    set_camera_subject(s_camera_fullscreen_connecting_subject.get(), 1);
    auto* overlay = helix::ui::create_xml_hidden(screen, "camera_fullscreen");
    if (!overlay) {
        spdlog::warn("[CameraWidget] Failed to create camera_fullscreen component");
        return;
    }

    show_feed_label(view_);
    fullscreen_overlay_ = overlay;
    fullscreen_image_ =
        helix::ui::find_required(overlay, "fullscreen_camera_image", "CameraWidget");
    s_fullscreen_owner = this;
    lv_obj_add_event_cb(overlay, on_fullscreen_overlay_deleted, LV_EVENT_DELETE, nullptr);

    if (fullscreen_image_) {
        lv_image_set_inner_align(fullscreen_image_, LV_IMAGE_ALIGN_COVER);

        if (camera_image_) {
            const void* src = lv_image_get_src(camera_image_);
            if (src) {
                lv_image_set_src(fullscreen_image_, src);
            }
        }
    }

    // Register with NavigationManager for lifecycle and cleanup.
    // The close callback handles both explicit close (close button) and
    // NavigationManager-initiated close (backdrop click, back gesture).
    helix::nav::register_overlay(overlay, nullptr);
    helix::nav::on_close(overlay, [this]() {
        // Clear image source before deletion to prevent dangling draw buf reference
        if (fullscreen_image_) {
            lv_image_set_src(fullscreen_image_, nullptr);
        }
        fullscreen_image_ = nullptr;
        // A raw overlay delete frees the slot before this queued close runs, so
        // another widget may own it by now.
        if (s_fullscreen_owner == this) {
            s_fullscreen_owner = nullptr;
        }

        helix::ui::safe_delete_obj(fullscreen_overlay_);

        // In compact mode, stop the stream — the widget only shows an icon
        if (compact_) {
            stop_stream();
            set_camera_subject(overlay_shown_subject_, 1);
        }

        spdlog::debug("[CameraWidget] Fullscreen overlay closed");
    });

    // Fullscreen camera is width-unmanaged: it fills the entire screen via
    // its own XML (width="100%" height="100%") and must NOT go through the
    // standard overlay geometry calculator, which would give it a partial
    // transient width and offset it to one side.
    helix::nav::set_overlay_width_unmanaged(overlay);
    helix::nav::push_overlay(overlay);

    spdlog::info("[CameraWidget] Opened fullscreen camera");
}

void CameraWidget::on_fullscreen_overlay_deleted(lv_event_t* e) {
    // Resolved through s_fullscreen_owner rather than user data: every
    // deliberate close clears the owner before deleting the overlay, so only an
    // unplanned delete reaches the body, and a widget destroyed first is never
    // dereferenced.
    CameraWidget* owner = s_fullscreen_owner;
    if (!owner || owner->fullscreen_overlay_ != lv_event_get_target(e)) {
        return;
    }
    owner->fullscreen_overlay_ = nullptr;
    owner->fullscreen_image_ = nullptr;
    s_fullscreen_owner = nullptr;
    spdlog::debug("[CameraWidget] Fullscreen overlay deleted without a close");
}

void CameraWidget::close_fullscreen() {
    if (!fullscreen_overlay_) {
        return;
    }

    // go_back() fires the registered close callback which handles all cleanup
    helix::nav::go_back();
}

StandaloneCameraViewer* StandaloneCameraViewer::s_open_ = nullptr;

StandaloneCameraViewer::StandaloneCameraViewer() = default;

void StandaloneCameraViewer::close() {
    StandaloneCameraViewer* viewer = std::exchange(s_open_, nullptr);
    if (!viewer) {
        return;
    }

    // Clears the image and waits out the render thread before the frame
    // buffers go, and joins the stream off the main thread.
    viewer->view_.stop({viewer->image_});

    // Taken out first: deleting it fires on_overlay_deleted(), which must see
    // this close already under way.
    lv_obj_t* overlay = std::exchange(viewer->overlay_, nullptr);
    helix::ui::safe_delete_obj(overlay);

    delete viewer;
    spdlog::debug("[CameraWidget] Standalone fullscreen closed");
}

void StandaloneCameraViewer::on_overlay_deleted(lv_event_t* e) {
    if (!s_open_ || s_open_->overlay_ != lv_event_get_target(e)) {
        return;
    }
    s_open_->overlay_ = nullptr;
    s_open_->image_ = nullptr;
    close();
}

bool StandaloneCameraViewer::open(lv_obj_t* parent_screen) {
    if (!parent_screen) {
        return false;
    }

    // Single fullscreen at a time across all entry points
    if (s_fullscreen_owner || s_open_) {
        spdlog::debug(
            "[CameraWidget] Standalone fullscreen open requested, but one is already open");
        return false;
    }

    if (!get_printer_state().has_webcam()) {
        spdlog::debug("[CameraWidget] Standalone fullscreen requested, but no webcam configured");
        return false;
    }

    // Prefer an existing attached CameraWidget: its fullscreen shows the
    // stream it already owns.
    if (!s_attached_widgets.empty()) {
        spdlog::debug("[CameraWidget] Delegating standalone fullscreen to attached widget");
        s_attached_widgets.front()->open_fullscreen();
        return s_fullscreen_owner != nullptr;
    }

    lv_obj_t* screen = lv_screen_active();
    if (!screen) {
        return false;
    }

    // Its spinner binds a widget subject, which no camera tile may have
    // registered yet.
    camera_widget_init_subjects();
    set_camera_subject(s_camera_fullscreen_connecting_subject.get(), 1);
    auto* overlay = helix::ui::create_xml_hidden(screen, "camera_fullscreen");
    if (!overlay) {
        spdlog::warn("[CameraWidget] Standalone: failed to create camera_fullscreen component");
        return false;
    }

    auto* viewer = new StandaloneCameraViewer();
    viewer->overlay_ = overlay;
    viewer->image_ = helix::ui::find_required(overlay, "fullscreen_camera_image", "CameraWidget");
    if (viewer->image_) {
        lv_image_set_inner_align(viewer->image_, LV_IMAGE_ALIGN_COVER);
    }

    // No per-user transform is persisted for this view: the camera's own flips.
    const bool started = viewer->view_.start(
        "", nlohmann::json::object(), {viewer->image_},
        [viewer](lv_draw_buf_t* frame) {
            if (!viewer->image_) {
                return;
            }
            lv_image_set_src(viewer->image_, frame);
            show_feed_label(viewer->view_);
            // First frame: hide the "Connecting..." spinner
            set_camera_subject(s_camera_fullscreen_connecting_subject.get(), 0);
        },
        [viewer](const std::string& status) {
            spdlog::debug("[CameraWidget] Standalone stream status: {}", status);
            show_feed_label(viewer->view_);
        });
    viewer->view_.on_display_sleep([viewer](bool sleeping) {
        viewer->view_.set_max_fps(sleeping ? 0 : viewer->view_.target_fps());
    });
    if (!started) {
        spdlog::warn("[CameraWidget] Standalone fullscreen: no webcam URLs available");
        delete viewer;
        helix::ui::safe_delete_obj(overlay);
        return false;
    }
    s_open_ = viewer;
    show_feed_label(viewer->view_);

    helix::nav::register_overlay(overlay, nullptr);
    lv_obj_add_event_cb(overlay, on_overlay_deleted, LV_EVENT_DELETE, nullptr);
    // The close is queued; a stale one must not shut a viewer opened since.
    helix::nav::on_close(overlay, [overlay]() {
        if (s_open_ && s_open_->overlay_ == overlay) {
            close();
        }
    });

    // Same width-unmanaged marking as CameraWidget::show_fullscreen_overlay(): this is
    // the identical camera_fullscreen component, and without this it goes
    // through the overlay geometry calculator and renders at a partial
    // transient width offset to one side.
    helix::nav::set_overlay_width_unmanaged(overlay);
    helix::nav::push_overlay(overlay);
    spdlog::info("[CameraWidget] Standalone fullscreen opened (stream={}, snapshot={})",
                 viewer->view_.feed().stream_url, viewer->view_.feed().snapshot_url);
    return true;
}

bool open_standalone_camera_fullscreen(lv_obj_t* parent_screen) {
    return StandaloneCameraViewer::open(parent_screen);
}

void CameraWidget::destroy_fullscreen() {
    if (!fullscreen_overlay_) {
        return;
    }

    // Synchronous cleanup — used by detach() when 'this' may be destroyed
    // before deferred go_back() callbacks fire.
    if (fullscreen_image_) {
        lv_image_set_src(fullscreen_image_, nullptr);
    }
    fullscreen_image_ = nullptr;
    s_fullscreen_owner = nullptr;

    helix::nav::clear_on_close(fullscreen_overlay_);
    helix::nav::unregister_overlay(fullscreen_overlay_);
    helix::ui::safe_delete_obj(fullscreen_overlay_);

    spdlog::debug("[CameraWidget] Fullscreen overlay destroyed (synchronous)");
}

} // namespace helix

#endif // HELIX_HAS_CAMERA
