// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_printer_dashboard_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_change_host_modal.h"
#include "ui_nav_manager.h"
#include "ui_printer_list_overlay.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "helix/xml/indexed_subject_pool.h"
#include "i_moonraker_client.h"
#include "printer_dashboard_model.h"
#include "printer_image_manager.h"
#include "printer_images.h"
#include "printer_network_state.h"
#include "printer_peek.h"
#include "printer_state.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#if HELIX_HAS_CAMERA
#include "camera_view.h"
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <ctime>

namespace helix::ui {

namespace {

using dashboard::TileState;
using xml::IndexedSubjectPool;

/// Where the dashboard's tiles/rows choice is kept: one choice for every printer.
constexpr const char* kViewConfigPath = "/dashboard/view";
constexpr int kViewTiles = 0;
constexpr int kViewRows = 1;
/// The most frames a second a tile's camera decodes: several streams share the CPU.
constexpr int kTileMaxFps = 10;
/// Where each printer keeps when it last answered the dashboard (epoch seconds).
constexpr const char* kLastSeenKey = "dashboard_last_seen";

std::string last_seen_path(const std::string& printer_id) {
    return "/printers/" + printer_id + "/" + kLastSeenKey;
}

/// How long a camera whose stream gave up waits before it is tried again.
constexpr uint32_t kCameraRetryMs = 30000;

IndexedSubjectPool s_name{"dash_tile", IndexedSubjectPool::Type::String, 128, "_name"};
IndexedSubjectPool s_state{"dash_tile", IndexedSubjectPool::Type::Int, 0, "_state"};
IndexedSubjectPool s_headline{"dash_tile", IndexedSubjectPool::Type::String, 64, "_headline"};
IndexedSubjectPool s_detail{"dash_tile", IndexedSubjectPool::Type::String, 160, "_detail"};
IndexedSubjectPool s_extra{"dash_tile", IndexedSubjectPool::Type::String, 160, "_extra"};
IndexedSubjectPool s_progress{"dash_tile", IndexedSubjectPool::Type::Int, 0, "_progress"};
IndexedSubjectPool s_active{"dash_tile", IndexedSubjectPool::Type::Int, 0, "_active"};
IndexedSubjectPool s_camera{"dash_tile", IndexedSubjectPool::Type::Int, 0, "_camera"};
IndexedSubjectPool s_picture{"dash_tile", IndexedSubjectPool::Type::String, 256, "_picture"};

IndexedSubjectPool* const s_pools[] = {&s_name,     &s_state,  &s_headline, &s_detail, &s_extra,
                                       &s_progress, &s_active, &s_camera,   &s_picture};

PrinterPeekFactory s_peek_factory;

helix::Subject s_detail_level;
helix::Subject s_view;

void set_string_if_changed(IndexedSubjectPool& pool, size_t i, const std::string& v) {
    const char* now = lv_subject_get_string(pool.at(i));
    if (!now || v != now) {
        pool.set_string(i, v);
    }
}

void set_int_if_changed(IndexedSubjectPool& pool, size_t i, int v) {
    if (lv_subject_get_int(pool.at(i)) != v) {
        pool.set_int(i, v);
    }
}

uint32_t now_ms() {
    return lv_tick_get();
}

} // namespace

struct PrinterDashboardOverlay::Entry {
    std::string id;
    std::string name;
    std::string picture;
    std::unique_ptr<PrinterPeek> peek;
    TileState state = TileState::Connecting;
    /// A camera frame is showing in this entry's tile.
    bool has_frame = false;
    /// When the printer last answered (epoch seconds), and whether it has this session.
    double last_seen = 0.0;
    bool answered = false;
    /// lv_tick time before which a camera that gave up is not started again.
    uint32_t camera_retry_at = 0;
#if HELIX_HAS_CAMERA
    std::unique_ptr<CameraView> camera;
#endif
};

void set_printer_peek_factory(PrinterPeekFactory factory) {
    s_peek_factory = std::move(factory);
}

PrinterDashboardOverlay& get_printer_dashboard_overlay() {
    return lazy_global<PrinterDashboardOverlay>("PrinterDashboardOverlay");
}

void open_printer_dashboard() {
    auto& overlay = get_printer_dashboard_overlay();
    overlay.init_subjects();
    overlay.show(lv_screen_active());
}

PrinterDashboardOverlay::PrinterDashboardOverlay() = default;

PrinterDashboardOverlay::~PrinterDashboardOverlay() {
    stop_watching();
    if (lv_is_initialized() && are_subjects_initialized()) {
        for (IndexedSubjectPool* pool : s_pools) {
            pool->reclaim();
        }
        s_detail_level.reset();
        s_view.reset();
    }
}

// =============================================================================
// Subjects and callbacks
// =============================================================================

void PrinterDashboardOverlay::init_subjects() {
    if (are_subjects_initialized()) {
        return;
    }
    init_subjects_guarded([]() {
        s_detail_level.init_int(0);
        lv_xml_register_subject(nullptr, "dash_detail", s_detail_level.get());
        const int view = Config::get_instance()->get<int>(kViewConfigPath, kViewTiles);
        s_view.init_int(view == kViewRows ? kViewRows : kViewTiles);
        lv_xml_register_subject(nullptr, "dash_view", s_view.get());
    });
}

void PrinterDashboardOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_dashboard_tile_clicked",
         [](lv_event_t* e) {
             if (auto slot = event_user_int(e)) {
                 get_printer_dashboard_overlay().handle_tile_clicked(*slot);
             }
         }},
        {"on_dashboard_view_toggled",
         [](lv_event_t*) { get_printer_dashboard_overlay().handle_view_toggled(); }},
        {"on_dashboard_manage_clicked",
         [](lv_event_t*) { get_printer_dashboard_overlay().handle_manage_clicked(); }},
    });
}

