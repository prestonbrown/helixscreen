// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_ams_overview.h"

#include "ui_ams_context_menu.h"
#include "ui_ams_detail.h"
#include "ui_ams_detail_labels.h"
#include "ui_ams_environment_overlay.h"
#include "ui_ams_lane_bar.h"
#include "ui_ams_sidebar.h"
#include "ui_ams_slot.h"
#include "ui_ams_slot_layout.h"
#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_external_spool_menu.h"
#include "ui_filament_path_canvas.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_overlay_qr_scanner.h"
#include "ui_panel_ams.h"
#include "ui_panel_common.h"
#include "ui_side_band.h"
#include "ui_spool_canvas.h"
#include "ui_spool_canvas_internal.h"
#include "ui_system_path_canvas.h"
#include "ui_unit_art.h"
#include "ui_utils.h"
#include "ui_widget_ref.h"

#include "ams_backend.h"
#include "ams_dryer.h"
#include "ams_state.h"
#include "ams_types.h"
#include "ams_unit_pages.h"
#include "app_globals.h"
#include "color_utils.h"
#include "core/data_root_resolver.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "memory_monitor.h"
#include "overlay_base.h"
#include "printer_detector.h"
#include "settings_manager.h"
#include "system/crash_handler.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

using namespace helix;

// Layout Constants

/// Zoom animation duration (ms) for detail view transitions
static constexpr uint32_t kDetailZoomDurationMs = 200;

/// Zoom animation start scale (25% = 64/256)
static constexpr int32_t kDetailZoomScaleMin = 64;

/// Zoom animation end scale (100% = 256/256)
static constexpr int32_t kDetailZoomScaleMax = 256;

// Global instance pointer for XML callback access (used by back button and animation callbacks)
static std::atomic<AmsOverviewPanel*> g_overview_panel_instance{nullptr};

// Construction

AmsOverviewPanel::AmsOverviewPanel(PrinterState& printer_state, IMoonrakerAPI* api)
    : PanelBase(printer_state, api) {
    spdlog::debug("[AMS Overview] Constructed");
}

// PanelBase Interface

void AmsOverviewPanel::init_subjects() {
    init_subjects_guarded([this]() {
        // AmsState handles all subject registration centrally.
        // Overview panel reuses existing AMS subjects (slots_version, etc.)
        AmsState::instance().init_subjects(true);

        // Observe slots_version to auto-refresh when slot data changes. In the unit view the
        // per-slot observers drive the visual state (color, pulse, highlight); what the view
        // has to react to is a change in which pages exist or what a page shows. In the
        // overview it is the unit cards that refresh.
        using helix::ui::observe;
        slots_version_observer_ = observe<int>(
            AmsState::instance().get_slots_version_subject(), this,
            [](AmsOverviewPanel* self, int) {
                self->on_state_changed("AmsOverviewPanel::refresh_units");
            },
            AmsState::instance().get_subjects_lifetime());

        // Observe current_slot to reactively update lane highlights when the active
        // slot changes (e.g., slot selected without load/unload).
        current_slot_observer_ = observe<int>(
            AmsState::instance().get_current_slot_subject(), this,
            [](AmsOverviewPanel* self, int) {
                self->on_state_changed("AmsOverviewPanel::refresh_units/slot");
            },
            AmsState::instance().get_subjects_lifetime());

        // Which units' dryers run decides the drying glyph on the hub's off-page stubs.
        dryer_version_observer_ = observe<int>(
            AmsState::instance().get_units_dryer_version_subject(), this,
            [](AmsOverviewPanel* self, int) {
                if (self->open_ && self->panel_ && self->unit_view_active_)
                    self->request_pages_sync();
            },
            AmsState::instance().get_subjects_lifetime());

        // A lane the unit moves on its own streams on the unit view's path, with no
        // operation running and nothing else in the slots changing.
        const auto unit_view_path = [](AmsOverviewPanel* self, int) {
            if (self->open_ && self->panel_ && self->unit_view_active_)
                self->request_pages_sync();
        };
        lane_motion_observer_ =
            observe<int>(AmsState::instance().get_path_lane_motion_subject(), this, unit_view_path,
                         AmsState::instance().get_subjects_lifetime());
        // A bowden move's progress advances the tip with no other subject moving.
        bowden_progress_observer_ =
            observe<int>(AmsState::instance().get_path_bowden_progress_subject(), this,
                         unit_view_path, AmsState::instance().get_subjects_lifetime());

        // The dots are built from this count; their pitch follows it.
        page_count_observer_ = observe<int>(
            AmsState::instance().get_ams_page_count_subject(), this,
            [](AmsOverviewPanel* self, int) { self->layout_page_dots(); },
            AmsState::instance().get_subjects_lifetime());

        // Observe external spool color changes to reactively update bypass display.
        // NOTE: set_external_spool_info() calls lv_subject_set_int() directly (not via
        // queue_update) which is safe because all current callers are on the LVGL thread.
        // If callers from background threads are added, those must use queue_update().
        external_spool_observer_ = observe<int>(
            AmsState::instance().get_external_spool_color_subject(), this,
            [](AmsOverviewPanel* self, int /*color_int*/) {
                // Delegate to existing refresh helper which reads full spool info
                self->refresh_bypass_display();
            },
            AmsState::instance().get_subjects_lifetime());

        // Engaging bypass changes no slot, so neither the path refresh nor the
        // external-spool observer above fires for it. The ring needs its own.
        bypass_active_observer_ = observe<int>(
            AmsState::instance().get_bypass_active_subject(), this,
            [](AmsOverviewPanel* self, int /*active*/) { self->refresh_bypass_display(); },
            AmsState::instance().get_subjects_lifetime());

        // Under bypass the slot stays -2 while the toolhead sensor fills or empties.
        filament_loaded_observer_ = observe<int>(
            AmsState::instance().get_filament_loaded_subject(), this,
            [](AmsOverviewPanel* self, int /*loaded*/) { self->refresh_bypass_display(); },
            AmsState::instance().get_subjects_lifetime());

        // On a virtual bypass the setting alone decides whether the node is on the path, and
        // the Device Operations toggle changes nothing the backend publishes.
        always_show_bypass_observer_ = observe<int>(
            SettingsManager::instance().subject_ams_always_show_bypass_spool(), this,
            [](AmsOverviewPanel* self, int /*shown*/) {
                self->on_state_changed("always_show_bypass");
                self->refresh_bypass_display();
            },
            SettingsManager::instance().get_subjects_lifetime());
    });
}

void AmsOverviewPanel::on_state_changed(const char* tag) {
    if (!open_ || !panel_)
        return;
    if (unit_view_active_) {
        request_pages_sync();
        return;
    }
    // Defer rebuild (#80) AND use safe_clean_children in refresh_units callees (#776):
    // object_lifetime_.defer moves work off the observer callback's stack, and
    // safe_clean_children schedules child deletion via lv_obj_delete_async so sync
    // lv_obj_clean() can't corrupt LVGL's event linked list.
    if (!units_rebuild_pending_) {
        units_rebuild_pending_ = true;
        object_lifetime_.defer(tag, [this]() {
            units_rebuild_pending_ = false;
            if (panel_ && cards_row_ && !unit_view_active_)
                refresh_units();
        });
    }
}

void AmsOverviewPanel::request_pages_sync() {
    // slots_version, current_slot and the dryer version often move inside one backend sync;
    // one deferred pass shows the state they settle on.
    if (pages_sync_pending_)
        return;
    pages_sync_pending_ = true;
    object_lifetime_.defer("AmsOverviewPanel::sync_pages", [this]() {
        pages_sync_pending_ = false;
        if (open_ && panel_ && unit_view_active_)
            sync_pages(/*reopen=*/false);
    });
}

