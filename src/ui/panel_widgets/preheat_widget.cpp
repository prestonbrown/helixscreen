// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "preheat_widget.h"

#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_overlay_temp_graph.h"
#include "ui_split_button.h"
#include "ui_temperature_utils.h"

#include "app_globals.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "core/temperature_units.h"
#include "display_numbering.h"
#include "i18n_plural.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "lvgl.h"
#include "macro_executor.h"
#include "material_settings_manager.h"
#include "observe_language.h"
#include "panel_widget_registry.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "temperature_controller.h"
#include "tool_state.h"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <memory>
#include <set>
#include <utility>

// Preset material identity comes from helix::presets (backed by
// MaterialSettingsManager), NOT a local literal table. A hardcoded copy here is
// what made this widget show/apply PLA while the filament panel — which reads
// the user's configured presets — showed the material the user actually
// assigned to the slot.
static constexpr int kPresetCount = helix::presets::kPresetCount;

namespace helix {

void register_preheat_widget() {
    register_widget_factory("preheat", [](const std::string& instance_id) {
        auto& ps = get_printer_state();
        return std::make_unique<PreheatWidget>(instance_id, ps);
    });

    lv_xml_register_event_cb(nullptr, "preheat_widget_apply_cb", PreheatWidget::preheat_apply_cb);
    lv_xml_register_event_cb(nullptr, "preheat_widget_changed_cb",
                             PreheatWidget::preheat_changed_cb);
    lv_xml_register_event_cb(nullptr, "preheat_nozzle_tap_cb", PreheatWidget::nozzle_tap_cb);
    lv_xml_register_event_cb(nullptr, "preheat_bed_tap_cb", PreheatWidget::bed_tap_cb);
    lv_xml_register_event_cb(nullptr, "preheat_tool_target_cb", PreheatWidget::tool_target_cb);
}

PreheatWidget::PreheatWidget(const std::string& instance_id, PrinterState& printer_state)
    : PanelWidget(instance_id), printer_state_(printer_state) {
    // Published before the manager parses the component, which drops a binding
    // whose subject is missing at parse time.
    tool_target_text_ = instance_subjects().add_string("tool_target_text", 64, "");
}

PreheatWidget::~PreheatWidget() {
    detach();
}

void PreheatWidget::set_config(const nlohmann::json& config) {
    config_ = config;
    if (auto index = helix::json_util::read_integer_field(config_, "material_index")) {
        selected_material_ = *index;
        if (selected_material_ < 0 || selected_material_ >= kPresetCount) {
            selected_material_ = 0;
        }
    }
}

void PreheatWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    split_btn_ = lv_obj_find_by_name(widget_obj_, "preheat_split_btn");
    if (split_btn_) {
        ui_split_button_set_selected(split_btn_, static_cast<uint32_t>(selected_material_));
        update_button_label();
    }

    // Update label when widget resizes (e.g. breakpoint change, initial layout)
    lv_obj_add_event_cb(
        widget_obj_,
        [](lv_event_t* e) {
            if (auto* self = panel_widget_from_event<PreheatWidget>(e)) {
                self->update_button_label();
            }
        },
        LV_EVENT_SIZE_CHANGED, nullptr);

    // The tool target button shows only when the printer has more than one
    // nozzle to aim a preheat at: the component binds ToolState's
    // extruder_count. Extruders, not tools: an AMS expands ToolState's tool
    // list to one entry per filament lane, and every lane on a single-hotend
    // printer shares the one heater, so "T0 / T1 / T2 / T3" would offer four
    // names for the same thing. The target and caption follow both the tool
    // list and the nozzle count: a shared-heater flip changes the count
    // without a new tool list.
    sync_tool_target();
    tools_version_obs_ = helix::ui::observe<int>(
        ToolState::instance().get_tools_version_subject(), this,
        [](PreheatWidget* self, int /*version*/) { self->sync_tool_target(); },
        ToolState::instance().get_subjects_lifetime());
    extruder_count_obs_ = helix::ui::observe<int>(
        ToolState::instance().get_extruder_count_subject(), this,
        [](PreheatWidget* self, int /*count*/) { self->sync_tool_target(); },
        ToolState::instance().get_subjects_lifetime());

