// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_toolhead.cpp
 * @brief Implementation of ToolheadSettingsOverlay
 */

#include "ui_settings_toolhead.h"

#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_modal.h"
#include "ui_toast_manager.h"
#include "ui_toolhead_view.h"
#include "ui_utils.h"

#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "i_moonraker_api.h"
#include "klipper_extruder_naming.h"
#include "max_flow.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "tool_state.h"
#include "toolhead_art.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace helix::settings {

using helix::ui::find_required;

namespace {

constexpr const char* kHeadPrefix = "head_";

std::string extruder_name_of(int extruder_index) {
    return extruder_index == 0 ? "extruder" : "extruder" + std::to_string(extruder_index);
}

/// A head's card title. A printer with one head calls it the nozzle; with several, each is
/// labeled as the rest of the UI labels that head (head_identity + the head_*_label family).
/// When the tool table does not name every head, all of them go by their extruder, so the
/// cards never mix two spellings.
std::string head_title(int extruder_index, size_t head_count) {
    if (head_count <= 1) {
        return lv_tr("Nozzle");
    }
    const ToolState& tools = ToolState::instance();
    bool all_named = true;
    for (size_t i = 0; i < head_count; ++i) {
        all_named =
            all_named &&
            tools.head_identity_for_extruder(extruder_name_of(static_cast<int>(i))).index >= 0;
    }
    HeadIdentity id;
    if (all_named) {
        id = tools.head_identity_for_extruder(extruder_name_of(extruder_index));
    } else {
        id.index = extruder_index;
    }
    return helix::ui::active_head_name_label(id);
}

/// A head whose flow type nobody has said lists a "Not set" entry first; it goes away
/// once a type is picked. The entries after it shift by this much.
int flow_offset(const nozzle_size::HeadCapability& h) {
    return h.flow_current.empty() ? 1 : 0;
}

std::string join_lines(const std::vector<std::string>& items) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        out += (i == 0 ? "" : "\n") + items[i];
    }
    return out;
}

/// The extruder index of the card @p obj sits in, or -1.
int head_of(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        const char* name = lv_obj_get_name(o);
        if (name != nullptr && std::string_view(name).rfind(kHeadPrefix, 0) == 0) {
            return std::atoi(name + std::string_view(kHeadPrefix).size());
        }
    }
    return -1;
}

const nozzle_size::HeadCapability* find_head(const nozzle_size::Capability& cap, int index) {
    for (const auto& h : cap.heads) {
        if (h.extruder_index == index) {
            return &h;
        }
    }
    return nullptr;
}

/// Puts the dropdown of @p row (under @p card) on option @p selected; a current value the
/// list does not name (set by hand in the config) shows as @p shown.
void select_option(lv_obj_t* card, const char* row, int selected, const std::string& shown) {
    lv_obj_t* r = lv_obj_find_by_name(card, row);
    lv_obj_t* dd = r ? lv_obj_find_by_name(r, "dropdown") : nullptr;
    if (!dd) {
        return;
    }
    if (selected >= 0) {
        lv_dropdown_set_selected(dd, static_cast<uint32_t>(selected));
    } else if (!shown.empty()) {
        lv_dropdown_set_text(dd, shown.c_str());
    }
}

/// The configured head's art when it bakes color regions, else nullptr: a stock head keeps
/// its real colors and has none to pick.
const helix::ui::ToolheadArt* colorable_art() {
    const helix::ui::ToolheadArt* art =
        helix::ui::toolhead_art_for(SettingsManager::instance().get_effective_toolhead_style());
    return art && art->color_regions != 0 ? art : nullptr;
}

UnitColors baked_colors(const helix::ui::ToolheadArt& art) {
    return UnitColors{art.color_defaults[0], art.color_defaults[1], art.color_defaults[2]};
}

std::string swatch_hex(std::optional<uint32_t> rgb) {
    return fmt::format("0x{:06X}", rgb.value_or(0));
}