void AmsOverviewPanel::setup(lv_obj_t* panel, lv_obj_t* parent_screen) {
    PanelBase::setup(panel, parent_screen);

    if (!panel_) {
        spdlog::error("[{}] NULL panel", get_name());
        return;
    }

    spdlog::debug("[{}] Setting up...", get_name());

    // Standard overlay panel setup (header bar, responsive padding)
    ui_overlay_panel_setup_standard(panel_, parent_screen_, "overlay_header", "overview_content");

    cards_row_ = helix::ui::find_required(panel_, "unit_cards_row", get_name());
    if (!cards_row_) {
        return;
    }
    lv_obj_add_event_cb(cards_row_, &AmsOverviewPanel::on_cards_row_resized, LV_EVENT_SIZE_CHANGED,
                        this);
    lv_obj_add_event_cb(cards_row_, &AmsOverviewPanel::on_cards_row_scrolled, LV_EVENT_SCROLL,
                        this);

    // Find system path area and create path canvas widget
    system_path_area_ = helix::ui::find_required(panel_, "system_path_area", get_name());
    if (system_path_area_) {
        system_path_ = ui_system_path_canvas_create(system_path_area_);
        if (system_path_) {
            lv_obj_set_size(system_path_, LV_PCT(100), LV_PCT(100));
            spdlog::debug("[{}] Created system path canvas", get_name());

            bypass_widgets_ = helix::ui::bypass_spool_create(
                system_path_area_, &AmsOverviewPanel::on_bypass_spool_clicked, this);
            // SIZE_CHANGED only — listening to DRAW events would invalidate
            // during render and trip lv_inv_area assertions in LVGL 9.
            lv_obj_add_event_cb(system_path_, &AmsOverviewPanel::on_system_path_size_changed,
                                LV_EVENT_SIZE_CHANGED, this);
            helix::ui::ui_system_path_canvas_set_parked_chip_callback(
                system_path_, &AmsOverviewPanel::on_parked_chip, this);
        }
    }

    // Find the unit view's widgets
    detail_container_ = helix::ui::find_required(panel_, "unit_detail_container", get_name());
    lv_obj_t* detail_unit = helix::ui::find_required(panel_, "detail_unit_detail", get_name());
    detail_widgets_ = ams_detail_find_widgets(detail_unit);
    detail_path_canvas_ = helix::ui::find_required(panel_, "detail_path_canvas", get_name());
    path_container_ = helix::ui::find_required(panel_, "detail_path_container", get_name());
    prev_button_ = helix::ui::find_required(panel_, "page_prev_button", get_name());
    next_button_ = helix::ui::find_required(panel_, "page_next_button", get_name());
    page_dots_ = helix::ui::find_required(panel_, "page_dots", get_name());

    if (detail_container_) {
        // A horizontal swipe anywhere over the unit pages it; gestures have no declarative
        // form. Only the unit view listens, so a swipe over the overview pages nothing.
        lv_obj_add_event_cb(detail_container_, &AmsOverviewPanel::on_unit_view_gesture,
                            LV_EVENT_GESTURE, this);
    }
    if (detail_path_canvas_) {
        // The arrows follow the hub box, and the bypass spool follows the merge point:
        // both are measured from the canvas, so both wait for its size.
        // SIZE_CHANGED only — listening to DRAW events would invalidate during render
        // and trip lv_inv_area assertions in LVGL 9.
        lv_obj_add_event_cb(detail_path_canvas_, &AmsOverviewPanel::on_path_layout_changed,
                            LV_EVENT_SIZE_CHANGED, this);
        // The "+N units" chips beside the hub page to the units they count.
        ui_filament_path_canvas_set_offpage_callback(detail_path_canvas_,
                                                     &AmsOverviewPanel::on_offpage_chip, this);
    }
    lane_row_ = detail_widgets_.slot_grid ? lv_obj_get_parent(detail_widgets_.slot_grid) : nullptr;
    if (lane_row_) {
        // DECLARATIVE_OK: LV_EVENT_SCROLL has no declarative equivalent; the path follows the lanes
        lv_obj_add_event_cb(lane_row_, &AmsOverviewPanel::on_lane_row_scrolled, LV_EVENT_SCROLL,
                            this);
    }
    if (page_dots_) {
        lv_obj_add_event_cb(page_dots_, &AmsOverviewPanel::on_page_dots_resized,
                            LV_EVENT_SIZE_CHANGED, this);
        // DECLARATIVE_OK: re-measures the dots when one is added or removed (layout response)
        lv_obj_add_event_cb(page_dots_, &AmsOverviewPanel::on_page_dots_resized,
                            LV_EVENT_CHILD_CHANGED, this);
    }
    if (path_container_) {
        page_bypass_widgets_ = helix::ui::bypass_spool_create(
            path_container_, &AmsOverviewPanel::on_bypass_spool_clicked, this);
    }

    // Store global instance for callback access (back button + animation callbacks)
    g_overview_panel_instance.store(this);

    sidebar_ = helix::ui::AmsOperationSidebar::attach(printer_state_, panel_);

    // Initial population from backend state
    refresh_units();

    spdlog::debug("[{}] Setup complete!", get_name());
}

void AmsOverviewPanel::on_activate() {
    // Reset coalescing flag to prevent stale state from a previous deactivation
    units_rebuild_pending_ = false;
    pages_sync_pending_ = false;

    spdlog::debug("[{}] Activated - syncing from backend", get_name());

    const bool opening = !open_;
    open_ = true;
    if (!sidebar_) {
        sidebar_ = helix::ui::AmsOperationSidebar::attach(printer_state_, panel_);
    }

    AmsState::instance().sync_from_backend();

    // The closed panel's card observers skipped every change; rebuild once.
    if (opening && cards_row_ && !unit_view_active_) {
        refresh_units();
    }

    if (sidebar_)
        sidebar_->sync_from_state();

    // Coming back from an overlay keeps the page it was on.
    if (unit_view_active_) {
        sync_pages(/*reopen=*/false);
    }
}

void AmsOverviewPanel::run_close() {
    if (auto* p = helix::lazy_global_if_exists<AmsOverviewPanel>()) {
        p->on_closed();
    }
    helix::ui::release_closed_ams_trees();
}

void AmsOverviewPanel::on_closed() {
    // A close callback can run after a reopen has already pushed the panel again.
    // Its own callback was consumed by that run, so arm the next close again.
    if (helix::nav::is_open(panel_)) {
        helix::nav::on_close(panel_, &AmsOverviewPanel::run_close);
        return;
    }
    open_ = false;
    // The tree left the navigation stack: a side band waiting for it may take it.
    helix::ui::SideBand::notify_released(helix::ui::SideBandContent::Ams);
    sidebar_.reset();
    // The next open starts at the overview.
    return_to_overview();
    if (detail_path_canvas_) {
        helix::ui::filament_path_canvas_release_buffer(detail_path_canvas_);
    }
}

bool AmsOverviewPanel::rebuild_safe() const {
    return !helix::nav::is_open(panel_) && !(context_menu_ && context_menu_->is_visible());
}

bool AmsOverviewPanel::rebuild() {
    // A queued open the teardown's drain runs shows the tree again: it stays.
    return panel_ && helix::ui::drop_hidden_overview_ui();
}

void AmsOverviewPanel::on_deactivating(DeactivateReason) {
    spdlog::debug("[{}] Deactivated", get_name());

    // Dismiss context menu if open
    if (context_menu_ && context_menu_->is_visible()) {
        context_menu_->hide();
    }
}

// Event Handling