    // Tint the two heater glyphs. The numbers beside them already carry the
    // 4-state thermal color, so leaving the icons flat made them disagree
    // inside a single row. Bound from widget_obj_ — the tile holds exactly one
    // of each glyph name.
    nozzle_icon_binder_.bind(widget_obj_, printer_state_, helix::HeaterType::Nozzle);
    bed_icon_binder_.bind(widget_obj_, printer_state_, helix::HeaterType::Bed);
    nozzle_icon_binder_.set_on_screen(false); // on_activate() starts the pulses
    bed_icon_binder_.set_on_screen(false);

    // Observe heater targets to toggle preheat/cooldown mode
    using helix::ui::observe;
    extruder_target_obs_ = observe<int>(
        printer_state_.temperature_state().get_active_extruder_target_subject(), this,
        [](PreheatWidget* self, int target) {
            self->cached_extruder_target_ = target;
            self->update_heater_state();
        },
        printer_state_.get_subjects_lifetime());
    bed_target_obs_ = observe<int>(
        printer_state_.temperature_state().get_bed_target_subject(bed_target_lifetime_), this,
        [](PreheatWidget* self, int target) {
            self->cached_bed_target_ = target;
            self->update_heater_state();
        },
        bed_target_lifetime_);
    language_obs_ = helix::ui::observe_language_change(this, [](PreheatWidget* self) {
        self->update_button_label();
        self->update_tool_target_label();
    });

    spdlog::debug("[PreheatWidget] Attached (material={}, tool_target={})",
                  presets::name(selected_material_), tool_target_);
}

void PreheatWidget::on_activate() {
    nozzle_icon_binder_.set_on_screen(true);
    bed_icon_binder_.set_on_screen(true);
}

void PreheatWidget::on_deactivate() {
    nozzle_icon_binder_.set_on_screen(false);
    bed_icon_binder_.set_on_screen(false);
}

void PreheatWidget::detach() {
    nozzle_icon_binder_.unbind();
    bed_icon_binder_.unbind();

    // Applying [L073]: subjects are alive during detach, use reset()
    extruder_target_obs_.reset();
    bed_target_lifetime_.reset();
    bed_target_obs_.reset();
    language_obs_.reset();
    tools_version_obs_.reset();
    extruder_count_obs_.reset();

    split_btn_ = nullptr;
    widget_obj_ = nullptr;
    parent_screen_ = nullptr;

    spdlog::debug("[PreheatWidget] Detached");
}

PreheatWidget::PreheatTargets PreheatWidget::targets_for_slot(int slot) {
    // What the slot prints at: its branded product, otherwise its material with
    // the user's override folded in.
    const auto temps = presets::slot_temps(slot);
    if (!temps) {
        return {};
    }
    return {temps->nozzle, temps->bed, temps->chamber};
}

std::string PreheatWidget::label_for_slot(int slot, bool heaters_active, int32_t width_px) {
    if (heaters_active) {
        return lv_tr("Cool Down");
    }

    const std::string material_name = presets::name(slot);
    const PreheatTargets t = targets_for_slot(slot);

    char label[64];
    if (width_px > 0 && width_px < 280) {
        // Narrow (2-col): just material name
        std::snprintf(label, sizeof(label), "%s", material_name.c_str());
    } else if (t.nozzle > 0 && t.bed > 0) {
        // Wide (3-col+): material + target temps
        std::snprintf(label, sizeof(label), lv_tr("Preheat %s (%d/%d)"), material_name.c_str(),
                      t.nozzle, t.bed);
    } else {
        std::snprintf(label, sizeof(label), lv_tr("Preheat %s"), material_name.c_str());
    }
    return label;
}

void PreheatWidget::update_button_label() {
    if (!split_btn_)
        return;

    const int32_t w = widget_obj_ ? lv_obj_get_width(widget_obj_) : 0;
    ui_split_button_set_text(split_btn_,
                             label_for_slot(selected_material_, heaters_active_, w).c_str());
}