int selected_in(const std::vector<double>& choices, const std::optional<double>& current) {
    if (!current) {
        return -1;
    }
    for (size_t i = 0; i < choices.size(); ++i) {
        if (std::fabs(choices[i] - *current) < 1e-6) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

} // namespace

void ToolheadSettingsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_toolhead_size_changed",
         [](lv_event_t* e) {
             lv_obj_t* dd = lv_event_get_target_obj(e);
             get_toolhead_settings_overlay().on_size_picked(head_of(dd),
                                                            helix::ui::event_selected(e));
         }},
        {"on_toolhead_flow_changed",
         [](lv_event_t* e) {
             lv_obj_t* dd = lv_event_get_target_obj(e);
             get_toolhead_settings_overlay().on_flow_picked(head_of(dd),
                                                            helix::ui::event_selected(e));
         }},
        {"on_toolhead_max_flow_clicked",
         [](lv_event_t* e) {
             get_toolhead_settings_overlay().edit_max_flow(
                 head_of(static_cast<lv_obj_t*>(lv_event_get_current_target(e))));
         }},
        {"on_toolhead_colors_changed",
         [](lv_event_t* e) {
             lv_obj_t* dd = lv_event_get_target_obj(e);
             get_toolhead_settings_overlay().on_colors_picked(head_of(dd),
                                                              helix::ui::event_selected(e));
         }},
        {"on_toolhead_color_clicked",
         [](lv_event_t* e) {
             // The swatch's index is its region, in UnitColorRegion order.
             const int index = helix::ui::event_user_int(e).value_or(-1);
             if (index >= 0 && index < static_cast<int>(kUnitColorRegions.size())) {
                 get_toolhead_settings_overlay().on_color_clicked(
                     head_of(static_cast<lv_obj_t*>(lv_event_get_current_target(e))),
                     kUnitColorRegions[static_cast<size_t>(index)]);
             }
         }},
    });
}

void ToolheadSettingsOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_STRING(summary_, summary_buf_, "", "toolhead_settings_summary",
                                  subjects_);
        UI_MANAGED_SUBJECT_INT(head_count_, 0, "toolhead_settings_head_count", subjects_);
    });
}

lv_obj_t* ToolheadSettingsOverlay::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }
    list_ = find_required(overlay_root_, "toolhead_cards", get_name());
    return overlay_root_;
}

void ToolheadSettingsOverlay::on_activate() {
    OverlayBase::on_activate();
    // A probe that settles while the page is open redraws it.
    auto token = object_lifetime_.token();
    nozzle_size::set_size_command_listener(
        [this, token]() { token.defer("Toolhead::probe_settled", [this]() { populate(); }); });
    populate();
    if (colors_focus_ >= 0) {
        scroll_to_colors(colors_focus_);
        colors_focus_ = -1;
    }
}

void ToolheadSettingsOverlay::on_deactivating(DeactivateReason reason) {
    nozzle_size::set_size_command_listener({});
    // Custom lasts while the page is open: the next printer's heads open on their own colors.
    custom_colors_.clear();
    colors_focus_ = -1;
    OverlayBase::on_deactivating(reason);
}

void ToolheadSettingsOverlay::refresh_summary() {
    const auto cap =
        nozzle_size::nozzle_capability(nozzle_size::inputs_from_state(get_printer_state()));
    std::string text;
    for (const auto& h : cap.heads) {
        if (!h.current) {
            continue;
        }
        const std::string size = nozzle_size::size_text_mm(*h.current);
        if (cap.heads.size() == 1) {
            text = fmt::format(fmt::runtime(lv_tr("{} nozzle")), size);
            break;
        }
        text += (text.empty() ? "" : " · ") + head_title(h.extruder_index, cap.heads.size()) + " " +
                size;
    }
    if (text.empty()) {
        text = lv_tr("Nozzle size");
    }
    if (are_subjects_initialized()) {
        lv_subject_set_string(summary_.get(), text.c_str());
    }
}

bool ToolheadSettingsOverlay::show_head_colors(lv_obj_t* parent_screen,
                                               const std::string& extruder) {
    if (!colorable_art())
        return false;
    const std::string key = helix::ui::toolhead_extruder_key(extruder);
    const auto cap =
        nozzle_size::nozzle_capability(nozzle_size::inputs_from_state(get_printer_state()));
    const auto head = std::find_if(cap.heads.begin(), cap.heads.end(),
                                   [&](const auto& h) { return h.extruder == key; });
    if (head == cap.heads.end())
        return false;
    spdlog::info("[{}] Opening the colors of {}", get_name(), key);
    // The cards are built when the page activates, after show() returns.
    colors_focus_ = head->extruder_index;
    if (!show(parent_screen)) {
        colors_focus_ = -1;
        return false;
    }
    return true;
}