void AmsOverviewPanel::on_detail_slot_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[AMS Overview] on_detail_slot_clicked");

    auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e));
    if (!self) {
        return;
    }

    // Use current_target (widget callback was registered on) not target (originally clicked child)
    lv_obj_t* slot = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    auto global_index = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(slot)));
    self->handle_detail_slot_tap(global_index);

    LVGL_SAFE_EVENT_CB_END();
}

// Unit view (one unit per page)

namespace {

/// What makes two page lists the same screen: the same units in the same order, grouped the
/// same way. The drying flags are not part of it; they only repaint the stubs.
bool same_page_structure(const std::vector<helix::ui::UnitPage>& a,
                         const std::vector<std::string>& units_a,
                         const std::vector<helix::ui::UnitPage>& b,
                         const std::vector<std::string>& units_b) {
    if (units_a != units_b || a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].group != b[i].group || a[i].same_hub_before != b[i].same_hub_before ||
            a[i].same_hub_after != b[i].same_hub_after)
            return false;
    }
    return true;
}

} // namespace

void AmsOverviewPanel::sync_pages(bool reopen, int focus_unit) {
    if (!panel_ || !unit_view_active_)
        return;
    ++pages_refreshes_;

    auto* backend = AmsState::instance().get_backend();
    if (!backend) {
        show_overview();
        return;
    }

    const auto snapshot = AmsState::instance().system_info();
    const AmsSystemInfo& info = *snapshot;
    // The pages run in the order the overview's cards stand in.
    auto pages = helix::ui::build_unit_pages(
        info,
        [&](int pos) {
            const DryerInfo dryer = helix::dryer_info(*backend, info.units[pos].unit_index);
            return dryer.supported && dryer.active;
        },
        ams_draw::compute_system_tool_layout(info, backend).display_order);
    if (pages.empty()) {
        show_overview();
        return;
    }
    std::vector<std::string> units;
    units.reserve(pages.size());
    for (const auto& p : pages)
        units.push_back(helix::ams_unit_identity(info.units[p.unit_index]));

    int target = focus_unit >= 0 ? helix::ui::page_of_unit(pages, focus_unit) : -1;
    if (target < 0 && reopen) {
        target = helix::ui::initial_unit_page(pages, info);
    } else if (target < 0) {
        // The unit on screen stays on screen while it still has a page; otherwise the page
        // number holds, clamped into the pages that remain.
        for (size_t i = 0; i < units.size(); ++i) {
            if (units[i] == shown_unit_key_)
                target = static_cast<int>(i);
        }
        if (target < 0)
            target = std::clamp(page_, 0, static_cast<int>(pages.size()) - 1);
    }

    const bool restructured = !same_page_structure(pages_, page_units_, pages, units);
    const bool moved = target != page_;
    pages_ = std::move(pages);
    page_units_ = std::move(units);
    page_ = target;

    const bool new_unit = page_units_[page_] != shown_unit_key_;
    if (reopen || restructured || moved || new_unit) {
        spdlog::debug("[{}] Pages {} (page {}, {} units)", get_name(),
                      reopen ? "opened" : "changed", page_, pages_.size());
    }
    // An open lays the spool box out again: it was last measured at whatever size the panel
    // had when it was hidden.
    show_current_page(info, /*relayout=*/reopen);
}

void AmsOverviewPanel::show_current_page(const AmsSystemInfo& info, bool relayout) {
    if (!panel_ || page_ < 0 || page_ >= static_cast<int>(pages_.size()))
        return;

    const helix::ui::UnitPage& page = pages_[page_];
    if (page.unit_index < 0 || page.unit_index >= static_cast<int>(info.units.size()))
        return;
    const AmsUnit& unit = info.units[page.unit_index];

    const std::string key = helix::ams_unit_identity(unit);
    const bool new_unit = key != shown_unit_key_;
    shown_unit_key_ = key;
    shown_unit_pos_ = page.unit_index;

    auto& ams = AmsState::instance();
    ams.set_unit_page(static_cast<int>(pages_.size()), page_);
    // The unit's own number, not its position: that is what the viewed-unit flag and the
    // environment mirror are keyed on.
    ams.set_viewed_unit(unit.unit_index);
    const helix::LogoArt logo = AmsState::get_unit_logo(unit, info);
    ams.set_unit_page_header(helix::ui::unit_display_name(unit, page.unit_index), logo.path,
                             logo.color);

    // A new drawing pick moves the spools, so it lays the page out again too.
    if (relayout || new_unit || detail_slot_count_ != std::min(unit.slot_count, kMaxDetailSlots) ||
        helix::ui::unit_art_effective_picks(info) != laid_out_drawings_ ||
        helix::ui::lane_labels_layout_key(info) != laid_out_lane_labels_) {
        create_detail_slots(info, page.unit_index);
    }
    helix::ui::ams_detail_sync_slot_states(detail_slot_widgets_, detail_slot_count_, info);

    if (detail_path_canvas_) {
        // Each unit's lanes converge into a hub sized for them, as on the single-unit panel.
        // The hub stays on the centered unit's center line, so paging changes only its width,
        // and only where the lane counts differ.
        ui_filament_path_canvas_set_offpage_units(detail_path_canvas_, page.same_hub_before,
                                                  page.drying_before, page.same_hub_after,
                                                  page.drying_after);
    }
    update_path_canvas(info);
    layout_paging_controls();
    scroll_current_dot_into_view();
}

void AmsOverviewPanel::step_page(int delta) {
    const int next = page_ + delta;
    if (!unit_view_active_ || page_ < 0 || next < 0 || next >= static_cast<int>(pages_.size()))
        return;
    page_ = next;
    auto* backend = AmsState::instance().get_backend();
    if (!backend)
        return;
    show_current_page(backend->get_system_info(), /*relayout=*/false);
}

void AmsOverviewPanel::on_parked_chip(int side, void* user_data) {
    auto* self = static_cast<AmsOverviewPanel*>(user_data);
    if (!self || !self->cards_row_)
        return;
    // One row's width toward the units past that edge; the row's snap settles
    // it on whole tiles.
    const int32_t step = lv_obj_get_content_width(self->cards_row_);
    lv_obj_scroll_by_bounded(self->cards_row_, side == 0 ? step : -step, 0, LV_ANIM_ON);
}

void AmsOverviewPanel::on_offpage_chip(int side, void* user_data) {
    auto* self = static_cast<AmsOverviewPanel*>(user_data);
    if (!self)
        return;
    if (side == 0)
        self->prev_page();
    else
        self->next_page();
}

bool AmsOverviewPanel::next_page() {
    const int before = page_;
    step_page(+1);
    return page_ != before;
}

bool AmsOverviewPanel::prev_page() {
    const int before = page_;
    step_page(-1);
    return page_ != before;
}