void PreheatWidget::update_heater_state() {
    bool active = (cached_extruder_target_ > 0 || cached_bed_target_ > 0);
    if (active != heaters_active_) {
        heaters_active_ = active;
        update_button_label();
        spdlog::debug("[PreheatWidget] Heaters {} (extruder_target={}, bed_target={})",
                      active ? "active" : "inactive", cached_extruder_target_, cached_bed_target_);
    }
}

void PreheatWidget::sync_tool_target() {
    // tool_target_ outlives any one attach and any one head list, so a head it
    // names can be gone: aim at all of them again.
    if (tool_target_ >= ToolState::instance().extruder_count()) {
        tool_target_ = -1;
    }
    update_tool_target_label();
}

void PreheatWidget::update_tool_target_label() {
    // Holds a head's name, a translated noun plus a number:
    // Russian renders LaneNoun::Toolhead as "Печатающая головка 16" at 38 bytes.
    char label[64];
    if (tool_target_ == -1) {
        // The number of nozzles "All" will heat, which is what
        // collect_preheat_heaters() resolves to once lanes sharing a heater
        // collapse, not the lane count.
        std::snprintf(label, sizeof(label), "%s (%d)", lv_tr("All"),
                      ToolState::instance().extruder_count());
    } else if (const std::string head = target_head_label(); !head.empty()) {
        std::snprintf(label, sizeof(label), "%s", head.c_str());
    } else {
        label[0] = '\0';
    }
    lv_subject_set_string(tool_target_text_, label);
}

void PreheatWidget::handle_selection_changed() {
    if (!split_btn_)
        return;

    uint32_t idx = ui_split_button_get_selected(split_btn_);
    if (idx < static_cast<uint32_t>(kPresetCount)) {
        selected_material_ = static_cast<int>(idx);
        update_button_label();

        nlohmann::json new_config = config_;
        new_config["material_index"] = selected_material_;
        save_widget_config(new_config);
        config_ = new_config;

        spdlog::info("[PreheatWidget] Material changed to {}", presets::name(selected_material_));
    }
}

void PreheatWidget::set_temperatures(int nozzle, int bed, int chamber) {
    auto* c = get_temperature_controller();
    if (!c)
        return;
    c->set_target(helix::HeaterType::Nozzle, static_cast<double>(nozzle),
                  {.toast = true, .on_success = [nozzle]() {
                       NOTIFY_SUCCESS(lv_tr("Nozzle target set to {}"),
                                      helix::units::format_display_temp(nozzle));
                   }});
    send_bed_and_chamber(bed, chamber);
}

bool PreheatWidget::send_bed_and_chamber(int bed, int chamber) {
    auto* c = get_temperature_controller();
    if (!c) {
        return false;
    }
    // With "Material presets heat the bed and chamber" off, a preset heats the
    // nozzle alone.
    const auto targets = presets::heater_targets(
        bed, presets::chamber_request(chamber, printer_state_.temperature_state()));
    if (targets.bed) {
        c->set_target(helix::HeaterType::Bed, static_cast<double>(*targets.bed),
                      {.toast = true, .on_success = [t = *targets.bed]() {
                           NOTIFY_SUCCESS(lv_tr("Bed target set to {}"),
                                          helix::units::format_display_temp(t));
                       }});
    }
    if (targets.chamber) {
        c->set_target(helix::HeaterType::Chamber, static_cast<double>(*targets.chamber),
                      {.toast = true, .on_success = [t = *targets.chamber]() {
                           NOTIFY_SUCCESS(lv_tr("Chamber target set to {}"),
                                          helix::units::format_display_temp(t));
                       }});
    }
    return targets.bed.has_value();
}

