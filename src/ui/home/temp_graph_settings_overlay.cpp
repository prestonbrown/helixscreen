// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "temp_graph_settings_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "core/subject.h"
#include "helix/xml/indexed_subject_pool.h"
#include "helix_psram_attr.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "lvgl.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "sort_small.h"
#include "src/ui/panel_widgets/temp_graph_widget.h"
#include "temp_graph_palette.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix {

namespace {

using helix::xml::IndexedSubjectPool;

// The rows, one slot per series: name, palette colour and on/off flag, bound by
// temp_graph_series_row.
IndexedSubjectPool s_cfg_name{"temp_graph_cfg", IndexedSubjectPool::Type::String, 96, "_name"};
IndexedSubjectPool s_cfg_color{"temp_graph_cfg", IndexedSubjectPool::Type::Color, 0, "_color"};
IndexedSubjectPool s_cfg_on{"temp_graph_cfg", IndexedSubjectPool::Type::Int, 0, "_on"};
HELIX_PSRAM_BSS helix::Subject s_cfg_count_subject{};
HELIX_PSRAM_BSS helix::Subject s_cfg_follow_subject{};
// Follow the active tool (1/0), and whether the printer has nozzles to choose
// between (1 shows that row).
HELIX_PSRAM_BSS helix::Subject s_cfg_follow_tool_subject{};
HELIX_PSRAM_BSS helix::Subject s_cfg_multi_tool_subject{};
// Per row, 1 for a nozzle: following the active tool overrides its switch.
IndexedSubjectPool s_cfg_nozzle{"temp_graph_cfg", IndexedSubjectPool::Type::Int, 0, "_nozzle"};
helix::WidgetSubjects s_cfg_subjects{"TempGraphConfigSubjects"};

void temp_graph_config_init_subjects() {
    s_cfg_subjects.ensure_init(
        [] {
            s_cfg_count_subject.init_int(0);
            s_cfg_subjects.publish("temp_graph_cfg_rows", &s_cfg_count_subject);
            s_cfg_follow_subject.init_int(0);
            s_cfg_subjects.publish("temp_graph_cfg_follow", &s_cfg_follow_subject);
            s_cfg_follow_tool_subject.init_int(0);
            s_cfg_subjects.publish("temp_graph_cfg_follow_tool", &s_cfg_follow_tool_subject);
            s_cfg_multi_tool_subject.init_int(0);
            s_cfg_subjects.publish("temp_graph_cfg_multi_tool", &s_cfg_multi_tool_subject);
        },
        [] {
            s_cfg_name.reclaim();
            s_cfg_color.reclaim();
            s_cfg_on.reclaim();
            s_cfg_nozzle.reclaim();
        });
}

/// The swatch as the graph draws it; a row is saved as temp_graph_series_hex().
uint32_t series_rgb(int color_idx) {
    return lv_color_to_u32(temp_graph_series_color(color_idx)) & 0xFFFFFF;
}

} // namespace

TempGraphSettingsOverlay::~TempGraphSettingsOverlay() {
    preview_.stop();
}

void TempGraphSettingsOverlay::edit(const std::string& panel_id, const std::string& widget_id,
                                    const nlohmann::json& config) {
    panel_id_ = panel_id;
    widget_id_ = widget_id;
    config_ = config.is_object() ? config : nlohmann::json::object();
}

void TempGraphSettingsOverlay::init_subjects() {
    temp_graph_config_init_subjects();
}

void TempGraphSettingsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"temp_graph_series_swatch_cb",
         [](lv_event_t* e) {
             // XML event user_data is the row's index as a string.
             auto* self = from_event<TempGraphSettingsOverlay>(e);
             if (const auto index = helix::ui::event_user_int(e); self && index && *index >= 0) {
                 self->cycle_color(static_cast<size_t>(*index));
             }
         }},
        {"temp_graph_series_switch_cb",
         [](lv_event_t* e) {
             auto* self = from_event<TempGraphSettingsOverlay>(e);
             auto* sw = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             if (const auto index = helix::ui::event_user_int(e);
                 self && sw && index && *index >= 0) {
                 self->set_series_on(static_cast<size_t>(*index),
                                     lv_obj_has_state(sw, LV_STATE_CHECKED));
             }
         }},
        {"temp_graph_follow_switch_cb",
         [](lv_event_t* e) {
             auto* self = from_event<TempGraphSettingsOverlay>(e);
             auto* sw = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             if (self && sw) {
                 self->set_follow(lv_obj_has_state(sw, LV_STATE_CHECKED));
             }
         }},
        {"temp_graph_follow_tool_switch_cb",
         [](lv_event_t* e) {
             auto* self = from_event<TempGraphSettingsOverlay>(e);
             auto* sw = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             if (self && sw) {
                 self->set_follow_tool(lv_obj_has_state(sw, LV_STATE_CHECKED));
             }
         }},
    });
}

lv_obj_t* TempGraphSettingsOverlay::create(lv_obj_t* parent) {
    // The rows are published before the dialog is built, so the XML <repeat>
    // expands with them in place.
    populate_sensor_list();
    lv_subject_set_int(&s_cfg_follow_subject,
                       helix::json_util::safe_bool(config_, "follow_overlay", false) ? 1 : 0);
    const bool multi_tool = get_printer_state().temperature_state().extruder_count() > 1;
    lv_subject_set_int(&s_cfg_follow_tool_subject,
                       multi_tool && TempGraphWidget::config_follows_active_tool(config_) ? 1 : 0);
    lv_subject_set_int(&s_cfg_multi_tool_subject, multi_tool ? 1 : 0);
    return OverlayBase::create(parent);
}

void TempGraphSettingsOverlay::before_show() {
    show_preview();
    spdlog::debug("[{}] Editing '{}' with {} sensor rows", get_name(), widget_id_, rows_.size());
}

void TempGraphSettingsOverlay::repopulate() {
    // A rebuilt tree (a rotation) has an empty frame again.
    show_preview();
}

void TempGraphSettingsOverlay::on_activate() {
    OverlayBase::on_activate();
    preview_.resume();
}

void TempGraphSettingsOverlay::on_deactivating(DeactivateReason /*reason*/) {
    preview_.pause();
}

void TempGraphSettingsOverlay::on_ui_destroyed() {
    preview_.stop();
}

void TempGraphSettingsOverlay::on_dismissed() {
    preview_.stop();
}

void TempGraphSettingsOverlay::show_preview() {
    lv_obj_t* frame =
        overlay_root_ ? lv_obj_find_by_name(overlay_root_, "graph_preview_frame") : nullptr;
    if (frame) {
        preview_.show(frame, "temp_graph", build_config());
    }
}

nlohmann::json TempGraphSettingsOverlay::build_config() const {
    nlohmann::json sensors = nlohmann::json::array();
    for (size_t i = 0; i < rows_.size(); ++i) {
        const auto& row = rows_[i];
        sensors.push_back(TempGraphWidget::sensor_row(row.name,
                                                      lv_subject_get_int(s_cfg_on.at(i)) != 0,
                                                      temp_graph_series_hex(row.color_idx)));
    }

    nlohmann::json config = config_;
    config["sensors"] = sensors;
    config["follow_overlay"] = lv_subject_get_int(&s_cfg_follow_subject) != 0;
    // Off, the nozzles' own switches decide which draw.
    if (lv_subject_get_int(&s_cfg_follow_tool_subject) != 0) {
        config[TempGraphWidget::kNozzleToolKey] = TempGraphWidget::kFollowActiveTool;
    } else {
        config.erase(TempGraphWidget::kNozzleToolKey);
    }
    return config;
}

void TempGraphSettingsOverlay::apply() {
    nlohmann::json config = build_config();
    PanelWidgetManager::instance().save_widget_config(panel_id_, widget_id_, config);
    preview_.apply(config);
    config_ = std::move(config);
    spdlog::info("[{}] Saved '{}' with {} sensors", get_name(), widget_id_, rows_.size());
}

