// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "temp_graph_widget.h"

#include "ui_next_tick.h"
#include "ui_overlay_temp_graph.h"
#include "ui_swatch.h"
#include "ui_temperature_utils.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "display_numbering.h"
#include "hardware_object_table.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix/xml/indexed_subject_pool.h"
#include "helix_psram_attr.h"
#include "humidity_sensor_types.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "lvgl.h"
#include "observe_language.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "sort_small.h"
#include "temperature_sensor_manager.h"
#include "theme_manager.h"
#include "tool_state.h"
#include "widget_subjects.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <set>
#include <vector>

namespace helix {

void register_temp_graph_widget() {
    register_widget_factory(
        "temp_graph", [](const std::string& id) { return std::make_unique<TempGraphWidget>(id); });

    lv_xml_register_event_cb(nullptr, "on_temp_graph_widget_clicked",
                             TempGraphWidget::on_temp_graph_widget_clicked);
    lv_xml_register_event_cb(nullptr, "temp_graph_series_swatch_cb",
                             TempGraphWidget::config_swatch_cb);
    lv_xml_register_event_cb(nullptr, "temp_graph_series_switch_cb",
                             TempGraphWidget::config_series_switch_cb);
    lv_xml_register_event_cb(nullptr, "temp_graph_follow_switch_cb",
                             TempGraphWidget::config_follow_switch_cb);
    lv_xml_register_event_cb(nullptr, "temp_graph_follow_tool_switch_cb",
                             TempGraphWidget::config_follow_tool_switch_cb);
}

} // namespace helix

using namespace helix;

// Construction / Destruction

TempGraphWidget::TempGraphWidget(const std::string& instance_id) : instance_id_(instance_id) {
    spdlog::debug("[TempGraphWidget] Created instance '{}'", instance_id_);
}

TempGraphWidget::~TempGraphWidget() {
    // Unconditional: detach() nulls widget_obj_, so gating the cancel on it
    // would leave a queued async pointing at this object after a detach.
    cancel_discovery_rebuild();
    if (widget_obj_) {
        detach();
    }
}

// PanelWidget interface

std::string TempGraphWidget::get_component_name() const {
    return "panel_widget_temp_graph";
}

namespace {

/// The config key and value that make a graph follow the active tool: the Print
/// Status widget's nozzle choice.
constexpr const char* kNozzleToolKey = "nozzle_tool_override";
constexpr const char* kFollowActiveTool = "auto";

bool config_follows_active_tool(const nlohmann::json& config) {
    return config.is_object() &&
           helix::json_util::read_field<std::string>(config, kNozzleToolKey) == kFollowActiveTool;
}

} // namespace

void TempGraphWidget::set_config(const nlohmann::json& config) {
    config_ = config;
    follow_overlay_ =
        config.is_object() && helix::json_util::safe_bool(config, "follow_overlay", false);
    follow_active_tool_ = config_follows_active_tool(config);
    // A config from outside (saved, or the dialog's) keeps its own choices.
    default_config_built_ = false;
}

bool TempGraphWidget::follows_active_tool() const {
    return follow_active_tool_ && get_printer_state().temperature_state().extruder_count() > 1;
}

bool TempGraphWidget::adopt_follow_default() {
    if (!default_config_built_ || config_.contains(kNozzleToolKey) ||
        get_printer_state().temperature_state().extruder_count() <= 1) {
        return false;
    }
    config_[kNozzleToolKey] = kFollowActiveTool;
    follow_active_tool_ = true;
    return true;
}

void TempGraphWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    if (config_.empty() || !config_.contains("sensors")) {
        build_default_config();
    }

    // Auto-upgrade older configs that pre-date extruder discovery (only the
    // legacy single "extruder" entry was added). Without this, a widget that
    // was first attached before the printer connected stays stuck on a single
    // nozzle even after a multi-tool printer is discovered. New entries are
    // enabled=true so users actually see their nozzles; existing rows are
    // never modified so an explicit disable choice is preserved.
    const bool merged = merge_discovered_extruders(config_, true);
    if (adopt_follow_default() || merged) {
        save_widget_config(config_);
        spdlog::info("[TempGraphWidget] '{}' auto-upgraded config with discovered extruders",
                     instance_id_);
    }

    // Seed features from the measured 800x480 two-span (colspan=2/rowspan=2)
    // extents — a stand-in until the first real on_size_changed() call
    // supplies this instance's actual pixel size. 233x230 against that panel's
    // bands yields everything but READOUTS, which needs the widest band. The
    // exact mask never reaches the screen: PanelWidgetManager
    // calls on_size_changed() with this instance's real pixel extents
    // immediately after attach() returns, in the same synchronous loop
    // iteration and before any paint (panel_widget_manager.cpp#announce_tile_size), so
    // this seed only lives for the width of that one function call.
    constexpr int kSeedWidthPx = 233;
    constexpr int kSeedHeightPx = 230;

    TempGraphControllerConfig ctrl_config;
    ctrl_config.point_count = 300; // 15-minute window (one point per 3 s), matching the mini graph
    ctrl_config.axis_size = "xs";
    ctrl_config.initial_features = features_for_size(kSeedWidthPx, kSeedHeightPx);
    // Uses default TempGraphScaleParams (same as mini graph and overlay)
    followed_extruder_ = followed_extruder();
    ctrl_config.series = build_series_from_config();
    applied_visibility_signature_ = current_visibility_signature();

    controller_ = std::make_unique<TempGraphController>(widget_obj_, std::move(ctrl_config));
    // Live only while the panel shows it: attach() also runs on rebuilds under
    // an overlay and for pages that are not on screen, and on_activate() resumes.
    if (!active_)
        controller_->pause();

    // Discovery lands after the WebSocket connects, which is later than the
    // startup attach of a dashboard widget. When it adds extruders this config
    // has never seen, the series list itself is short a curve — the controller's
    // own discovery retry only re-resolves series that already exist. Capture
    // the current version so the immediate registration callback is a no-op.
    {
        auto& ps = get_printer_state();
        if (auto* version_subj = ps.temperature_state().get_extruder_version_subject()) {
            int initial_version = lv_subject_get_int(version_subj);
            extruder_version_observer_ = helix::ui::observe<int>(
                version_subj, this,
                [initial_version](TempGraphWidget* self, int version) {
                    if (version == initial_version)
                        return; // Series were built against this version already
                    // A rediscovery that changes the tool count can rename an
                    // extruder ("Nozzle" to "Nozzle 1").
                    self->refresh_series_names();
                    self->schedule_discovery_rebuild();
                },
                ps.get_subjects_lifetime());
        }
    }

    // Bed and chamber are named here, not by the printer layer.
    language_observer_ = helix::ui::observe_language_change(
        this, [](TempGraphWidget* self) { self->refresh_series_names(); });
    // Extruder series are named "Nozzle 2" or "Nozzle T1" by the tool number style.
    auto& settings = helix::SettingsManager::instance();
    tool_number_style_observer_ = helix::ui::observe_int_change(
        settings.subject_tool_number_style(), settings.get_subjects_lifetime(), this,
        [](TempGraphWidget* self) { self->refresh_series_names(); });
    // A lane rig's nozzles are named by their heads, which a tool list rebuild
    // moves. A follow-active-tool graph draws the mounted tool's nozzle.
    if (ToolState::instance().subjects_initialized()) {
        tools_version_observer_ = helix::ui::observe<int>(
            ToolState::instance().get_tools_version_subject(), this,
            [](TempGraphWidget* self, int) {
                self->refresh_series_names();
                // A rebuilt tool list can map the active tool to another extruder.
                self->apply_followed_tool();
            },
            ToolState::instance().get_subjects_lifetime());
        active_tool_observer_ = helix::ui::observe<int>(
            ToolState::instance().get_active_tool_subject(), this,
            [](TempGraphWidget* self, int) { self->apply_followed_tool(); },
            ToolState::instance().get_subjects_lifetime());
    }

    // The graph is `merges_into_card = false` — it reads as its own panel, not
    // as one tile in a fused run — so it supplies its own surface. Use the
    // shared Card style rather than painting card_bg directly: a raw card_bg
    // fill has no radius, so it draws square corners wherever it sits against
    // the rounded cards around it.
    lv_obj_add_style(widget_obj_, ThemeManager::instance().get_style(StyleRole::Card),
                     LV_PART_MAIN);

    spdlog::debug("[TempGraphWidget] Attached '{}' (seed {}x{}px)", instance_id_, kSeedWidthPx,
                  kSeedHeightPx);
}

