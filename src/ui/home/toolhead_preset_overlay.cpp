// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "toolhead_preset_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_picker_option_row.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "device_display_name.h"
#include "favorite_macro_config.h"
#include "i_moonraker_api.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "printer_discovery.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace helix {

namespace {

constexpr const char* kChoiceSubject = "toolhead_preset_cfg_choice";

constexpr const char* kSlotTextNames[kToolheadPresetSlotCount] = {
    "toolhead_preset_cfg_slot_0_text", "toolhead_preset_cfg_slot_1_text",
    "toolhead_preset_cfg_slot_2_text"};

bool same_choice(const ToolheadPresetSlot& a, const ToolheadPresetSlot& b) {
    if (a.kind != b.kind)
        return false;
    return a.kind != ToolheadPresetSlot::Kind::Position || a.position == b.position;
}

} // namespace

void ToolheadPresetOverlay::edit(const std::string& panel_id, const std::string& widget_id) {
    panel_id_ = panel_id;
    widget_id_ = widget_id;
}

void ToolheadPresetOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(slot_subject_, 0, "toolhead_preset_cfg_slot", subjects_);
    for (std::size_t i = 0; i < kToolheadPresetSlotCount; ++i) {
        UI_MANAGED_SUBJECT_STRING_N(slot_text_subjects_[i], slot_text_bufs_[i].data(),
                                    slot_text_bufs_[i].size(), "", kSlotTextNames[i], subjects_);
    }
}

void ToolheadPresetOverlay::register_callbacks() {
    register_xml_callbacks({
        {"toolhead_preset_cfg_slot_cb",
         [](lv_event_t* e) {
             auto* self = from_event<ToolheadPresetOverlay>(e);
             const auto slot = helix::ui::event_user_int(e);
             if (self && slot && *slot >= 0) {
                 self->select_slot(static_cast<std::size_t>(*slot));
             }
         }},
    });
}

void ToolheadPresetOverlay::before_show() {
    base_config_ =
        PanelWidgetManager::instance().get_widget_config(panel_id_).get_widget_config(widget_id_);
    if (!base_config_.is_object()) {
        base_config_ = nlohmann::json::object();
    }
    slots_ = toolhead_preset_slots_from_config(base_config_, toolhead_can_dock_tool());
    selected_ = 0;
    showing_macros_ = false;
    lv_subject_set_int(&slot_subject_, 0);
    publish_slot_texts();
    populate_list();
    spdlog::debug("[{}] Editing '{}'", get_name(), widget_id_);
}

void ToolheadPresetOverlay::repopulate() {
    publish_slot_texts();
    populate_list();
}

std::vector<ToolheadPresetSlot> ToolheadPresetOverlay::choices(bool can_dock_tool) {
    std::vector<ToolheadPresetSlot> out;
    for (const auto& p : kMotionPresetTokens) {
        ToolheadPresetSlot slot;
        slot.kind = ToolheadPresetSlot::Kind::Position;
        slot.position = p.preset;
        out.push_back(slot);
    }
    for (const auto kind : {ToolheadPresetSlot::Kind::Park, ToolheadPresetSlot::Kind::DockTool,
                            ToolheadPresetSlot::Kind::ZUp, ToolheadPresetSlot::Kind::ZDown,
                            ToolheadPresetSlot::Kind::Macro, ToolheadPresetSlot::Kind::Empty}) {
        if (kind == ToolheadPresetSlot::Kind::DockTool && !can_dock_tool)
            continue;
        ToolheadPresetSlot slot;
        slot.kind = kind;
        out.push_back(slot);
    }
    return out;
}

void ToolheadPresetOverlay::select_slot(std::size_t index) {
    if (index >= slots_.size())
        return;
    selected_ = index;
    showing_macros_ = false;
    lv_subject_set_int(&slot_subject_, static_cast<int32_t>(index));
    populate_list();
}

void ToolheadPresetOverlay::pick_choice(std::size_t choice) {
    const auto all = choices(can_dock_tool_);
    if (choice >= all.size())
        return;
    if (all[choice].kind == ToolheadPresetSlot::Kind::Macro) {
        showing_macros_ = true;
        populate_list();
        return;
    }
    apply(all[choice]);
}