// =============================================================================
// Lifecycle
// =============================================================================

void PrinterDashboardOverlay::on_activate() {
    OverlayBase::on_activate();
    start_watching();
    populate_cells();
    refresh();
    tick_timer_.reset(lv_timer_create(
        [](lv_timer_t* t) {
            static_cast<PrinterDashboardOverlay*>(lv_timer_get_user_data(t))->tick();
        },
        1000, this));
}

void PrinterDashboardOverlay::on_deactivating(DeactivateReason reason) {
    (void)reason;
    tick_timer_.reset();
    stop_watching();
}

void PrinterDashboardOverlay::on_ui_destroyed() {
    tile_w_ = 0;
    tile_h_ = 0;
}

void PrinterDashboardOverlay::start_watching() {
    stop_watching();
    auto* cfg = Config::get_instance();
    const auto ids = cfg->get_printer_ids();
    const uint32_t now = now_ms();
    const int screen_w = printer_images::current_screen_width();
    for (size_t i = 0; i < ids.size(); ++i) {
        auto entry = std::make_unique<Entry>();
        entry->id = ids[i];
        entry->name = cfg->get_printer_display_name(ids[i], ids[i]);
        entry->picture =
            PrinterImageManager::instance().get_image_path_for_printer(ids[i], screen_w);
        entry->last_seen = cfg->get<double>(last_seen_path(ids[i]), 0.0);
        auto on_changed = [this]() { refresh(); };
        entry->peek =
            s_peek_factory ? s_peek_factory(ids[i], static_cast<int>(i), on_changed) : nullptr;
        if (!entry->peek) {
            entry->peek =
                std::make_unique<PrinterPeek>(PeerTarget{ids[i], "", ""}, nullptr, on_changed);
        }
        entry->peek->start(now);
        entries_.push_back(std::move(entry));
    }
    order_.clear();
    for (size_t i = 0; i < entries_.size(); ++i) {
        order_.push_back(i);
    }
    spdlog::info("[{}] Watching {} printers", get_name(), entries_.size());
}