void TempGraphWidget::detach() {
    cancel_discovery_rebuild();
    extruder_version_observer_.reset();
    language_observer_.reset();
    tool_number_style_observer_.reset();
    tools_version_observer_.reset();
    active_tool_observer_.reset();
    controller_.reset();

    widget_obj_ = nullptr;
    parent_screen_ = nullptr;

    spdlog::debug("[TempGraphWidget] Detached '{}'", instance_id_);
}

void TempGraphWidget::on_size_changed(int colspan, int rowspan, int width_px, int height_px) {
    if (controller_) {
        uint32_t features = features_for_size(width_px, height_px);
        controller_->set_features(features);
        spdlog::debug("[TempGraphWidget] '{}' resized to {}x{} ({}x{}px), features=0x{:x}",
                      instance_id_, colspan, rowspan, width_px, height_px, features);
    }
}

void TempGraphWidget::on_activate() {
    active_ = true;
    if (controller_)
        controller_->resume();

    // Follow mode: rebuild if the overlay's visibility snapshot drifted while
    // the user was on the full-screen graph.
    if (!follow_overlay_ || !widget_obj_ || !parent_screen_)
        return;
    if (current_visibility_signature() == applied_visibility_signature_)
        return;

    rebuild_in_place();
}

// Off screen, or under an overlay, the graph takes no live samples: each one
// invalidates the chart, and that redraw merges with whatever the overlay is
// redrawing and drags the panel beneath it into every frame. resume() backfills.
void TempGraphWidget::on_deactivate() {
    active_ = false;
    if (controller_)
        controller_->pause();
}

void TempGraphWidget::refresh_series_names() {
    const nlohmann::json* sensors = helix::json_util::find_array(config_, "sensors");
    if (!controller_ || !sensors) {
        return;
    }
    for (const auto& entry : *sensors) {
        if (auto name = helix::json_util::read_field<std::string>(entry, "name")) {
            controller_->set_series_name(*name, TempGraphConfigModal::sensor_display_name(*name));
        }
    }
}

void TempGraphWidget::rebuild_in_place() {
    // detach() nulls the members, and a panel rebuild between modal-open and
    // save can free the container too (bundle RP293UCW): handles read nullptr then.
    const helix::ui::WeakWidget current_widget(widget_obj_);
    const helix::ui::WeakWidget current_parent(parent_screen_);
    detach();
    if (!current_widget) {
        spdlog::warn("[TempGraphWidget] '{}' rebuild: widget container gone, skipping reattach",
                     instance_id_);
        return;
    }
    attach(current_widget, current_parent);
}

void TempGraphWidget::apply_config_save(const nlohmann::json& new_config) {
    set_config(new_config);
    save_widget_config(config_);
    rebuild_in_place();
}

void TempGraphWidget::schedule_discovery_rebuild() {
    if (discovery_rebuild_pending_) {
        return; // Already queued — collapse the burst into one rebuild
    }
    discovery_rebuild_pending_ = true;
    helix::ui::run_next_tick(discovery_rebuild_guard_.token(),
                             [this]() { run_discovery_rebuild(); });
}

void TempGraphWidget::cancel_discovery_rebuild() {
    discovery_rebuild_guard_.invalidate();
    discovery_rebuild_pending_ = false;
}

void TempGraphWidget::run_discovery_rebuild() {
    discovery_rebuild_pending_ = false;

    if (!widget_obj_) {
        return; // Detached while queued
    }

    // Only rebuild when discovery actually added a curve we do not have. A bare
    // version bump (rediscovery of the same tools) must not tear the graph down
    // and throw away its trace — the controller re-resolves those subjects on
    // its own.
    if (!merge_discovered_extruders(config_, true)) {
        return;
    }
    adopt_follow_default();

    save_widget_config(config_);
    spdlog::info("[TempGraphWidget] '{}' rebuilding: discovery added extruders", instance_id_);
    rebuild_in_place();
}

bool TempGraphWidget::on_edit_configure() {
    config_modal_ = std::make_unique<TempGraphConfigModal>(
        config_, [this](const nlohmann::json& new_config) { apply_config_save(new_config); });
    config_modal_->show(lv_screen_active());
    return true;
}

// Feature mapping

uint32_t TempGraphWidget::features_for_size(int width_px, int height_px) {
    return features_for_size(width_px, height_px, widget_size::current_breakpoint());
}