void AmsOverviewPanel::show_unit_view(int unit_index) {
    if (!panel_ || !detail_container_ || !cards_row_)
        return;

    // Cancel any in-flight zoom animations to prevent race conditions
    lv_anim_delete(detail_container_, nullptr);

    auto* backend = AmsState::instance().get_backend();
    if (!backend)
        return;

    AmsSystemInfo info = backend->get_system_info();
    if (unit_index < 0 || unit_index >= static_cast<int>(info.units.size()))
        return;

    // Capture clicked card's screen center BEFORE hiding overview elements
    // unit_cards_ is in display order, which is not unit order (create_unit_cards
    // sorts by nozzle), so find the card that names this unit rather than
    // indexing - indexing zoomed the wrong card open.
    lv_area_t card_coords = {};
    auto card_it =
        std::find_if(unit_cards_.begin(), unit_cards_.end(), [unit_index](const UnitCard& c) {
            return c.unit_index == unit_index && c.card != nullptr;
        });
    if (card_it != unit_cards_.end()) {
        lv_obj_update_layout(card_it->card);
        lv_obj_get_coords(card_it->card, &card_coords);
    }

    spdlog::info("[{}] Showing the page of unit {} ({})", get_name(), unit_index,
                 info.units[unit_index].name);

    // Swap visibility: the overview's elements hide, the unit view shows. Its widgets are
    // laid out before the page measures them.
    unit_view_active_ = true;
    AmsState::instance().set_unit_view_active(true);
    lv_obj_update_layout(detail_container_);
    sync_pages(/*reopen=*/true, unit_index);
    if (!unit_view_active_)
        return;

    // Zoom-in animation (scale + fade) — gated on animations setting
    if (DisplaySettingsManager::instance().get_animations_enabled()) {
        // Set transform pivot to the clicked card's center relative to detail container
        lv_obj_update_layout(detail_container_);
        lv_area_t detail_coords;
        lv_obj_get_coords(detail_container_, &detail_coords);
        int32_t pivot_x = (card_coords.x1 + card_coords.x2) / 2 - detail_coords.x1;
        int32_t pivot_y = (card_coords.y1 + card_coords.y2) / 2 - detail_coords.y1;
        lv_obj_set_style_transform_pivot_x(detail_container_, pivot_x, LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(detail_container_, pivot_y, LV_PART_MAIN);

        // Start small and transparent
        lv_obj_set_style_transform_scale(detail_container_, kDetailZoomScaleMin, LV_PART_MAIN);
        // DECLARATIVE_OK: the zoom animation's start frame
        lv_obj_set_style_opa(detail_container_, LV_OPA_TRANSP, LV_PART_MAIN);

        // Scale animation
        lv_anim_t scale_anim;
        lv_anim_init(&scale_anim);
        lv_anim_set_var(&scale_anim, detail_container_);
        lv_anim_set_values(&scale_anim, kDetailZoomScaleMin, kDetailZoomScaleMax);
        lv_anim_set_duration(&scale_anim, kDetailZoomDurationMs);
        lv_anim_set_path_cb(&scale_anim, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&scale_anim, [](void* obj, int32_t value) {
            lv_obj_set_style_transform_scale(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
        });
        lv_anim_start(&scale_anim);

        // Fade animation
        lv_anim_t fade_anim;
        lv_anim_init(&fade_anim);
        lv_anim_set_var(&fade_anim, detail_container_);
        lv_anim_set_values(&fade_anim, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_duration(&fade_anim, kDetailZoomDurationMs);
        lv_anim_set_path_cb(&fade_anim, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&fade_anim, [](void* obj, int32_t value) {
            lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
        });
        lv_anim_start(&fade_anim);
    } else {
        // No animation — ensure final state
        lv_obj_set_style_transform_scale(detail_container_, kDetailZoomScaleMax, LV_PART_MAIN);
        // DECLARATIVE_OK: the zoom animation's end frame, applied without the animation
        lv_obj_set_style_opa(detail_container_, LV_OPA_COVER, LV_PART_MAIN);
    }
}

void AmsOverviewPanel::show_overview() {
    if (!panel_ || !detail_container_ || !cards_row_)
        return;

    // Cancel any in-flight zoom animations to prevent race conditions
    lv_anim_delete(detail_container_, nullptr);

    // Dismiss context menu if open
    if (context_menu_ && context_menu_->is_visible()) {
        context_menu_->hide();
    }

    spdlog::info("[{}] Returning to overview mode", get_name());

    // The page no longer follows the backend from here on, even while the zoom-out plays.
    unit_view_active_ = false;
    AmsState::instance().set_viewed_unit(-1);

    if (DisplaySettingsManager::instance().get_animations_enabled()) {
        // Zoom-out animation: scale down + fade out, then swap visibility
        // Transform pivot is still set from the zoom-in (card center position)
        lv_anim_t scale_anim;
        lv_anim_init(&scale_anim);
        lv_anim_set_var(&scale_anim, detail_container_);
        lv_anim_set_values(&scale_anim, kDetailZoomScaleMax, kDetailZoomScaleMin);
        lv_anim_set_duration(&scale_anim, kDetailZoomDurationMs);
        lv_anim_set_path_cb(&scale_anim, lv_anim_path_ease_in);
        lv_anim_set_exec_cb(&scale_anim, [](void* obj, int32_t value) {
            lv_obj_set_style_transform_scale(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
        });
        // On complete: swap visibility and clean up
        lv_anim_set_completed_cb(&scale_anim, [](lv_anim_t* anim) {
            auto* container = static_cast<lv_obj_t*>(anim->var);
            // Reset transform properties for next use
            lv_obj_set_style_transform_scale(container, kDetailZoomScaleMax, LV_PART_MAIN);
            lv_obj_set_style_opa(container, LV_OPA_COVER, LV_PART_MAIN);

            // Show overview elements (use global instance since lambda has no 'this')
            AmsOverviewPanel* self = g_overview_panel_instance.load();
            if (self) {
                self->reset_to_overview();
            }
        });
        lv_anim_start(&scale_anim);

        // Fade animation
        lv_anim_t fade_anim;
        lv_anim_init(&fade_anim);
        lv_anim_set_var(&fade_anim, detail_container_);
        lv_anim_set_values(&fade_anim, LV_OPA_COVER, LV_OPA_TRANSP);
        lv_anim_set_duration(&fade_anim, kDetailZoomDurationMs);
        lv_anim_set_path_cb(&fade_anim, lv_anim_path_ease_in);
        lv_anim_set_exec_cb(&fade_anim, [](void* obj, int32_t value) {
            lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
        });
        lv_anim_start(&fade_anim);
    } else {
        // No animation — instant swap
        reset_to_overview();
    }
}

void AmsOverviewPanel::return_to_overview() {
    if (unit_view_active_) {
        reset_to_overview();
    }
}

void AmsOverviewPanel::reset_to_overview() {
    // Zoom-out has finished or is skipped; whatever else was in flight is moot.
    unit_view_active_ = false;
    if (detail_container_) {
        lv_obj_set_style_transform_scale(detail_container_, kDetailZoomScaleMax, LV_PART_MAIN);
        // DECLARATIVE_OK: undoes the zoom-out animation's last frame
        lv_obj_set_style_opa(detail_container_, LV_OPA_COVER, LV_PART_MAIN);
    }
    if (context_menu_ && context_menu_->is_visible()) {
        context_menu_->hide();
    }

    auto& ams = AmsState::instance();
    ams.set_viewed_unit(-1);
    ams.set_unit_view_active(false);
    ams.set_unit_page(0, 0);
    ams.set_unit_page_header("", nullptr);

    destroy_detail_slots();
    pages_.clear();
    page_units_.clear();
    page_ = -1;
    shown_unit_key_.clear();
    shown_unit_pos_ = -1;

    refresh_units();
}

void AmsOverviewPanel::create_detail_slots(const AmsSystemInfo& info, int unit_pos) {
    destroy_detail_slots();

    // The environment readout is keyed on the unit's own number.
    ams_detail_pre_show_env_indicator(detail_widgets_, info.units[unit_pos].unit_index);
    laid_out_drawings_ = helix::ui::unit_art_effective_picks(info);
    if (const std::string labels = helix::ui::lane_labels_layout_key(info);
        labels != laid_out_lane_labels_) {
        helix::ui::ams_detail_layout::forget_layout_memory();
        laid_out_lane_labels_ = labels;
    }

    auto result = ams_detail_create_slots(detail_widgets_, detail_slot_widgets_, kMaxDetailSlots,
                                          unit_pos, on_detail_slot_clicked, this);

    detail_slot_count_ = result.slot_count;

    ams_detail_update_labels(detail_widgets_, detail_slot_widgets_, result.slot_count,
                             result.layout);
    ams_detail_update_badges(detail_widgets_, detail_slot_widgets_, result.slot_count,
                             result.layout);
    lay_out_detail_slots(info, unit_pos, result.slot_count);
}

void AmsOverviewPanel::resize_detail_slots(const AmsSystemInfo& info, int unit_pos) {
    ams_detail_pre_show_env_indicator(detail_widgets_, info.units[unit_pos].unit_index);
    const auto result = helix::ui::ams_detail_resize_slots(detail_widgets_, detail_slot_widgets_,
                                                           detail_slot_count_, unit_pos);
    if (result.slot_count <= 0) {
        create_detail_slots(info, unit_pos);
        return;
    }
    lay_out_detail_slots(info, unit_pos, result.slot_count);
}

void AmsOverviewPanel::lay_out_detail_slots(const AmsSystemInfo& info, int unit_pos,
                                            int slot_count) {
    // A unit cut to fit its path keeps its slots: they take the smaller size in place.
    if (helix::ui::ams_detail_lay_out_unit(detail_widgets_, detail_slot_widgets_, slot_count,
                                           unit_pos, detail_path_canvas_, relayout_passes_,
                                           [&] { resize_detail_slots(info, unit_pos); }))
        return;

    spdlog::debug("[{}] Laid out {} detail slots via shared helpers", get_name(), slot_count);
}

void AmsOverviewPanel::destroy_detail_slots() {
    // The canvas lays its lanes out from this grid's slots; it gets the grid back once the next
    // unit's slots stand in it.
    if (detail_path_canvas_) {
        ui_filament_path_canvas_set_slot_grid(detail_path_canvas_, nullptr);
    }
    ams_detail_destroy_slots(detail_widgets_, detail_slot_widgets_, detail_slot_count_);
}

void AmsOverviewPanel::update_path_canvas(const AmsSystemInfo& info) {
    if (!detail_path_canvas_ || shown_unit_pos_ < 0)
        return;
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend)
        return;
    // The whole path: lanes, hub, buffer, toolhead and bypass, as AmsPanel draws it. A unit
    // the path set up this way shows too tall for it is laid out again at the size that fits.
    if (ams_detail_setup_path_canvas(detail_path_canvas_, detail_widgets_.slot_grid,
                                     shown_unit_pos_, backend, info) &&
        relayout_passes_ < kMaxRelayoutPasses &&
        shown_unit_pos_ < static_cast<int>(info.units.size())) {
        ++relayout_passes_;
        resize_detail_slots(info, shown_unit_pos_);
        helix::ui::ams_detail_sync_slot_states(detail_slot_widgets_, detail_slot_count_, info);
        update_path_canvas(info);
        --relayout_passes_;
        return;
    }
    refresh_page_bypass(helix::ui::bypass_node_visible_for(backend, info));
}

void AmsOverviewPanel::layout_paging_controls() {
    if (!path_container_ || !detail_path_canvas_ || !prev_button_ || !next_button_)
        return;

    lv_obj_update_layout(path_container_);
    const int32_t hit = lv_obj_get_width(prev_button_);
    const int32_t gap = theme_manager_get_spacing("space_xs");
    lv_area_t content;
    lv_obj_get_content_coords(path_container_, &content);
    lv_area_t canvas;
    lv_obj_get_coords(detail_path_canvas_, &canvas);

    // Level with the hub box, which only the canvas knows; the middle of the canvas until
    // it has drawn one. On a screen so narrow that the box leaves no room for an arrow
    // beside it, the arrows sit just below it instead, either side of the trunk.
    int32_t center_y = (canvas.y1 + canvas.y2) / 2;
    bool beside_hub = true;
    lv_area_t hub;
    if (ui_filament_path_canvas_get_hub_box(detail_path_canvas_, &hub)) {
        beside_hub = hub.x1 - canvas.x1 >= hit + gap && canvas.x2 - hub.x2 >= hit + gap;
        center_y = beside_hub ? (hub.y1 + hub.y2) / 2 : hub.y2 + gap + hit / 2;
    }
    // The canvas keeps its stubs and their labels clear of arrows standing at their level.
    ui_filament_path_canvas_set_edge_reserve(detail_path_canvas_, beside_hub ? hit + gap : 0,
                                             center_y - hit / 2, center_y + hit / 2);

    const int32_t y = center_y - hit / 2 - content.y1;
    lv_obj_set_pos(prev_button_, 0, y);
    lv_obj_set_pos(next_button_, lv_area_get_width(&content) - hit, y);
}

void AmsOverviewPanel::layout_page_dots() {
    if (!page_dots_)
        return;
    const int n = lv_subject_get_int(AmsState::instance().get_ams_page_count_subject());
    if (n < 2)
        return;

    // The nominal pitch, closing toward a floor of space_xxs between dots as pages are added
    // so the row keeps fitting. Past the floor the row stays at that pitch and scrolls to
    // keep the current page's dot in view.
    const int32_t dot = theme_manager_get_spacing("ams_page_dot_size");
    const int32_t nominal = theme_manager_get_spacing("space_sm");
    const int32_t floor_gap = theme_manager_get_spacing("space_xxs");
    const int32_t room = lv_obj_get_content_width(page_dots_) - n * dot;
    const int32_t gap = std::clamp(room / (n - 1), floor_gap, nominal);
    if (lv_obj_get_style_pad_column(page_dots_, LV_PART_MAIN) != gap)
        lv_obj_set_style_pad_column(page_dots_, gap, LV_PART_MAIN);
}

void AmsOverviewPanel::scroll_current_dot_into_view() {
    if (!page_dots_ || page_ < 0)
        return;
    if (lv_obj_t* dot = lv_obj_get_child(page_dots_, page_))
        lv_obj_scroll_to_view(dot, LV_ANIM_OFF);
}

void AmsOverviewPanel::on_unit_view_gesture(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[AMS Overview] on_unit_view_gesture");

    auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e));
    lv_indev_t* indev = lv_indev_active();
    if (!self || !indev)
        return;

    // Swipe left brings the next page, swipe right the previous; where that arrow is
    // hidden the swipe goes nowhere. The release that follows a swipe is not a tap, so the
    // spool it began on is not clicked.
    const lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir == LV_DIR_LEFT) {
        self->next_page();
        lv_indev_wait_release(indev);
    } else if (dir == LV_DIR_RIGHT) {
        self->prev_page();
        lv_indev_wait_release(indev);
    }

    LVGL_SAFE_EVENT_CB_END();
}