void ToolheadSettingsOverlay::scroll_to_colors(int extruder_index) {
    const std::string card_name = kHeadPrefix + std::to_string(extruder_index);
    lv_obj_t* card =
        overlay_root_ ? lv_obj_find_by_name(overlay_root_, card_name.c_str()) : nullptr;
    if (lv_obj_t* row = card ? lv_obj_find_by_name(card, "colors_row") : nullptr) {
        lv_obj_update_layout(overlay_root_);
        lv_obj_scroll_to_view_recursive(row, LV_ANIM_OFF);
    }
}

bool open_head_colors(const std::string& extruder) {
    return get_toolhead_settings_overlay().show_head_colors(lv_screen_active(), extruder);
}

void ToolheadSettingsOverlay::populate() {
    lv_obj_t* list = list_.get();
    if (!list) {
        return;
    }
    helix::ui::safe_clean_children(list);

    // A printer whose command probe has not answered asks again: its heads are read-only
    // until it does.
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        nozzle_size::reprobe_size_command_if_unknown(api->get_client());
    }

    const auto inputs = nozzle_size::inputs_from_state(get_printer_state());
    const auto cap = nozzle_size::nozzle_capability(inputs);
    lv_subject_set_int(head_count_.get(), static_cast<int>(cap.heads.size()));
    const helix::ui::ToolheadArt* art = colorable_art();
    const std::string colors_options = art ? unit_color_options_text() : std::string();

    for (const auto& h : cap.heads) {
        const std::string card_name = kHeadPrefix + std::to_string(h.extruder_index);
        const std::string title = head_title(h.extruder_index, cap.heads.size());

        std::vector<std::string> labels;
        for (double mm : h.choices) {
            labels.push_back(nozzle_size::size_text_mm(mm));
        }
        const std::string size_options = join_lines(labels);
        const std::string size_value =
            h.current ? nozzle_size::size_text_mm(*h.current) : std::string("?");
        // Why a head cannot change is the plan's own refusal.
        const std::string size_note =
            h.settable ? std::string() : std::string(lv_tr(h.read_only_reason.c_str()));
        std::vector<std::string> flow_entries = h.flow_variants;
        if (flow_offset(h) != 0) {
            flow_entries.insert(flow_entries.begin(), lv_tr("Not set"));
        }
        const std::string flow_options = join_lines(flow_entries);
        const bool flow_editable = h.flow_changeable;
        const std::string flow_note = h.flow_note.empty() ? "" : lv_tr(h.flow_note.c_str());
        const float cap_mm3_s = max_flow::hotend_cap(h.extruder_index);
        const std::string max_flow_value =
            cap_mm3_s > 0.0f ? max_flow::flow_label(cap_mm3_s) : lv_tr("Not set");
        const UnitColors picked =
            art ? SettingsManager::instance().get_toolhead_colors(h.extruder) : UnitColors{};
        const UnitColors shown = art ? unit_colors_shown(picked, baked_colors(*art)) : UnitColors{};
        const auto drawn = [art](UnitColorRegion region) {
            return art && unit_color_region_drawn(art->color_regions, region) ? "1" : "0";
        };
        const std::string main_color = swatch_hex(shown.main);
        const std::string accent_color = swatch_hex(shown.accent);
        const std::string panels_color = swatch_hex(shown.panels);

        const char* attrs[] = {
            "name",
            card_name.c_str(),
            "title",
            title.c_str(),
            "size_mode",
            h.settable ? "dropdown" : "readonly",
            "size_options",
            size_options.c_str(),
            "size_value",
            size_value.c_str(),
            "size_note",
            size_note.c_str(),
            "flow_mode",
            h.flow_variants.empty() ? "none" : (flow_editable ? "dropdown" : "readonly"),
            "flow_options",
            flow_options.c_str(),
            "flow_value",
            h.flow_current.c_str(),
            "flow_note",
            flow_note.c_str(),
            "max_flow_value",
            max_flow_value.c_str(),
            "colors_mode",
            art ? "dropdown" : "none",
            "colors_options",
            colors_options.c_str(),
            "main_drawn",
            drawn(UnitColorRegion::Main),
            "main_color",
            main_color.c_str(),
            "accent_drawn",
            drawn(UnitColorRegion::Accent),
            "accent_color",
            accent_color.c_str(),
            "panels_drawn",
            drawn(UnitColorRegion::Panels),
            "panels_color",
            panels_color.c_str(),
            nullptr};
        auto* card = static_cast<lv_obj_t*>(lv_xml_create(list, "toolhead_card", attrs));
        if (!card) {
            spdlog::warn("[{}] Could not create the card for {}", get_name(), h.extruder);
            continue;
        }
        if (h.settable) {
            select_option(card, "size_row", selected_in(h.choices, h.current),
                          h.current ? nozzle_size::size_text_mm(*h.current) : std::string());
        }
        if (flow_editable) {
            const auto it =
                std::find(h.flow_variants.begin(), h.flow_variants.end(), h.flow_current);
            select_option(card, "flow_row",
                          it == h.flow_variants.end()
                              ? 0 // "Not set"
                              : static_cast<int>(std::distance(h.flow_variants.begin(), it)),
                          h.flow_current);
        }
        if (art) {
            select_option(card, "colors_row",
                          custom_colors_.count(h.extruder) ? unit_color_option_count() - 1
                                                           : unit_color_option(picked),
                          std::string());
        }
    }
    refresh_summary();
}