uint32_t TempGraphWidget::features_for_size(int width_px, int height_px, UiBreakpoint bp) {
    // Gradients always enabled — the draw callback auto-disables when >3 series visible
    uint32_t features = TEMP_GRAPH_FEATURE_LINES | TEMP_GRAPH_FEATURE_GRADIENTS;

    if (width_px >= widget_size::w_normal(bp) || height_px >= widget_size::h_tall(bp)) {
        // Medium: add target lines (with history trace — time-varying dashed line)
        features |= TEMP_GRAPH_FEATURE_TARGET_LINES | TEMP_GRAPH_FEATURE_TARGET_HISTORY;
    }

    if (height_px >= widget_size::h_tall(bp)) {
        // Tall: legend chips, Y-axis labels, and X-axis time labels — all
        // need vertical room (legend above/below curves, Y to the side,
        // X below). The 15-min window takes a time label every 5 min, so
        // width isn't the X-axis constraint.
        features |= TEMP_GRAPH_FEATURE_LEGEND;
        features |= TEMP_GRAPH_FEATURE_Y_AXIS;
        features |= TEMP_GRAPH_FEATURE_X_AXIS;
    }

    if (width_px >= widget_size::w_wide(bp) && height_px >= widget_size::h_tall(bp)) {
        // Extra large: add readouts
        features |= TEMP_GRAPH_FEATURE_READOUTS;
    }

    return features;
}

// Series config builder

std::vector<TempGraphSeriesSpec> TempGraphWidget::build_series_from_config() const {
    std::vector<TempGraphSeriesSpec> specs;
    const nlohmann::json* sensors = helix::json_util::find_member(config_, "sensors");
    if (!sensors)
        return specs;

    // Follow mode overrides per-sensor `enabled` with the overlay's last
    // visibility set; falls back to config flags until the overlay is opened.
    auto snapshot = get_temp_graph_visibility_snapshot();
    const bool use_snapshot = follow_overlay_ && snapshot.has_value();

    int color_idx = 0;
    for (const auto& entry : *sensors) {
        auto name = helix::json_util::read_field<std::string>(entry, "name");
        if (!name)
            continue;

        const std::string klipper_name = std::move(*name);
        // Following the active tool, every nozzle records its own history and
        // only the followed one draws.
        const bool followed_nozzle = follows_active_tool() && is_extruder_name(klipper_name);
        bool enabled;
        if (followed_nozzle) {
            enabled = true;
        } else if (use_snapshot) {
            enabled =
                std::find(snapshot->begin(), snapshot->end(), klipper_name) != snapshot->end();
        } else {
            enabled = helix::json_util::safe_bool(entry, "enabled", true);
        }
        if (!enabled)
            continue;

        TempGraphSeriesSpec spec;
        spec.klipper_name = klipper_name;
        spec.display_name = TempGraphConfigModal::sensor_display_name(klipper_name);
        spec.visible = !followed_nozzle || klipper_name == followed_extruder_;
        if (auto hex = helix::json_util::read_integer_field(entry, "color")) {
            // A palette color saved under either theme draws as its slot does
            // under this one; any other color as saved.
            spec.color =
                temp_graph_series_color_for_theme(lv_color_hex(static_cast<uint32_t>(*hex)));
        } else {
            spec.color = temp_graph_series_color(color_idx);
        }
        color_idx++;

        // Heaters have targets, sensors generally don't
        spec.show_target =
            (spec.klipper_name == "extruder" || spec.klipper_name.find("extruder") == 0 ||
             spec.klipper_name == "heater_bed" || spec.klipper_name == "chamber" ||
             sensors::klipper_object_has_target(spec.klipper_name));
        specs.push_back(std::move(spec));
    }
    return specs;
}

std::string TempGraphWidget::current_visibility_signature() const {
    // Compute from the same data path that produces the series so a signature
    // change implies a real render delta — using the raw snapshot here would
    // flag drift even when names absent from this card's config get filtered
    // back out by build_series_from_config().
    auto specs = build_series_from_config();
    std::vector<std::string> names;
    names.reserve(specs.size());
    for (const auto& s : specs) {
        names.push_back(s.klipper_name);
    }
    std::sort(names.begin(), names.end());

    std::string sig;
    for (const auto& n : names) {
        sig += n;
        sig += ',';
    }
    return sig;
}

// Follow active tool