void PreheatWidget::handle_apply() {
    if (heaters_active_) {
        handle_cooldown();
        return;
    }

    const std::string material_name = presets::name(selected_material_);
    if (!presets::slot_temps(selected_material_)) {
        spdlog::error("[PreheatWidget] Material '{}' not found", material_name);
        return;
    }

    auto* api = get_moonraker_api();
    if (!api) {
        spdlog::warn("[PreheatWidget] No IMoonrakerAPI available");
        return;
    }

    const auto& hw = printer_state_.get_discovery();
    execute_material_preheat(
        api,
        // The row a preset's macro is read from, which is not always the
        // preset's own material: the generic ABS button stands for ASA too.
        plan_material_preheat(MaterialSettingsManager::instance().find_override_for_material(
                                  presets::macro_material(selected_material_)),
                              hw, printer_state_.print_state().get_print_lifecycle()),
        [this, &material_name]() {
            // Use the same targets as the label, including material overrides.
            const PreheatTargets t = targets_for_slot(selected_material_);
            // Multiple lanes sharing one hotend still use the active nozzle.
            if (ToolState::instance().has_multiple_extruders()) {
                set_temperatures_multi(t.nozzle, t.bed, t.chamber);
            } else {
                set_temperatures(t.nozzle, t.bed, t.chamber);
            }
            spdlog::info("[PreheatWidget] Preheat {} applied (nozzle={}°C, bed={}°C, "
                         "chamber={}°C, tool_target={})",
                         material_name, t.nozzle, t.bed, t.chamber, tool_target_);
        },
        "[PreheatWidget]", hw);
}

void PreheatWidget::handle_cooldown() {
    auto* api = get_moonraker_api();
    if (!api) {
        spdlog::warn("[PreheatWidget] No IMoonrakerAPI available for cooldown");
        return;
    }

    const std::string gcode =
        helix::ui::temperature::resolve_cooldown_gcode(printer_state_.temperature_state());
    spdlog::info("[PreheatWidget] Cooldown requested - executing: {}", gcode);
    api->execute_gcode(
        gcode, []() { helix::notify_tr(ToastSeverity::SUCCESS, TR_NOOP("Heaters off")); },
        [](const MoonrakerError& error) {
            helix::notify_error_tr(TR_NOOP("Failed to cool down: {}"), error);
        });
}

void PreheatWidget::handle_nozzle_tap() {
    spdlog::info("[PreheatWidget] Nozzle tapped - opening temp graph overlay");
    get_global_temp_graph_overlay().open(TempGraphOverlay::Mode::Nozzle, parent_screen_);
}

void PreheatWidget::handle_bed_tap() {
    spdlog::info("[PreheatWidget] Bed tapped - opening temp graph overlay");
    get_global_temp_graph_overlay().open(TempGraphOverlay::Mode::Bed, parent_screen_);
}

// Multi-tool preheat logic

std::vector<std::string> PreheatWidget::collect_preheat_heaters(const std::vector<ToolInfo>& tools,
                                                                int tool_target) {
    std::vector<std::string> heaters;

    if (tool_target == -1) {
        // Heat every distinct heater, in tool order. Duplicates collapse:
        // set_ams_topology() expands the tool list to one entry per filament
        // lane, and every lane on a single-hotend printer resolves to the same
        // heater. Without the collapse a 4-lane AMS sent the same target four
        // times and the confirmation toast reported "all 4 tools".
        std::set<std::string> seen;
        for (const auto& tool : tools) {
            if (!tool.extruder_name && !tool.heater_name) {
                continue;
            }
            std::string heater = tool.effective_heater();
            if (seen.insert(heater).second) {
                heaters.push_back(std::move(heater));
            }
        }
    } else if (tool_target >= 0 && tool_target < static_cast<int>(tools.size())) {
        const auto& tool = tools[tool_target];
        if (tool.extruder_name || tool.heater_name) {
            heaters.push_back(tool.effective_heater());
        }
    }

    return heaters;
}