void ToolheadSettingsOverlay::edit_max_flow(int extruder_index) {
    if (extruder_index < 0) {
        return;
    }
    ui_keypad_config_t config{};
    config.initial_value = max_flow::hotend_cap(extruder_index);
    config.min_value = 0.0f;
    config.max_value = max_flow::kMaxSettableMm3S;
    config.allow_decimal = true;
    config.max_fraction_digits = 1;
    config.title_label = lv_tr("Max flow");
    config.unit_label = "mm³/s";
    config.default_value = 0.0f;
    // 0 clears the cap; any other value must be one the hotend could melt.
    config.validate = [](float v) -> std::string {
        if (v > 0.0f && v < max_flow::kMinSettableMm3S) {
            return fmt::format(fmt::runtime(lv_tr("Enter 0 for no cap, or at least {} mm³/s")),
                               max_flow::text_for_field(max_flow::kMinSettableMm3S));
        }
        return {};
    };
    // The overlay is a process-lifetime global; populate() finds no list once its view is gone.
    config.on_confirm = [this, extruder_index](float v) {
        max_flow::set_hotend_cap(extruder_index, v);
        populate();
    };
    ui_keypad_show(&config);
}

void ToolheadSettingsOverlay::on_colors_picked(int extruder_index, int option) {
    if (extruder_index < 0 || !colorable_art()) {
        return;
    }
    const std::string extruder = extruder_name_of(extruder_index);
    if (const auto colors = unit_colors_for_option(option)) {
        custom_colors_.erase(extruder);
        SettingsManager::instance().set_toolhead_colors(extruder, *colors);
        populate();
        return;
    }
    // Custom saves nothing: the swatches are the user's to change from what they show.
    if (option == unit_color_option_count() - 1) {
        custom_colors_.insert(extruder);
    }
}

void ToolheadSettingsOverlay::on_color_clicked(int extruder_index, UnitColorRegion region) {
    const helix::ui::ToolheadArt* art = colorable_art();
    if (extruder_index < 0 || !art) {
        return;
    }
    const std::string extruder = extruder_name_of(extruder_index);
    const UnitColors baked = baked_colors(*art);
    const UnitColors shown =
        unit_colors_shown(SettingsManager::instance().get_toolhead_colors(extruder), baked);
    // The overlay is a process-lifetime global; populate() finds no list once its view is gone.
    color_picker_.set_color_callback([this, extruder, region, baked](uint32_t rgb,
                                                                     const std::string&) {
        // Done on the color the swatch already showed saves nothing; a region still unset
        // keeps the art's own.
        if (const auto colors = unit_colors_with_pick(
                SettingsManager::instance().get_toolhead_colors(extruder), baked, region, rgb)) {
            SettingsManager::instance().set_toolhead_colors(extruder, *colors);
            populate();
        }
    });
    color_picker_.show_with_color(lv_screen_active(), shown.get(region).value_or(0));
}

nozzle_size::ChangePlan ToolheadSettingsOverlay::plan_for(const Request& request) {
    const auto inputs = nozzle_size::inputs_from_state(get_printer_state());
    return request.flow
               ? nozzle_size::plan_flow_change(inputs, request.extruder_index, request.variant)
               : nozzle_size::plan_change(inputs, request.extruder_index, request.mm);
}