std::string TempGraphWidget::followed_extruder() const {
    auto& tools = ToolState::instance();
    if (tools.subjects_initialized()) {
        const int tool = lv_subject_get_int(tools.get_active_tool_subject());
        if (tool >= 0) {
            if (std::string name = tools.extruder_name_for_tool(tool); !name.empty()) {
                return name;
            }
        } else if (!followed_extruder_.empty()) {
            // An empty carriage keeps the line of the tool that left it.
            return followed_extruder_;
        }
    }
    return get_printer_state().temperature_state().active_extruder_name();
}

void TempGraphWidget::apply_followed_tool() {
    if (!follows_active_tool() || !controller_) {
        return;
    }
    const std::string followed = followed_extruder();
    if (followed == followed_extruder_) {
        return;
    }
    followed_extruder_ = followed;
    const nlohmann::json* sensors = helix::json_util::find_array(config_, "sensors");
    if (!sensors) {
        return;
    }
    for (const auto& entry : *sensors) {
        const auto name = helix::json_util::read_field<std::string>(entry, "name");
        if (name && is_extruder_name(*name)) {
            controller_->set_series_visible(*name, *name == followed);
        }
    }
    spdlog::debug("[TempGraphWidget] '{}' follows {}", instance_id_, followed);
}

// Default config

void TempGraphWidget::build_default_config() {
    nlohmann::json sensors = nlohmann::json::array();

    // Enumerate discovered extruders so multi-tool printers (Snapmaker U1,
    // toolchangers) get all nozzles enabled by default rather than just the
    // legacy single "extruder" entry.
    // One running index across nozzles, bed, chamber and aux sensors, so no two
    // series can land on the same palette slot: the bed and chamber on fixed
    // slots would take a later nozzle's slot on a multi-extruder machine.
    int color_idx = 0;

    const auto& exts = get_printer_state().temperature_state().extruders();
    if (exts.empty()) {
        // Pre-discovery / single-extruder fallback
        sensors.push_back({{"name", "extruder"},
                           {"enabled", true},
                           {"color", temp_graph_series_hex(color_idx++)}});
    } else {
        std::vector<std::string> extruder_names;
        extruder_names.reserve(exts.size());
        for (const auto& [name, _] : exts)
            extruder_names.push_back(name);
        std::sort(extruder_names.begin(), extruder_names.end());
        for (const auto& name : extruder_names) {
            sensors.push_back(
                {{"name", name}, {"enabled", true}, {"color", temp_graph_series_hex(color_idx++)}});
        }
    }
    sensors.push_back(
        {{"name", "heater_bed"}, {"enabled", true}, {"color", temp_graph_series_hex(color_idx++)}});

    lv_subject_t* chamber_gate = lv_xml_get_subject(nullptr, "printer_has_chamber");
    if (chamber_gate && lv_subject_get_int(chamber_gate) != 0) {
        sensors.push_back({{"name", "chamber"},
                           {"enabled", false},
                           {"color", temp_graph_series_hex(color_idx++)}});
    }

    auto& sensor_mgr = sensors::TemperatureSensorManager::instance();
    auto discovered = sensor_mgr.get_sensors_sorted();
    for (const auto& sensor : discovered) {
        // The chamber's own objects are the "chamber" row above.
        if (!sensor.enabled || sensor.role == sensors::TemperatureSensorRole::CHAMBER)
            continue;
        sensors.push_back({
            {"name", sensor.klipper_name},
            {"enabled", false},
            {"color", temp_graph_series_hex(color_idx++)},
        });
    }

    config_["sensors"] = sensors;
    // A fresh graph follows the active tool once the printer has several
    // nozzles, now or when discovery finds them. A config saved without the
    // key keeps its own nozzle choices.
    default_config_built_ = true;
    adopt_follow_default();
    spdlog::debug("[TempGraphWidget] Built default config with {} sensors for '{}'", sensors.size(),
                  instance_id_);
}

bool TempGraphWidget::merge_discovered_extruders(nlohmann::json& config, bool enabled) {
    if (!helix::json_util::find_array(config, "sensors"))
        config["sensors"] = nlohmann::json::array();

    auto& arr = config["sensors"];
    std::set<std::string> existing;
    for (const auto& entry : arr) {
        if (auto name = helix::json_util::read_field<std::string>(entry, "name"))
            existing.insert(std::move(*name));
    }

    bool added = false;
    const auto& exts = get_printer_state().temperature_state().extruders();
    int color_idx = static_cast<int>(arr.size());
    for (const auto& [name, _] : exts) {
        if (existing.count(name))
            continue;
        const uint32_t color_hex = temp_graph_series_hex(color_idx);
        nlohmann::json row;
        row["name"] = name;
        row["enabled"] = enabled;
        row["color"] = color_hex;
        arr.push_back(std::move(row));
        ++color_idx;
        added = true;
    }
    return added;
}