void TempGraphSettingsOverlay::populate_sensor_list() {
    rows_.clear();

    if (!helix::json_util::find_array(config_, "sensors"))
        config_["sensors"] = nlohmann::json::array();

    // Modal-time safety net: TempGraphWidget::attach already auto-upgrades on
    // first run after extruder discovery, but if a widget was created and
    // configured pre-discovery the user may still see only the legacy entry
    // when reopening this modal. Add the missing rows as enabled=false so the
    // currently visible curves don't change, then normalize ordering.
    TempGraphWidget::merge_discovered_extruders(config_, /*enabled=*/false);

    // Partition: extruders (sorted by name) first, then the rest in
    // original order. stable_partition preserves the trailing entries'
    // sequence so heater_bed / chamber / aux sensors stay where the user
    // left them.
    {
        auto& arr = config_["sensors"];
        auto entry_is_extruder = [](const nlohmann::json& entry) {
            auto name = helix::json_util::read_field<std::string>(entry, "name");
            return name && get_printer_state().temperature_state().is_nozzle_heater(*name);
        };
        auto split = std::stable_partition(arr.begin(), arr.end(), entry_is_extruder);
        helix::sort_small(arr.begin(), split, [](const nlohmann::json& a, const nlohmann::json& b) {
            return helix::json_util::read_field<std::string>(a, "name").value_or("") <
                   helix::json_util::read_field<std::string>(b, "name").value_or("");
        });
    }

    std::vector<bool> enabled;
    const auto& sensors = config_["sensors"];
    for (size_t i = 0; i < sensors.size(); ++i) {
        const auto& entry = sensors[i];
        auto name = helix::json_util::read_field<std::string>(entry, "name");
        if (!name)
            continue;

        SensorRow row;
        row.name = std::move(*name);
        row.display = TempGraphWidget::sensor_display_name(row.name);

        if (auto color = helix::json_util::read_integer_field(entry, "color")) {
            uint32_t cfg_hex = static_cast<uint32_t>(*color);
            lv_color_t cfg_color = lv_color_hex(cfg_hex);
            const int slot = temp_graph_series_index(cfg_color);
            row.color_idx = slot >= 0 ? slot : static_cast<int>(i) % kTempGraphPaletteSize;
        } else {
            row.color_idx = static_cast<int>(i) % kTempGraphPaletteSize;
        }

        enabled.push_back(helix::json_util::safe_bool(entry, "enabled", true));
        rows_.push_back(std::move(row));
    }

    s_cfg_name.ensure_size(rows_.size());
    s_cfg_color.ensure_size(rows_.size());
    s_cfg_on.ensure_size(rows_.size());
    s_cfg_nozzle.ensure_size(rows_.size());
    for (size_t i = 0; i < rows_.size(); ++i) {
        s_cfg_nozzle.set_int(
            i, get_printer_state().temperature_state().is_nozzle_heater(rows_[i].name) ? 1 : 0);
        s_cfg_name.set_string(i, rows_[i].display);
        s_cfg_color.set_color(i, series_rgb(rows_[i].color_idx));
        s_cfg_on.set_int(i, enabled[i] ? 1 : 0);
    }
    // The count goes last: it drives the XML <repeat>, whose rows read the
    // other subjects as they are created.
    lv_subject_set_int(&s_cfg_count_subject, static_cast<int>(rows_.size()));
}

void TempGraphSettingsOverlay::cycle_color(size_t idx) {
    if (idx >= rows_.size())
        return;
    auto& row = rows_[idx];
    row.color_idx = (row.color_idx + 1) % kTempGraphPaletteSize;
    s_cfg_color.set_color(idx, series_rgb(row.color_idx));
    apply();
}

void TempGraphSettingsOverlay::set_series_on(size_t idx, bool on) {
    if (idx >= rows_.size())
        return;
    s_cfg_on.set_int(idx, on ? 1 : 0);
    apply();
}

void TempGraphSettingsOverlay::set_follow(bool on) {
    lv_subject_set_int(&s_cfg_follow_subject, on ? 1 : 0);
    apply();
}

void TempGraphSettingsOverlay::set_follow_tool(bool on) {
    lv_subject_set_int(&s_cfg_follow_tool_subject, on ? 1 : 0);
    apply();
}

} // namespace helix