void ToolheadSettingsOverlay::on_size_picked(int extruder_index, int option) {
    const auto inputs = nozzle_size::inputs_from_state(get_printer_state());
    const auto cap = nozzle_size::nozzle_capability(inputs);
    const auto* head = find_head(cap, extruder_index);
    if (!head || option < 0 || static_cast<size_t>(option) >= head->choices.size()) {
        return;
    }
    Request request;
    request.extruder_index = extruder_index;
    request.mm = head->choices[static_cast<size_t>(option)];
    apply(request,
          cap.heads.size() > 1 ? head_title(extruder_index, cap.heads.size()) : std::string());
}

void ToolheadSettingsOverlay::on_flow_picked(int extruder_index, int option) {
    const auto inputs = nozzle_size::inputs_from_state(get_printer_state());
    const auto cap = nozzle_size::nozzle_capability(inputs);
    const auto* head = find_head(cap, extruder_index);
    const int index = head ? option - flow_offset(*head) : -1;
    // The "Not set" entry is not a choice: picking it changes nothing.
    if (!head || index < 0 || static_cast<size_t>(index) >= head->flow_variants.size()) {
        return;
    }
    Request request;
    request.extruder_index = extruder_index;
    request.flow = true;
    request.variant = head->flow_variants[static_cast<size_t>(index)];
    apply(request,
          cap.heads.size() > 1 ? head_title(extruder_index, cap.heads.size()) : std::string());
}

void ToolheadSettingsOverlay::apply(const Request& request, const std::string& head_label) {
    using Kind = nozzle_size::ChangePlan::Kind;
    const nozzle_size::ChangePlan plan = plan_for(request);
    if (plan.kind == Kind::Refused) {
        ToastManager::instance().show(ToastSeverity::WARNING, lv_tr(plan.reason.c_str()), 4000);
        populate(); // put the dropdown back on what the printer has
        return;
    }
    // The answer must be to this kind of change: a printer-side command is not a config rewrite.
    Request asked = request;
    asked.kind = plan.kind;
    const auto question = nozzle_size::confirm_message(plan, request.mm);
    if (!question) {
        confirmed(asked);
        return;
    }
    const std::string title =
        head_label.empty()
            ? std::string(lv_tr("Change nozzle size?"))
            : fmt::format(fmt::runtime(lv_tr("Change nozzle size on {}?")), head_label);
    const std::string what = lv_tr(question->c_str());
    helix::ui::ConfirmOptions options;
    auto token = object_lifetime_.token();
    options.owner_token = token;
    options.on_cancel = [this]() { populate(); };
    options.on_dismiss = [this]() { populate(); };
    if (plan.kind == Kind::ConfigEdit) {
        helix::ui::confirm_config_rewrite(
            title.c_str(), what, lv_tr("Change"), [this, asked]() { confirmed(asked); }, options);
    } else {
        helix::ui::modal_confirm(
            title.c_str(), what.c_str(), ModalSeverity::Warning, lv_tr("Change"),
            [this, asked]() { confirmed(asked); }, options);
    }
}

void ToolheadSettingsOverlay::confirmed(const Request& request) {
    // The dialog may have stood open while a print started: decide again from now.
    const nozzle_size::ChangePlan plan = plan_for(request);
    if (plan.kind == nozzle_size::ChangePlan::Kind::Refused) {
        ToastManager::instance().show(ToastSeverity::WARNING, lv_tr(plan.reason.c_str()), 4000);
        populate();
        return;
    }
    if (plan.kind != request.kind) {
        // What the printer can do changed under the dialog: ask again rather than do the
        // other thing.
        ToastManager::instance().show(
            ToastSeverity::WARNING,
            lv_tr("The printer changed while you were deciding. Try again."), 4000);
        populate();
        return;
    }
    run(plan);
}

