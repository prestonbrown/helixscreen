// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "active_spool_widget.h"

#include "ui_ams_edit_follow_up.h"
#include "ui_ams_edit_overlay.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_spool_canvas.h"
#include "ui_tile_rung.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "active_spool_model.h"
#include "ams_state.h"
#include "app_globals.h"
#include "color_utils.h"
#include "core/observer_factory.h"
#include "i_moonraker_api.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <optional>

namespace helix {

void register_active_spool_widget() {
    register_widget_factory("active_spool", [](const std::string& instance_id) {
        auto* api = PanelWidgetManager::instance().shared_resource<IMoonrakerAPI>();
        return std::make_unique<ActiveSpoolWidget>(instance_id, api);
    });
    lv_xml_register_event_cb(nullptr, "active_spool_clicked_cb", ActiveSpoolWidget::clicked_cb);
}

// The compact form: a spool one line of the rung's icon face square, over one
// caption line whose text is either "Active Spool" or "No Spool". The caption is
// budgeted whatever show_widget_labels says, because "No Spool" draws regardless.
ActiveSpoolWidget::ActiveSpoolWidget(const std::string& instance_id, IMoonrakerAPI* api)
    : TiledPanelWidget(instance_id, TileSizing::Content{"", "", "Active Spool", false, "",
                                                        /*label_always_drawn=*/true,
                                                        TileSizing::IconBox::Square}),
      api_(api) {
    // Both before the manager parses the component, which drops a binding
    // whose subject is missing at parse time.
    active_spool_model::init_subjects();
    // 1 while this copy's box shows the wide row.
    wide_subject_ = instance_subjects().add_int("wide", 0);
}

ActiveSpoolWidget::~ActiveSpoolWidget() {
    detach();
}

void ActiveSpoolWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    if (!widget_obj_)
        return;

    // Cache the spool canvases, which draw procedurally.
    spool_compact_ = lv_obj_find_by_name(widget_obj_, "spool_compact");
    spool_wide_ = lv_obj_find_by_name(widget_obj_, "spool_wide");

    // Observe spool changes from all sources
    auto token = lifetime_.token();

    spool_color_observer_ = helix::ui::observe<int>(
        AmsState::instance().get_external_spool_color_subject(), this,
        [token](ActiveSpoolWidget* self, int /*color*/) {
            if (token.expired())
                return;
            self->update_spool_display();
        },
        AmsState::instance().get_subjects_lifetime());

    current_slot_observer_ = helix::ui::observe<int>(
        AmsState::instance().get_current_slot_subject(), this,
        [token](ActiveSpoolWidget* self, int /*slot*/) {
            if (token.expired())
                return;
            self->update_spool_display();
        },
        AmsState::instance().get_subjects_lifetime());

    slots_version_observer_ = helix::ui::observe<int>(
        AmsState::instance().get_slots_version_subject(), this,
        [token](ActiveSpoolWidget* self, int /*version*/) {
            if (token.expired())
                return;
            self->update_spool_display();
        },
        AmsState::instance().get_subjects_lifetime());

    lv_subject_set_int(wide_subject_, is_wide_ ? 1 : 0);
    resize_spool_canvases();

    update_spool_display();

    spdlog::debug("[ActiveSpoolWidget] Attached");
}

void ActiveSpoolWidget::detach() {
    lifetime_.invalidate();

    spool_color_observer_.reset();
    current_slot_observer_.reset();
    slots_version_observer_.reset();

    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
    spool_compact_ = nullptr;
    spool_wide_ = nullptr;

    spdlog::debug("[ActiveSpoolWidget] Detached");
}

void ActiveSpoolWidget::on_size_changed(int /*colspan*/, int /*rowspan*/, int width_px,
                                        int height_px) {
    sizing_.measure_and_publish(width_px, height_px);
    const bool wide = is_wide_at(width_px, height_px);
    const bool mode_changed = wide != is_wide_;
    is_wide_ = wide;
    lv_subject_set_int(wide_subject_, wide ? 1 : 0);

    if (!widget_obj_)
        return;

    resize_spool_canvases();
    if (mode_changed) {
        // Refresh display for the now-visible elements
        update_spool_display();
    }
    spdlog::debug("[ActiveSpoolWidget] on_size_changed {}x{} -> {}", width_px, height_px,
                  wide ? "wide" : "compact");
}

int ActiveSpoolWidget::wide_spool_edge() {
    const lv_font_t* icon_font = theme_manager_get_font("icon_font_xl");
    return icon_font ? lv_font_get_line_height(icon_font) : 48;
}