void PrinterDashboardOverlay::stop_watching() {
    bool seen = false;
    for (size_t i = 0; i < entries_.size(); ++i) {
        stop_camera(i);
        if (entries_[i]->answered) {
            remember_last_seen(*entries_[i], false);
            seen = true;
        }
    }
    if (seen) {
        Config::get_instance()->save();
    }
    entries_.clear();
    order_.clear();
}

void PrinterDashboardOverlay::remember_last_seen(Entry& entry, bool save) {
    auto* cfg = Config::get_instance();
    cfg->set<double>(last_seen_path(entry.id), entry.last_seen);
    entry.answered = false;
    if (save) {
        cfg->save();
    }
}

// =============================================================================
// Cells
// =============================================================================

lv_obj_t* PrinterDashboardOverlay::grid() const {
    return overlay_root_ ? lv_obj_find_by_name(overlay_root_, "dash_grid") : nullptr;
}

bool PrinterDashboardOverlay::tiles_view() const {
    return lv_subject_get_int(s_view.get()) == kViewTiles;
}

void PrinterDashboardOverlay::populate_cells() {
    lv_obj_t* container = grid();
    if (!container) {
        return;
    }
    for (size_t i = 0; i < entries_.size(); ++i) {
        stop_camera(i);
    }
    helix::ui::safe_clean_children(container);
    for (IndexedSubjectPool* pool : s_pools) {
        pool->ensure_size(entries_.size());
    }
    const char* component = tiles_view() ? "dashboard_tile" : "dashboard_row";
    for (size_t slot = 0; slot < entries_.size(); ++slot) {
        const std::string index = std::to_string(slot);
        const char* attrs[] = {"index", index.c_str(), nullptr};
        if (!lv_xml_create(container, component, attrs)) {
            spdlog::warn("[{}] Failed to create {} {}", get_name(), component, slot);
        }
    }
    // DECLARATIVE_OK: tile sizes follow the grid's measured box (fit_dashboard_grid).
    lv_obj_remove_event_cb(container, on_grid_size_changed);
    lv_obj_add_event_cb(container, on_grid_size_changed, LV_EVENT_SIZE_CHANGED, this);
    tile_w_ = 0;
    tile_h_ = 0;
    layout_cells();
}

void PrinterDashboardOverlay::on_grid_size_changed(lv_event_t* e) {
    static_cast<PrinterDashboardOverlay*>(lv_event_get_user_data(e))->layout_cells();
}

void PrinterDashboardOverlay::layout_cells() {
    lv_obj_t* container = grid();
    if (!container || !tiles_view() || entries_.empty()) {
        return;
    }
    lv_obj_update_layout(container);
    const int box_w = lv_obj_get_content_width(container);
    const int box_h = lv_obj_get_content_height(container);
    const int gap = lv_obj_get_style_pad_column(container, LV_PART_MAIN);
    const int min_w = theme_manager_get_spacing("dashboard_tile_min_width");
    const int min_h = theme_manager_get_spacing("dashboard_tile_min_height");
    const dashboard::DashboardGrid fit = dashboard::fit_dashboard_grid(
        static_cast<int>(entries_.size()), box_w, box_h, gap, min_w, min_h);
    const int w = fit.use_rows ? std::min(box_w, min_w) : fit.tile_w;
    const int h = fit.use_rows ? min_h : fit.tile_h;
    if (w <= 0 || h <= 0 || (w == tile_w_ && h == tile_h_)) {
        return;
    }
    tile_w_ = w;
    tile_h_ = h;
    // This runs from the grid's own SIZE_CHANGED: only a real change is written.
    const uint32_t count = lv_obj_get_child_count(container);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t* cell = lv_obj_get_child(container, static_cast<int32_t>(i));
        lv_obj_set_size(cell, w, h);
    }
    const int line_h = theme_manager_get_font_height(theme_manager_get_font("font_body"));
    lv_subject_set_int(s_detail_level.get(),
                       static_cast<int>(dashboard::detail_for_tile(w, h, line_h)));
    spdlog::debug("[{}] {} tiles in {}x{}: {} cols of {}x{}", get_name(), entries_.size(), box_w,
                  box_h, fit.cols, w, h);
}