// TempGraphConfigModal

namespace {

using helix::xml::IndexedSubjectPool;

// The settings dialog's rows, one slot per series: name, palette colour and
// on/off flag, bound by temp_graph_series_row.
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

uint32_t series_rgb(int color_idx) {
    return temp_graph_series_hex(color_idx);
}

} // namespace

TempGraphWidget::TempGraphConfigModal::TempGraphConfigModal(const nlohmann::json& config,
                                                            SaveCallback on_save)
    : config_(config), on_save_(std::move(on_save)) {
    temp_graph_config_init_subjects();
    // The rows are published before the dialog is built, so the XML <repeat>
    // expands with them in place.
    populate_sensor_list();
    lv_subject_set_int(
        &s_cfg_follow_subject,
        config_.is_object() && helix::json_util::safe_bool(config_, "follow_overlay", false) ? 1
                                                                                             : 0);
    const bool multi_tool = get_printer_state().temperature_state().extruder_count() > 1;
    lv_subject_set_int(&s_cfg_follow_tool_subject,
                       multi_tool && config_follows_active_tool(config_) ? 1 : 0);
    lv_subject_set_int(&s_cfg_multi_tool_subject, multi_tool ? 1 : 0);
}

void TempGraphWidget::TempGraphConfigModal::on_show() {
    wire_ok_button("btn_primary");
    wire_cancel_button("btn_secondary");

    spdlog::debug("[TempGraphConfigModal] Opened with {} sensor rows", rows_.size());
}

void TempGraphWidget::TempGraphConfigModal::on_ok() {
    nlohmann::json sensors = nlohmann::json::array();
    for (size_t i = 0; i < rows_.size(); ++i) {
        const auto& row = rows_[i];
        sensors.push_back({
            {"name", row.name},
            {"enabled", lv_subject_get_int(s_cfg_on.at(i)) != 0},
            {"color", series_rgb(row.color_idx)},
        });
    }

    nlohmann::json new_config = config_;
    new_config["sensors"] = sensors;
    new_config["follow_overlay"] = lv_subject_get_int(&s_cfg_follow_subject) != 0;
    // Off, the nozzles' own switches decide which draw.
    if (lv_subject_get_int(&s_cfg_follow_tool_subject) != 0) {
        new_config[kNozzleToolKey] = kFollowActiveTool;
    } else {
        new_config.erase(kNozzleToolKey);
    }

    if (on_save_) {
        on_save_(new_config);
    }

    spdlog::info("[TempGraphConfigModal] Saved config with {} sensors (follow={})", sensors.size(),
                 new_config["follow_overlay"].get<bool>());
    hide();
}

std::string
TempGraphWidget::TempGraphConfigModal::sensor_display_name(const std::string& klipper_name) {
    // Extruders: defer to PrinterTemperatureState which already produces
    // "Nozzle" (single) / "Nozzle 1", "Nozzle 2", ... (multi). Keeps the
    // chip row, graph legend, and config modal aligned on one source of truth.
    if (const auto tool_number = tool_number_for_extruder(klipper_name)) {
        std::string name = helix::ui::temperature::nozzle_display_name(
            get_printer_state().temperature_state(), klipper_name);
        if (!name.empty()) {
            return name;
        }
        // Fallback when extruders haven't been discovered yet: a bare "extruder"
        // carries no signal about whether the printer has one nozzle or several,
        // so index 0 answers with the common single-extruder case rather than
        // guessing multi. "extruderN" (N >= 1) implies multi and gets a number.
        if (*tool_number == 0)
            return lv_tr("Nozzle");
        return std::string(lv_tr("Nozzle")) + " " +
               helix::ui::tool_number_text(helix::ui::active_tool_number_style(),
                                           helix::ui::tool_label(*tool_number), *tool_number);
    }
    if (klipper_name == "heater_bed")
        return lv_tr("Bed");
    if (klipper_name == "chamber")
        return lv_tr("Chamber");

    // The object table strips the type prefix ("temperature_sensor ", "bme280 ", ...).
    const auto cls = helix::hw::classify_object(klipper_name);
    std::string display = cls.instance.empty() ? klipper_name : cls.instance;

    if (!display.empty()) {
        display[0] = static_cast<char>(toupper(static_cast<unsigned char>(display[0])));
    }

    for (auto& ch : display) {
        if (ch == '_')
            ch = ' ';
    }

    return helix::sensors::with_humidity_chip_suffix(std::move(display), klipper_name);
}