void AmsOverviewPanel::on_lane_row_scrolled(lv_event_t* e) {
    auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e));
    if (!self || !self->detail_path_canvas_)
        return;
    ui_filament_path_canvas_refresh(self->detail_path_canvas_);
    self->update_page_bypass_widgets_position();
}

void AmsOverviewPanel::on_path_layout_changed(lv_event_t* e) {
    if (auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e))) {
        self->layout_paging_controls();
        self->update_page_bypass_widgets_position();
    }
}

void AmsOverviewPanel::on_page_dots_resized(lv_event_t* e) {
    if (auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e))) {
        self->layout_page_dots();
        self->scroll_current_dot_into_view();
    }
}

// Cleanup

void AmsOverviewPanel::clear_panel_reference() {
    open_ = false;
    // Cancel animations and dismiss menus while widget pointers are still valid
    if (detail_container_) {
        lv_anim_delete(detail_container_, nullptr);
    }
    if (context_menu_) {
        context_menu_->hide();
    }

    // Destroy detail slot widgets BEFORE the parent tree deletion. A zoom-out animation
    // cancelled above never reaches its completion, so its slots would otherwise survive:
    // their DELETE handlers release() observers instead of properly removing them, leaving
    // dangling entries in AmsState subjects. Explicitly destroying them here ensures proper
    // cleanup.
    destroy_detail_slots();

    // Clear observer guards before clearing widget pointers
    slots_version_observer_.reset();
    current_slot_observer_.reset();
    external_spool_observer_.reset();
    bypass_active_observer_.reset();
    always_show_bypass_observer_.reset();
    dryer_version_observer_.reset();
    page_count_observer_.reset();
    lane_motion_observer_.reset();
    bowden_progress_observer_.reset();

    // Clean up sidebar before clearing panel references
    sidebar_.reset();

    // Clear global instance pointer
    g_overview_panel_instance.store(nullptr);

    detach_widget_hooks();
    system_path_ = nullptr;
    system_path_area_ = nullptr;
    panel_ = nullptr;
    parent_screen_ = nullptr;
    cards_row_ = nullptr;
    laid_out_row_width_ = 0;
    unit_cards_.clear();
    forget_path_room();

    detail_container_ = nullptr;
    lane_row_ = nullptr;
    path_container_ = nullptr;
    prev_button_ = nullptr;
    next_button_ = nullptr;
    page_dots_ = nullptr;
    bypass_widgets_ = {};
    page_bypass_widgets_ = {};
    detail_widgets_ = AmsDetailWidgets{};
    detail_path_canvas_ = nullptr;
    unit_view_active_ = false;
    detail_slot_count_ = 0;
    std::fill(std::begin(detail_slot_widgets_), std::end(detail_slot_widgets_), nullptr);
    pages_.clear();
    page_units_.clear();
    page_ = -1;
    shown_unit_key_.clear();
    shown_unit_pos_ = -1;

    // Reset subjects_initialized_ so observers are recreated on next access
    subjects_initialized_ = false;
}