// =============================================================================
// Data
// =============================================================================

void PrinterDashboardOverlay::refresh() {
    if (entries_.empty() || s_name.size() < entries_.size()) {
        return;
    }
    std::vector<TileState> states;
    states.reserve(entries_.size());
    const double now_s = static_cast<double>(std::time(nullptr));
    for (auto& entry : entries_) {
        const TileState before = entry->state;
        entry->state = dashboard::classify(entry->peek->status());
        states.push_back(entry->state);
        if (entry->peek->status().reach == dashboard::Reach::Online) {
            entry->answered = true;
            entry->last_seen = now_s;
        } else if (entry->state == TileState::Offline && before != TileState::Offline &&
                   entry->answered) {
            remember_last_seen(*entry, true);
        }
    }
    std::vector<size_t> order = dashboard::tile_order(states);
    if (order != order_) {
        // Slots now show other entries: clear every frame, and each camera paints its new slot.
        for (size_t slot = 0; slot < order_.size(); ++slot) {
            if (lv_obj_t* image = camera_image_for(order_[slot])) {
                lv_image_set_src(image, nullptr);
            }
        }
        for (auto& entry : entries_) {
            entry->has_frame = false;
        }
        order_ = std::move(order);
    }

    const std::string active_id = Config::get_instance()->get_active_printer_id();
    for (size_t slot = 0; slot < order_.size(); ++slot) {
        const Entry& entry = *entries_[order_[slot]];
        const dashboard::TileText text = dashboard::tile_text(
            entry.peek->status(), entry.state, entry.peek->time_left_s(), now_s, entry.last_seen);
        set_string_if_changed(s_name, slot, entry.name);
        set_string_if_changed(s_picture, slot, entry.picture);
        set_int_if_changed(s_state, slot, static_cast<int>(entry.state));
        set_string_if_changed(s_headline, slot, text.headline);
        set_string_if_changed(s_detail, slot, text.detail);
        set_string_if_changed(s_extra, slot, text.extra);
        set_int_if_changed(s_progress, slot, text.progress);
        set_int_if_changed(s_active, slot, entry.id == active_id ? 1 : 0);
        set_int_if_changed(s_camera, slot, entry.has_frame ? 1 : 0);
    }
}

void PrinterDashboardOverlay::tick() {
    const uint32_t now = now_ms();
    for (auto& entry : entries_) {
        entry->peek->poll(now);
    }
    refresh();
    update_cameras();
}

// =============================================================================
// Cameras
// =============================================================================

int PrinterDashboardOverlay::slot_of(size_t entry_index) const {
    for (size_t slot = 0; slot < order_.size(); ++slot) {
        if (order_[slot] == entry_index) {
            return static_cast<int>(slot);
        }
    }
    return -1;
}

lv_obj_t* PrinterDashboardOverlay::camera_image_for(size_t entry_index) const {
    lv_obj_t* container = grid();
    const int slot = slot_of(entry_index);
    if (!container || slot < 0 || !tiles_view() ||
        static_cast<uint32_t>(slot) >= lv_obj_get_child_count(container)) {
        return nullptr;
    }
    return lv_obj_find_by_name(lv_obj_get_child(container, slot), "tile_camera");
}

void PrinterDashboardOverlay::stop_camera(size_t entry_index) {
    Entry& entry = *entries_[entry_index];
#if HELIX_HAS_CAMERA
    if (entry.camera && entry.camera->has_stream()) {
        entry.camera->stop({camera_image_for(entry_index)});
    }
#endif
    entry.has_frame = false;
}