void PreheatWidget::set_temperatures_multi(int nozzle, int bed, int chamber) {
    auto* c = get_temperature_controller();
    if (!c)
        return;
    const auto& tools = ToolState::instance().tools();
    const int target_tool = target_tool_index();
    auto heaters = collect_preheat_heaters(tools, target_tool);

    // A refusal (the filament system will not heat the nozzle now) reports
    // through on_error before set_target() returns, so the summary below can
    // tell it from a send that went out.
    auto refused = std::make_shared<bool>(false);
    for (const auto& heater : heaters) {
        spdlog::debug("[PreheatWidget] Setting {} to {}°C", heater, nozzle);
        c->set_target(
            heater, static_cast<double>(nozzle),
            {.toast = false,
             .on_success =
                 [heater, nozzle]() {
                     spdlog::info("[PreheatWidget] {} target set to {}°C", heater, nozzle);
                 },
             .on_error =
                 [heater, refused](const MoonrakerError& error) {
                     *refused = true;
                     helix::notify_error_tr(TR_NOOP("Failed to set {} temp: {}"), heater, error);
                 }});
    }

    const bool bed_sent = send_bed_and_chamber(bed, chamber);

    if (*refused) {
        return;
    }
    int tool_count = static_cast<int>(heaters.size());
    // One literal per message: the extractor cannot see keys chosen inside a
    // ternary.
    if (tool_target_ == -1 && bed_sent) {
        NOTIFY_SUCCESS(fmt::runtime(helix::ui::tr_plural(nullptr, "Preheat: all {} tools + bed set",
                                                         static_cast<uint64_t>(tool_count))),
                       tool_count);
    } else if (tool_target_ == -1) {
        NOTIFY_SUCCESS(fmt::runtime(helix::ui::tr_plural(nullptr, "Preheat: all {} tools set",
                                                         static_cast<uint64_t>(tool_count))),
                       tool_count);
    } else if (target_tool >= 0 && bed_sent) {
        NOTIFY_SUCCESS(lv_tr("Preheat: {} + bed set"), target_head_label());
    } else if (target_tool >= 0) {
        NOTIFY_SUCCESS(lv_tr("Preheat: {} set"), target_head_label());
    }
}

int PreheatWidget::target_tool_index() const {
    if (tool_target_ < 0)
        return -1;
    const auto heads = ToolState::instance().heated_heads();
    if (tool_target_ >= static_cast<int>(heads.size()))
        return -1;
    // The same tool a tap on the head in the tool switcher sends, so a hub-fed
    // head heats and announces through the lane it holds.
    return heads[static_cast<size_t>(tool_target_)].representative_tool(
        ToolState::instance().active_tool_index());
}

std::string PreheatWidget::target_head_label() const {
    if (tool_target_ < 0)
        return {};
    const auto& ts = ToolState::instance();
    const auto heads = ts.heated_heads();
    if (tool_target_ >= static_cast<int>(heads.size()))
        return {};
    return helix::ui::active_head_name_label(
        ts.head_identity(heads[static_cast<size_t>(tool_target_)]));
}

void PreheatWidget::cycle_tool_target() {
    // Cycles over heated nozzles, not lanes: tool_target_ indexes the heads a
    // heater target can be aimed at.
    int tool_count = static_cast<int>(ToolState::instance().heated_heads().size());
    if (tool_count <= 1) {
        tool_target_ = -1; // Single nozzle, always "all"
        return;
    }

    if (tool_target_ == -1) {
        tool_target_ = 0;
    } else if (tool_target_ + 1 >= tool_count) {
        tool_target_ = -1;
    } else {
        tool_target_++;
    }

    spdlog::info("[PreheatWidget] Tool target cycled to {}", tool_target_);
}

void PreheatWidget::tool_target_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PreheatWidget] tool_target_cb");
    if (auto* self = panel_widget_from_event<PreheatWidget>(e)) {
        self->cycle_tool_target();
        self->update_tool_target_label();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PreheatWidget::preheat_apply_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PreheatWidget] preheat_apply_cb");
    if (auto* self = panel_widget_from_event<PreheatWidget>(e)) {
        self->record_interaction();
        self->handle_apply();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PreheatWidget::preheat_changed_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PreheatWidget] preheat_changed_cb");
    if (auto* self = panel_widget_from_event<PreheatWidget>(e)) {
        self->handle_selection_changed();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PreheatWidget::nozzle_tap_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PreheatWidget] nozzle_tap_cb");
    if (auto* self = panel_widget_from_event<PreheatWidget>(e)) {
        self->handle_nozzle_tap();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PreheatWidget::bed_tap_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PreheatWidget] bed_tap_cb");
    if (auto* self = panel_widget_from_event<PreheatWidget>(e)) {
        self->handle_bed_tap();
    }
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace helix