void ToolheadSettingsOverlay::run(const nozzle_size::ChangePlan& plan) {
    using Kind = nozzle_size::ChangePlan::Kind;
    if (plan.kind == Kind::StoredFlow) {
        // Kept by HelixScreen alone: no printer to reach, so nothing to wait for.
        nozzle_size::apply_stored_flow(plan);
        finish({});
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        finish(lv_tr("Not connected to the printer"));
        return;
    }
    auto token = object_lifetime_.token();
    switch (plan.kind) {
    case Kind::KlipperCommand:
        spdlog::info("[{}] {}", get_name(), plan.gcode);
        api->execute_gcode(
            plan.gcode,
            [token, this]() { token.defer("Toolhead::sent", [this]() { finish({}); }); },
            [token, this](const MoonrakerError& err) {
                token.defer("Toolhead::send_failed",
                            [this, message = err.message]() { finish(message); });
            },
            0, false, nullptr, /*caller_surfaces_errors=*/false);
        return;
    case Kind::ConfigEdit:
        spdlog::info("[{}] [{}] {} = {}", get_name(), plan.section, plan.key, plan.value);
        config_editor_.safe_multi_edit(
            *api, plan.section, {{helix::system::ConfigEdit::Type::ADD_KEY, plan.key, plan.value}},
            [token, this]() { token.defer("Toolhead::saved", [this]() { finish({}); }); },
            [token, this](const std::string& err) {
                token.defer("Toolhead::save_failed", [this, err]() { finish(err); });
            },
            // nozzle_diameter is read by the host alone, so Klipper reloads without resetting
            // the MCUs.
            helix::system::kSafeEditRestartTimeoutMs, {}, helix::system::RestartKind::Klipper);
        return;
    case Kind::ConfigThenCommand:
        spdlog::info("[{}] [{}] {} = {}, then {}", get_name(), plan.section, plan.key, plan.value,
                     plan.gcode);
        // The file first: the command only lasts until Klipper's next restart. A write that
        // fails sends nothing.
        config_editor_.safe_multi_edit(
            *api, plan.section, {{helix::system::ConfigEdit::Type::ADD_KEY, plan.key, plan.value}},
            [token, this, api, gcode = plan.gcode]() {
                token.defer("Toolhead::saved_sending",
                            [this, api, gcode]() { send_saved_size(api, gcode); });
            },
            [token, this](const std::string& err) {
                token.defer("Toolhead::save_failed", [this, err]() { finish(err); });
            },
            helix::system::kSafeEditRestartTimeoutMs, {}, helix::system::RestartKind::None);
        return;
    case Kind::VendorRpc: {
        AmsBackend* backend = AmsState::instance().get_backend();
        if (!backend) {
            finish(lv_tr("No filament system to send this to"));
            return;
        }
        const AmsError sent =
            backend->change_nozzle(plan.params, [token, this](const AmsError& result) {
                token.defer("Toolhead::vendor_done",
                            [this, error = result.success() ? std::string() : result.user_msg]() {
                                finish(error);
                            });
            });
        if (!sent.success()) {
            finish(sent.user_msg);
        }
        return;
    }
    case Kind::StoredFlow:
    case Kind::Refused:
        break;
    }
}

void ToolheadSettingsOverlay::send_saved_size(IMoonrakerAPI* saved_through,
                                              const std::string& gcode) {
    // The save took a moment: a print may have started, or another printer been
    // selected. The command goes only to the printer the file belongs to, and only
    // while it is idle; the next Klipper restart picks the saved size up either way.
    IMoonrakerAPI* api = get_moonraker_api();
    const bool printing = nozzle_size::inputs_from_state(get_printer_state()).printing;
    if (api == nullptr || api != saved_through || printing) {
        spdlog::warn("[{}] Not sending '{}': {}", get_name(), gcode,
                     printing ? "a print is running" : "the printer changed");
        finish(lv_tr("The size is saved and takes effect at the next Klipper restart."));
        return;
    }
    auto token = object_lifetime_.token();
    spdlog::info("[{}] {}", get_name(), gcode);
    api->execute_gcode(
        gcode, [token, this]() { token.defer("Toolhead::sent", [this]() { finish({}); }); },
        [token, this](const MoonrakerError& err) {
            spdlog::warn("[{}] The size is saved but the printer refused it now: {}", get_name(),
                         err.message);
            // Nothing is restarted or undone: the next Klipper restart picks the file up.
            token.defer("Toolhead::send_failed", [this]() {
                finish(lv_tr("The size is saved and takes effect at the next Klipper restart."));
            });
        },
        0, false, nullptr, /*caller_surfaces_errors=*/false);
}

void ToolheadSettingsOverlay::finish(const std::string& error) {
    if (error.empty()) {
        ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Nozzle changed"), 2500);
    } else {
        ToastManager::instance().show(ToastSeverity::ERROR, error.c_str(), 5000);
    }
    populate();
}

} // namespace helix::settings