void PrinterDashboardOverlay::update_cameras() {
#if HELIX_HAS_CAMERA
    lv_obj_t* container = grid();
    if (!container) {
        return;
    }
    lv_area_t box;
    lv_obj_get_coords(container, &box);
    for (size_t i = 0; i < entries_.size(); ++i) {
        Entry& entry = *entries_[i];
        lv_obj_t* image = camera_image_for(i);
        bool want = image && entry.peek->camera().has_value() &&
                    entry.peek->status().reach == dashboard::Reach::Online;
        if (want) {
            lv_area_t tile;
            lv_obj_get_coords(lv_obj_get_parent(image), &tile);
            want = tile.x1 <= box.x2 && box.x1 <= tile.x2 && tile.y1 <= box.y2 && box.y1 <= tile.y2;
        }
        if (!want) {
            if (entry.camera && entry.camera->has_stream()) {
                stop_camera(i);
                refresh();
            }
            continue;
        }
        if (entry.camera && entry.camera->is_running()) {
            continue;
        }
        const uint32_t now = now_ms();
        if (entry.camera && entry.camera->has_stream()) {
            // Its worker gave up (no answer, a refused stream): wait before asking again.
            stop_camera(i);
            refresh();
            entry.camera_retry_at = now + kCameraRetryMs;
            continue;
        }
        if (static_cast<int32_t>(now - entry.camera_retry_at) < 0) {
            continue;
        }
        if (!entry.camera) {
            entry.camera = std::make_unique<CameraView>();
        }
        CameraView* view = entry.camera.get();
        view->on_preempted([this, i]() {
            if (i < entries_.size()) {
                stop_camera(i);
            }
        });
        view->on_display_sleep([view](bool sleeping) {
            view->set_max_fps(sleeping ? 0 : std::min(view->target_fps(), kTileMaxFps));
        });
        const bool started = view->start_feed(
            *entry.peek->camera(), nlohmann::json::object(), {image},
            [this, i](lv_draw_buf_t* frame) {
                lv_obj_t* target = camera_image_for(i);
                if (!target || i >= entries_.size()) {
                    return;
                }
                lv_image_set_src(target, frame);
                if (!entries_[i]->has_frame) {
                    entries_[i]->has_frame = true;
                    refresh();
                }
            },
            [](const std::string&) {}, tile_w_, tile_h_);
        if (started) {
            view->set_max_fps(std::min(view->target_fps(), kTileMaxFps));
        }
    }
#endif
}

// =============================================================================
// Actions
// =============================================================================

void PrinterDashboardOverlay::handle_tile_clicked(int slot) {
    if (slot < 0 || static_cast<size_t>(slot) >= order_.size()) {
        return;
    }
    const std::string id = entries_[order_[static_cast<size_t>(slot)]]->id;
    auto* cfg = Config::get_instance();
    if (id == cfg->get_active_printer_id() &&
        get_printer_state().network_state().connection_live()) {
        helix::nav::go_back();
        return;
    }
    spdlog::info("[{}] Switching to printer '{}'", get_name(), id);
    drop_held_connection_failed();
    // Deferred: this runs inside the tile's click, and the switch tears the UI down.
    queue_update("PrinterDashboardOverlay::handle_tile_clicked", [id]() {
        helix::nav::go_back();
        queue_update("PrinterDashboardOverlay::switch",
                     [id]() { NavigationManager::instance().trigger_printer_switch(id); });
    });
}

void PrinterDashboardOverlay::handle_view_toggled() {
    const int view = tiles_view() ? kViewRows : kViewTiles;
    lv_subject_set_int(s_view.get(), view);
    auto* cfg = Config::get_instance();
    cfg->set<int>(kViewConfigPath, view);
    cfg->save();
    // Deferred: the toggle's own button is not a cell, but the clean runs layout.
    queue_update("PrinterDashboardOverlay::handle_view_toggled", []() {
        auto& self = get_printer_dashboard_overlay();
        self.populate_cells();
        self.refresh();
    });
}

void PrinterDashboardOverlay::handle_manage_clicked() {
    get_printer_list_overlay().show(lv_screen_active());
}

} // namespace helix::ui