bool ActiveSpoolWidget::is_wide_at(int width_px, int height_px) {
    return width_px >= widget_size::w_normal() && height_px >= wide_spool_edge();
}

void ActiveSpoolWidget::resize_spool_canvases() {
    // The wide row keeps the tier's largest icon edge; the compact spool is
    // one line of the icon face the tile's rung names, the square TileSizing
    // measured.
    if (spool_wide_)
        ui_spool_canvas_set_size(spool_wide_, wide_spool_edge());
    if (spool_compact_) {
        const ui::TileFace face = ui::tile_rung_face(ui::TileLadder::Icon, sizing_.icon_rung());
        if (face.font)
            ui_spool_canvas_set_size(spool_compact_, face.px(lv_font_get_line_height(face.font)));
    }
}

void ActiveSpoolWidget::update_spool_display() {
    const active_spool_model::Spool spool = active_spool_model::refresh();
    const bool has_spool = spool.active.has_value();

    lv_color_t spool_color = lv_color_hex(0x808080); // Gray for no-spool
    float fill_level = 0.0f;
    if (has_spool) {
        spool_color = lv_color_hex(spool.active->color_rgb);
        const float total_weight = spool.source ? spool.source->total_weight_g : 0.0f;
        if (total_weight > 0) {
            fill_level = LV_CLAMP(0.0f, spool.source->remaining_weight_g / total_weight, 1.0f);
        } else {
            fill_level = 1.0f; // No weight data -- show full
        }
    }

    lv_obj_t* active_spool = is_wide_ ? spool_wide_ : spool_compact_;
    if (active_spool) {
        if (has_spool && spool.source)
            helix::ui::spool_canvas_set_filament(
                active_spool, spool.active->color_rgb, spool.source->multi_color_hexes,
                helix::ui::swatch_finish_of(*spool.source), spool.source->translucent);
        else
            ui_spool_canvas_set_color(active_spool, spool_color);
        ui_spool_canvas_set_fill_level(active_spool, fill_level);
        lv_obj_set_style_opa(active_spool, has_spool ? LV_OPA_COVER : LV_OPA_40, 0);
    }
}

void ActiveSpoolWidget::handle_clicked() {
    spdlog::info("[ActiveSpoolWidget] Clicked");

    auto& ams = AmsState::instance();

    AmsBackend* backend = ams.get_backend();
    if (backend && backend->is_filament_loaded()) {
        int current = backend->get_current_slot();
        if (current >= 0) {
            spdlog::info("[ActiveSpoolWidget] Opening AMS slot edit for slot {}", current);
            SlotInfo slot = backend->get_slot_info(current);
            helix::ui::get_ams_edit_overlay().show_for_slot(
                parent_screen_, current, slot, api_,
                [current](const helix::ui::AmsEditOverlay::EditResult& result) {
                    if (!result.saved) {
                        return;
                    }
                    AmsBackend* be = AmsState::instance().get_backend();
                    if (!be) {
                        return;
                    }
                    // Capture the pre-edit slot BEFORE the commit — its unlink
                    // arm (clear the server active spool) needs the old link.
                    SlotInfo original = be->get_slot_info(current);
                    AmsError err = AmsState::instance().commit_slot_edit(
                        current, original, result.slot_info, SlotEditOrigin::User);
                    // The editor reports the outcome inline.
                    if (err.success() || err.partially_applied) {
                        helix::ui::offer_edit_follow_up(current, original, result.slot_info);
                    }
                });
            return;
        }
    }

    open_external_spool_edit();
}

void ActiveSpoolWidget::open_external_spool_edit() {
    spdlog::info("[ActiveSpoolWidget] Opening external spool editor");

    auto ext = AmsState::instance().get_external_spool_info();
    SlotInfo initial_info = ext.value_or(SlotInfo{});
    initial_info.slot_index = -2;
    initial_info.global_index = -2;

    helix::ui::get_ams_edit_overlay().show_for_slot(
        parent_screen_, -2, initial_info, api_,
        [](const helix::ui::AmsEditOverlay::EditResult& result) {
            if (result.saved) {
                // Owns the server active-spool sync, the emptiness predicate
                // and the settings persist/erase.
                AmsState::instance().commit_external_spool_edit(result.slot_info);
            }
        });
}

void ActiveSpoolWidget::clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[ActiveSpoolWidget] clicked_cb");
    auto* self = panel_widget_from_event<ActiveSpoolWidget>(e);
    if (self) {
        self->record_interaction();
        self->handle_clicked();
    }
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace helix