void TempGraphWidget::TempGraphConfigModal::populate_sensor_list() {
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
            return name && is_extruder_name(*name);
        };
        auto split = std::stable_partition(arr.begin(), arr.end(), entry_is_extruder);
        helix::sort_small(arr.begin(), split, [](const nlohmann::json& a, const nlohmann::json& b) {
            return a["name"].get<std::string>() < b["name"].get<std::string>();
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
        row.display = sensor_display_name(row.name);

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
        s_cfg_nozzle.set_int(i, is_extruder_name(rows_[i].name) ? 1 : 0);
        s_cfg_name.set_string(i, rows_[i].display);
        s_cfg_color.set_color(i, series_rgb(rows_[i].color_idx));
        s_cfg_on.set_int(i, enabled[i] ? 1 : 0);
    }
    // The count goes last: it drives the XML <repeat>, whose rows read the
    // other subjects as they are created.
    lv_subject_set_int(&s_cfg_count_subject, static_cast<int>(rows_.size()));
}

void TempGraphWidget::TempGraphConfigModal::cycle_color(size_t idx) {
    if (idx >= rows_.size())
        return;
    auto& row = rows_[idx];
    row.color_idx = (row.color_idx + 1) % kTempGraphPaletteSize;
    s_cfg_color.set_color(idx, series_rgb(row.color_idx));

    spdlog::debug("[TempGraphConfigModal] Cycled '{}' to color index {}", row.name, row.color_idx);
}

void TempGraphWidget::TempGraphConfigModal::set_series_on(size_t idx, bool on) {
    if (idx < rows_.size())
        s_cfg_on.set_int(idx, on ? 1 : 0);
}

void TempGraphWidget::TempGraphConfigModal::set_follow(bool on) {
    lv_subject_set_int(&s_cfg_follow_subject, on ? 1 : 0);
}

void TempGraphWidget::TempGraphConfigModal::set_follow_tool(bool on) {
    lv_subject_set_int(&s_cfg_follow_tool_subject, on ? 1 : 0);
}

void TempGraphWidget::config_swatch_cb(lv_event_t* e) {
    // XML event user_data is the row's index as a string.
    const char* index = static_cast<const char*>(lv_event_get_user_data(e));
    if (auto* modal = Modal::from_event<TempGraphConfigModal>(e); modal && index)
        modal->cycle_color(static_cast<size_t>(std::atoi(index)));
}

void TempGraphWidget::config_series_switch_cb(lv_event_t* e) {
    const char* index = static_cast<const char*>(lv_event_get_user_data(e));
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (auto* modal = Modal::from_event<TempGraphConfigModal>(e); modal && index && sw) {
        modal->set_series_on(static_cast<size_t>(std::atoi(index)),
                             lv_obj_has_state(sw, LV_STATE_CHECKED));
    }
}

void TempGraphWidget::config_follow_switch_cb(lv_event_t* e) {
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (auto* modal = Modal::from_event<TempGraphConfigModal>(e); modal && sw)
        modal->set_follow(lv_obj_has_state(sw, LV_STATE_CHECKED));
}

void TempGraphWidget::config_follow_tool_switch_cb(lv_event_t* e) {
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (auto* modal = Modal::from_event<TempGraphConfigModal>(e); modal && sw)
        modal->set_follow_tool(lv_obj_has_state(sw, LV_STATE_CHECKED));
}

// Click callback

void TempGraphWidget::on_temp_graph_widget_clicked(lv_event_t* e) {
    auto* self = panel_widget_from_event<TempGraphWidget>(e);
    if (!self || !self->parent_screen_)
        return;

    self->record_interaction();
    spdlog::debug("[TempGraphWidget] Clicked '{}', opening overlay", self->instance_id_);
    get_global_temp_graph_overlay().open(TempGraphOverlay::Mode::GraphOnly, self->parent_screen_);
}