// Global Instance

static helix::ui::WidgetRef s_ams_overview_panel_obj;
// Theme generation the cached tree was built under.
static int s_ams_overview_theme_gen = 0;

// Lazy registration flag for XML component
static bool s_overview_registered = false;

static void ensure_overview_registered() {
    if (s_overview_registered) {
        return;
    }

    spdlog::info("[AMS Overview] Lazy-registering XML component");

    // Register sidebar callbacks before component registration
    helix::ui::AmsOperationSidebar::register_callbacks_static();
    // Tool text observers initialized in ui_ams_current_tool_init() at startup.

    // Register context-aware back button callback for header
    // Unit view: return to overview. Overview mode: close the overlay.
    lv_xml_register_event_cb(nullptr, "on_ams_overview_back_clicked", [](lv_event_t* e) {
        LV_UNUSED(e);
        AmsOverviewPanel* panel = g_overview_panel_instance.load();
        if (panel && panel->is_in_unit_view()) {
            panel->show_overview();
        } else {
            helix::nav::go_back();
        }
    });
    // A unit card or tile carries its unit index as event user_data.
    lv_xml_register_event_cb(nullptr, "on_ams_unit_card_clicked", [](lv_event_t* e) {
        AmsOverviewPanel* panel = g_overview_panel_instance.load();
        const auto unit_index = helix::ui::event_user_int(e);
        if (!panel || !unit_index)
            return;
        spdlog::info("[AMS Overview] Unit {} clicked - showing its page", *unit_index);
        // Zoom into the unit view inline (swaps left column content, no overlay push)
        panel->show_unit_view(*unit_index);
    });
    lv_xml_register_event_cb(nullptr, "on_ams_page_prev_clicked", [](lv_event_t* e) {
        LV_UNUSED(e);
        if (auto* panel = helix::lazy_global_if_exists<AmsOverviewPanel>())
            panel->prev_page();
    });
    lv_xml_register_event_cb(nullptr, "on_ams_page_next_clicked", [](lv_event_t* e) {
        LV_UNUSED(e);
        if (auto* panel = helix::lazy_global_if_exists<AmsOverviewPanel>())
            panel->next_page();
    });

    // Register the environment-indicator badge (component + click callback).
    // ui_panel_ams.cpp registers the same name for the single-unit AmsPanel path,
    // but when the multi-unit overview is the first (or only) AMS entry point in a
    // run, that registration never runs — each ams_unit_card's
    // <ams_environment_indicator event_cb="on_env_indicator_clicked"> would
    // otherwise fail to bind (lv_xml_get_event_cb: "no event was found"). The
    // shared helper's process-lifetime guard registers the callback and component
    // exactly once, before create_unit_cards() parses ams_unit_card.xml.
    helix::ui::ensure_ams_env_indicator_registered();

    ui_system_path_canvas_register();
    ui_filament_path_canvas_register();

    // Register AMS slot widgets for the unit view
    // (safe to call multiple times — each register function has an internal guard)
    ui_spool_canvas_register();
    ui_ams_slot_register();
    ui_ams_lane_bar_register();

    // Register the XML components (dependencies must be registered before overview panel)
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/components/ams_unit_detail.xml").c_str());
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/components/ams_loaded_card.xml").c_str());
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/ams_context_menu.xml").c_str());
    // ams_unit_card.xml nests <ams_environment_indicator>, which is already
    // registered above via ensure_ams_env_indicator_registered().
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/ams_unit_card.xml").c_str());
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/components/ams_sidebar.xml").c_str());
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/ams_overview_panel.xml").c_str());

    s_overview_registered = true;
    spdlog::debug("[AMS Overview] XML registration complete");
}

// The shared sequence lives in helix::ui::teardown_overlay_ui(); this site
// differs from OverlayBase::destroy_overlay_ui() only in the two things a
// site is allowed to differ in:
//   1. DetachSubtree deletion — the root contains grid/flex layouts whose
//      grid_update/flex_update must be structurally unable to race teardown
//      (#983).
//   2. clear_panel_reference() as the before-delete hook — it destroys the
//      sidebar and context-menu sub-objects that own widgets in this subtree,
//      so it must run while the tree is still attached.
namespace {
bool teardown_ams_overview_panel_ui(std::function<bool()> keep_after_drain);
} // namespace

void helix::ui::destroy_ams_overview_panel_ui() {
    teardown_ams_overview_panel_ui(nullptr);
}

namespace {

// With @p keep_after_drain, a tree it keeps stays as it was, released to no one.
bool teardown_ams_overview_panel_ui(std::function<bool()> keep_after_drain) {
    auto hooks = helix::ui::TeardownHooks::before([]() {
        if (auto* panel = helix::lazy_global_if_exists<AmsOverviewPanel>()) {
            panel->clear_panel_reference();
        }
    });
    const bool conditional = static_cast<bool>(keep_after_drain);
    hooks.keep_after_drain = std::move(keep_after_drain);
    const bool deleted = helix::ui::teardown_overlay_ui(
        s_ams_overview_panel_obj, "AmsOverviewPanel", helix::ui::TeardownDelete::DetachSubtree,
        nullptr, std::move(hooks));
    if (conditional && !deleted) {
        return false;
    }
    helix::ui::SideBand::notify_released(helix::ui::SideBandContent::Ams);
    return deleted;
}

} // namespace

bool helix::ui::drop_hidden_overview_ui(const std::function<bool()>& also_keep) {
    auto keep = [also_keep]() {
        return helix::nav::is_showing(s_ams_overview_panel_obj) || (also_keep && also_keep());
    };
    if (!s_ams_overview_panel_obj || keep()) {
        return false;
    }
    return teardown_ams_overview_panel_ui(keep);
}