void ToolheadPresetOverlay::pick_macro(const std::string& name) {
    ToolheadPresetSlot slot;
    slot.kind = ToolheadPresetSlot::Kind::Macro;
    slot.macro = name;
    apply(slot);
}

void ToolheadPresetOverlay::apply(const ToolheadPresetSlot& slot) {
    slots_[selected_] = slot;
    showing_macros_ = false;
    spdlog::info("[{}] Slot {} -> {}", get_name(), selected_ + 1,
                 slot.kind == ToolheadPresetSlot::Kind::Empty ? std::string("empty")
                                                              : toolhead_preset_slot_label(slot));
    nlohmann::json config = base_config_;
    toolhead_preset_slots_to_config(slots_, config);
    PanelWidgetManager::instance().save_widget_config(panel_id_, widget_id_, config);
    base_config_ = std::move(config);
    publish_slot_texts();
    populate_list();
}

void ToolheadPresetOverlay::publish_slot_texts() {
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        std::string text = toolhead_preset_slot_label(slots_[i]);
        if (text.empty())
            text = lv_tr("Empty");
        lv_subject_set_string(&slot_text_subjects_[i], text.c_str());
    }
}

void ToolheadPresetOverlay::populate_list() {
    lv_obj_t* list =
        overlay_root_
            ? helix::ui::find_required(overlay_root_, "toolhead_preset_cfg_list", get_name())
            : nullptr;
    if (!list)
        return;
    helix::ui::safe_clean_children(list);
    const ToolheadPresetSlot& current = slots_[selected_];
    helix::ui::set_choice(kChoiceSubject, -1);
    int row = 0;
    lv_obj_t* lit = nullptr;
    const std::string row_height = std::to_string(theme_manager_get_spacing("touch_target_min"));
    // A row of the list, lit when @p selected.
    const auto add_row = [&](const std::string& label, bool selected,
                             std::function<void()> on_pick) {
        if (selected)
            helix::ui::set_choice(kChoiceSubject, row);
        lv_obj_t* made =
            helix::ui::create_picker_option_row(list, label.c_str(), kChoiceSubject, row,
                                                std::move(on_pick), {"height", row_height.c_str()});
        if (selected)
            lit = made;
        ++row;
    };
    // The selected choice is in view whichever slot is open.
    const auto show_lit = [&] {
        if (lit) {
            lv_obj_update_layout(list);
            lv_obj_scroll_to_view(lit, LV_ANIM_OFF);
        }
    };

    if (showing_macros_) {
        add_row(lv_tr("Back"), false, [this, tok = object_lifetime_.token()] {
            if (!tok.expired()) { // L081_OK: a row click runs on the main thread
                showing_macros_ = false;
                populate_list();
            }
        });
        IMoonrakerAPI* api = get_moonraker_api();
        if (!api) {
            spdlog::warn("[{}] No API available for macro list", get_name());
            return;
        }
        for (const auto& macro : pickable_macro_names(api->hardware().macros())) {
            const bool selected =
                current.kind == ToolheadPresetSlot::Kind::Macro && current.macro == macro;
            add_row(get_display_name(macro, DeviceType::MACRO), selected,
                    [this, tok = object_lifetime_.token(), macro] {
                        if (!tok.expired())
                            pick_macro(macro);
                    });
        }
        show_lit();
        return;
    }

    can_dock_tool_ = toolhead_can_dock_tool();
    const auto all = choices(can_dock_tool_);
    for (std::size_t i = 0; i < all.size(); ++i) {
        std::string label;
        switch (all[i].kind) {
        case ToolheadPresetSlot::Kind::Macro:
            label = current.kind == ToolheadPresetSlot::Kind::Macro
                        ? fmt::format("{}: {}", lv_tr("Macro"), toolhead_preset_slot_label(current))
                        : std::string(lv_tr("Macro"));
            break;
        case ToolheadPresetSlot::Kind::Empty:
            label = lv_tr("Empty");
            break;
        default:
            label = toolhead_preset_slot_label(all[i]);
            break;
        }
        add_row(label, same_choice(all[i], current), [this, tok = object_lifetime_.token(), i] {
            if (!tok.expired())
                pick_choice(i);
        });
    }
    show_lit();
}

} // namespace helix