AmsOverviewPanel& get_global_ams_overview_panel() {
    AmsOverviewPanel& panel = helix::lazy_global_with_teardown<AmsOverviewPanel>(
        "AmsOverviewPanel", helix::ui::destroy_ams_overview_panel_ui, get_printer_state(),
        get_moonraker_api());

    const int theme_gen = lv_subject_get_int(theme_manager_get_changed_subject());
    if (s_ams_overview_panel_obj && s_ams_overview_theme_gen != theme_gen &&
        !helix::nav::is_showing(s_ams_overview_panel_obj)) {
        helix::ui::destroy_ams_overview_panel_ui();
    }

    // Lazy create the panel UI if not yet created
    if (!s_ams_overview_panel_obj) {
        s_ams_overview_theme_gen = theme_gen;
        ensure_overview_registered();

        // Initialize AmsState subjects BEFORE XML creation so bindings work
        AmsState::instance().init_subjects(true);
        // A new tree opens on the overview, whatever a dropped one left in the subjects.
        AmsState::instance().set_unit_view_active(false);
        AmsState::instance().set_unit_page(0, 0);

        lv_obj_t* screen = lv_screen_active();
        s_ams_overview_panel_obj = helix::ui::create_xml_hidden(screen, "ams_overview_panel");

        if (s_ams_overview_panel_obj) {
            if (!panel.are_subjects_initialized()) {
                panel.init_subjects();
            }

            // Setup the panel
            panel.setup(s_ams_overview_panel_obj, screen);
            lv_obj_set_hidden(s_ams_overview_panel_obj, true);

            // Kept alive between opens, like the AMS panel; open_ams_overview_panel()
            // registers the overlay and its close callback on every open.
            helix::nav::register_overlay(s_ams_overview_panel_obj, &panel);

            spdlog::info("[AMS Overview] Lazy-created panel UI");
        } else {
            spdlog::error("[AMS Overview] Failed to create panel from XML");
        }
    }

    return panel;
}

// Slot Context Menu (unit view)

void AmsOverviewPanel::handle_detail_slot_tap(int global_slot_index) {
    spdlog::info("[{}] Detail slot {} tapped", get_name(), global_slot_index);

    // Find the local widget for positioning the menu
    if (shown_unit_pos_ < 0)
        return;

    auto* backend = AmsState::instance().get_backend();
    if (!backend)
        return;

    AmsSystemInfo info = backend->get_system_info();
    if (shown_unit_pos_ >= static_cast<int>(info.units.size()))
        return;

    const auto& unit = info.units[shown_unit_pos_];
    int local_index = global_slot_index - unit.first_slot_global_index;

    if (local_index < 0 || local_index >= detail_slot_count_)
        return;

    lv_obj_t* slot_widget = detail_slot_widgets_[local_index];
    if (!slot_widget)
        return;

    show_detail_context_menu(global_slot_index, slot_widget);
}

void AmsOverviewPanel::show_detail_context_menu(int slot_index, lv_obj_t* near_widget) {
    if (!parent_screen_ || !near_widget)
        return;

    if (!context_menu_) {
        context_menu_ = std::make_unique<helix::ui::AmsContextMenu>();
    }

    helix::ui::SlotMenuHost host;
    host.parent_screen = parent_screen_;
    host.api = api_;
    host.log_tag = "[AmsOverview]";
    host.path_canvas = [this]() -> lv_obj_t* { return detail_path_canvas_; };
    host.sidebar = [this] { return sidebar_.get(); };
    helix::ui::open_slot_context_menu(*context_menu_, host, slot_index, near_widget);
}

// Bypass Spool Interaction

void AmsOverviewPanel::on_bypass_spool_clicked(lv_event_t* e) {
    if (auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e))) {
        self->handle_bypass_click();
    }
}

void AmsOverviewPanel::handle_bypass_click() {
    helix::ui::show_external_spool_menu(
        parent_screen_, unit_view_active_ ? detail_path_canvas_ : system_path_, context_menu_,
        helix::ui::sidebar_external_spool_hooks(sidebar_.get()), /*at_tap=*/true);
}

void AmsOverviewPanel::refresh_bypass_display() {
    refresh_system_bypass();
    refresh_page_bypass();
}

void AmsOverviewPanel::refresh_page_bypass() {
    if (!page_bypass_widgets_.valid() || !unit_view_active_) {
        return;
    }
    refresh_page_bypass(helix::ui::bypass_node_visible_for(AmsState::instance().get_backend()));
}

void AmsOverviewPanel::refresh_page_bypass(bool node) {
    if (!page_bypass_widgets_.valid() || !unit_view_active_) {
        return;
    }
    // A unit whose path ends at its hub has no trunk for the bypass to join.
    node = node && ui_filament_path_canvas_get_feeds_toolhead(detail_path_canvas_);
    helix::ui::bypass_spool_sync_from_state(page_bypass_widgets_, node);
    // The canvas draws the tube to the spool; its own state follows the same subjects.
    if (detail_path_canvas_ && shown_unit_pos_ >= 0) {
        auto ext = AmsState::instance().get_external_spool_info();
        ui_filament_path_canvas_set_bypass_has_spool(detail_path_canvas_, ext.has_value() && node);
        if (ext && node)
            ui_filament_path_canvas_set_bypass_color(detail_path_canvas_, ext->color_rgb);
        const auto info = AmsState::instance().system_info();
        ui_filament_path_canvas_set_bypass_active(
            detail_path_canvas_,
            node && lv_subject_get_int(AmsState::instance().get_bypass_active_subject()) != 0 &&
                info && helix::ui::bypass_filament_at_toolhead(*info));
        ui_filament_path_canvas_refresh(detail_path_canvas_);
    }
    update_page_bypass_widgets_position();
    // A hidden overlay leaves no position to update: the pill still drops back.
    helix::ui::ams_detail_keep_env_pill_clear(detail_path_canvas_);
}

void AmsOverviewPanel::refresh_system_bypass() {
    if (!system_path_) {
        return;
    }

    auto ext_spool = AmsState::instance().get_external_spool_info();

    if (ext_spool) {
        // Preserve current bypass active state, update color from spool
        auto* backend = AmsState::instance().get_backend();
        if (backend) {
            AmsSystemInfo info = backend->get_system_info();
            const bool bypass_active = helix::ui::bypass_filament_at_toolhead(info);
            ui_system_path_canvas_set_bypass(system_path_,
                                             helix::ui::bypass_node_visible_for(backend),
                                             bypass_active, ext_spool->color_rgb);
        }
    }

    // Same rule as the refresh path above (#1229).
    const bool show_bypass2 =
        helix::ui::bypass_node_visible_for(AmsState::instance().get_backend());
    if (bypass_widgets_.valid()) {
        helix::ui::bypass_spool_set_visible(bypass_widgets_, show_bypass2);
        bypass_spool_set_has_spool(bypass_widgets_, show_bypass2 && ext_spool.has_value());
        if (show_bypass2 && ext_spool) {
            bypass_spool_set_filament(bypass_widgets_, *ext_spool);
        } else {
            bypass_spool_set_color(bypass_widgets_, 0x888888);
        }
        bypass_spool_set_material(bypass_widgets_,
                                  (show_bypass2 && ext_spool && !ext_spool->material.empty())
                                      ? ext_spool->material.c_str()
                                      : "");
        // Same ring a lane slot wears when it is the active node.
        helix::ui::bypass_spool_set_active(
            bypass_widgets_,
            show_bypass2 &&
                lv_subject_get_int(AmsState::instance().get_bypass_active_subject()) != 0);
        update_bypass_widgets_position();
    }

    ui_system_path_canvas_refresh(system_path_);
}

void AmsOverviewPanel::on_system_path_size_changed(lv_event_t* e) {
    if (auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e)))
        self->update_bypass_widgets_position();
}

void AmsOverviewPanel::detach_widget_hooks() {
    // These widgets can outlive this panel; their callbacks must not.
    helix::ui::remove_event_cb_if_alive(cards_row_, &AmsOverviewPanel::on_cards_row_scrolled, this);
    helix::ui::remove_event_cb_if_alive(cards_row_, &AmsOverviewPanel::on_cards_row_resized, this);
    helix::ui::remove_event_cb_if_alive(system_path_,
                                        &AmsOverviewPanel::on_system_path_size_changed, this);
    helix::ui::remove_event_cb_if_alive(detail_container_, &AmsOverviewPanel::on_unit_view_gesture,
                                        this);
    helix::ui::remove_event_cb_if_alive(detail_path_canvas_,
                                        &AmsOverviewPanel::on_path_layout_changed, this);
    helix::ui::remove_event_cb_if_alive(page_dots_, &AmsOverviewPanel::on_page_dots_resized, this);
    helix::ui::remove_event_cb_if_alive(lane_row_, &AmsOverviewPanel::on_lane_row_scrolled, this);
    if (lv_is_initialized()) {
        if (system_path_)
            helix::ui::ui_system_path_canvas_set_parked_chip_callback(system_path_, nullptr,
                                                                      nullptr);
        if (detail_path_canvas_)
            ui_filament_path_canvas_set_offpage_callback(detail_path_canvas_, nullptr, nullptr);
    }
    for (const auto& uc : unit_cards_) {
        helix::ui::remove_event_cb_if_alive(uc.env_line,
                                            &AmsOverviewPanel::on_env_line_size_changed, this);
    }
}

AmsOverviewPanel::~AmsOverviewPanel() {
    detach_widget_hooks();
}

void AmsOverviewPanel::update_bypass_widgets_position() {
    if (!bypass_widgets_.valid() || !system_path_ || !system_path_area_) {
        return;
    }
    int32_t abs_cx = 0;
    int32_t abs_cy = 0;
    if (!ui_system_path_canvas_get_bypass_merge_pos(system_path_, &abs_cx, &abs_cy)) {
        return;
    }
    lv_obj_update_layout(system_path_area_);
    lv_area_t parent_abs;
    lv_obj_get_content_coords(system_path_area_, &parent_abs);
    helix::ui::bypass_spool_set_position(bypass_widgets_, abs_cx - parent_abs.x1,
                                         abs_cy - parent_abs.y1);
}

void AmsOverviewPanel::update_page_bypass_widgets_position() {
    if (!page_bypass_widgets_.valid() || !detail_path_canvas_ || !path_container_) {
        return;
    }
    lv_obj_update_layout(path_container_);
    helix::ui::ams_detail_place_bypass_spool(detail_path_canvas_, page_bypass_widgets_);
}

// Multi-unit Navigation

namespace {

// Critical memory pressure drops the hidden cached AMS trees, which the small-RAM
// printers (AD5M/AD5X) need back. Linux only in practice: the monitor is never
// started on the ESP32.
void ensure_ams_pressure_responder() {
    static bool registered = false;
    if (registered) {
        return;
    }
    registered = true;
    helix::MemoryMonitor::instance().add_pressure_responder([](helix::MemoryPressureLevel level) {
        if (level < helix::MemoryPressureLevel::critical) {
            return;
        }
        helix::ui::queue_update("AMS::drop_hidden_ui", []() {
            helix::ui::drop_hidden_ams_panel_ui();
            helix::ui::drop_hidden_overview_ui();
        });
    });
}

// The panels outlive a close, so a reopen usually has nothing to build; only a
// first open (or one after the tree was dropped) waits under the loading pill.
void open_ams_overlay(bool built, const std::function<void()>& open) {
    ensure_ams_pressure_responder();
    if (built) {
        open();
    } else {
        helix::nav::build_under_loading_pill(open);
    }
}

// Close callbacks fire once, so every open registers its own.
void push_ams_overlay(lv_obj_t* root, IPanelLifecycle* lifecycle,
                      helix::OverlayCloseCallback on_closed) {
    helix::nav::register_overlay(root, lifecycle);
    helix::nav::on_close(root, std::move(on_closed));
    helix::nav::push_overlay(root);
}

void open_ams_overview_panel(int units) {
    helix::ui::drop_hidden_ams_panel_ui();
    open_ams_overlay(s_ams_overview_panel_obj != nullptr, [units]() {
        spdlog::info("[AMS] Multi-unit setup ({} units) - showing overview", units);
        auto& overview = get_global_ams_overview_panel();
        if (lv_obj_t* panel = overview.get_panel()) {
            push_ams_overlay(panel, &overview, &AmsOverviewPanel::run_close);
        }
    });
}

} // namespace

void helix::ui::release_closed_ams_trees() {
    // Asked now and again after each teardown's drain, which can start an
    // operation or open a modal.
    auto blocked = []() {
        lv_subject_t* action = AmsState::instance().get_ams_action_subject();
        return !ams_close_drops_trees(AmsPanel::keeps_closed_trees(),
                                      action ? static_cast<AmsAction>(lv_subject_get_int(action))
                                             : AmsAction::IDLE,
                                      !ModalStack::instance().empty());
    };
    if (blocked()) {
        return;
    }
    const bool dropped_detail = drop_hidden_ams_panel_ui(blocked);
    const bool dropped_overview = drop_hidden_overview_ui(blocked);
    if (dropped_detail || dropped_overview) {
        spool_render_cache_clear();
    }
}

void helix::ui::open_ams_detail_panel() {
    if (SideBand::take_open_request(SideBandContent::Ams)) {
        return; // the Filament panel on screen already shows it
    }
    helix::ui::drop_hidden_overview_ui();
    const AmsPanel* existing = get_existing_ams_panel();
    open_ams_overlay(existing && existing->get_panel(), []() {
        spdlog::debug("[AMS] Single-unit setup - showing detail panel directly");
        auto& detail = get_global_ams_panel();
        if (lv_obj_t* panel = detail.get_panel()) {
            push_ams_overlay(panel, &detail, &AmsPanel::run_close);
        }
    });
}

void helix::ui::hand_ams_panel_to_overview(lv_obj_t* panel_root) {
    helix::ui::queue_update("AMS::hand_to_overview", [panel_root]() {
        if (!panel_root || !helix::nav::is_in_stack(panel_root))
            return;
        helix::nav::close_overlay(panel_root);
        navigate_to_ams_panel();
    });
}

helix::ui::AmsView helix::ui::ams_view_for(const AmsSystemInfo& info) {
    return info.is_multi_unit() ? AmsView::Overview : AmsView::Detail;
}

void navigate_to_ams_panel() {
    auto* backend = AmsState::instance().get_backend();
    if (!backend) {
        spdlog::warn("[AMS] navigate_to_ams_panel called with no backend");
        return;
    }
    if (helix::ui::SideBand::take_open_request(helix::ui::SideBandContent::Ams)) {
        return; // the Filament panel on screen already shows it
    }

    // Only one of the two panels serves a given unit count; opening one drops the
    // other's hidden tree rather than holding both.
    const AmsSystemInfo info = backend->get_system_info();
    if (helix::ui::ams_view_for(info) == helix::ui::AmsView::Overview) {
        open_ams_overview_panel(info.unit_count());
    } else {
        helix::ui::open_ams_detail_panel();
    }
}
