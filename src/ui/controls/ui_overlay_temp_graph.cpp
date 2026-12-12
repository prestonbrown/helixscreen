// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_temp_graph.h"

#include "ui_button.h"
#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_error_reporting.h"
#include "ui_heater_row_fit.h"
#include "ui_nav.h"
#include "ui_next_tick.h"
#include "ui_preset_button_fit.h"
#include "ui_row_text.h"
#include "ui_swatch.h"
#include "ui_temperature_utils.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/temperature_units.h"
#include "heater_type.h"
#include "helix/ui/text_metrics.h"
#include "lvgl.h"
#include "macro_executor.h"
#include "observe_language.h"
#include "panel_widget_manager.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "sort_small.h"
#include "target_tool.h"
#include "temp_graph_tooltip.h"
#include "temperature_controller.h"
#include "temperature_sensor_manager.h"
#include "temperature_sensor_types.h"
#include "temperature_service.h"
#include "theme_manager.h"
#include "tool_state.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>
#include <utility>

// ─────────────────────────────────────────────────────────────────────────────
// Helpers
// ─────────────────────────────────────────────────────────────────────────────

/**
 * Map overlay Mode to HeaterType for temperature control.
 * Returns false for GraphOnly mode (no heater controls).
 */
static bool mode_to_heater_type(TempGraphOverlay::Mode mode, helix::HeaterType& out) {
    switch (mode) {
    case TempGraphOverlay::Mode::Nozzle:
        out = helix::HeaterType::Nozzle;
        return true;
    case TempGraphOverlay::Mode::Bed:
        out = helix::HeaterType::Bed;
        return true;
    case TempGraphOverlay::Mode::Chamber:
        out = helix::HeaterType::Chamber;
        return true;
    default:
        return false;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Visibility snapshot (consumed by home graph card "follow" mode)
// ─────────────────────────────────────────────────────────────────────────────

namespace {
struct VisibilitySnapshot {
    std::string printer_name; ///< Tagged so a printer switch invalidates the snapshot.
    std::vector<std::string> klipper_names;
};
std::optional<VisibilitySnapshot> s_visibility_snapshot;

/**
 * The user's chip toggles, remembered across a deactivate/reactivate cycle.
 *
 * This cannot live on the overlay: on_deactivate() clears series_ (and
 * suspend_active() calls on_deactivate() when the app backgrounds), so by the
 * time on_activate() runs again there is no per-series state left to read a
 * previous visibility off. Tagged with the printer AND the mode the toggles
 * were made in — a different printer, or opening the overlay as the Bed view
 * after toggling chips in the Nozzle view, falls back to that mode's defaults
 * rather than restoring a selection that was never about this view.
 */
struct VisibilityOverride {
    std::string printer_name;
    int mode = -1;
    std::vector<std::pair<std::string, bool>> per_series;
};
std::optional<VisibilityOverride> s_visibility_override;

std::string current_printer_name() {
    auto* subj = ::get_printer_state().get_active_printer_name_subject();
    if (!subj)
        return {};
    const char* s = lv_subject_get_string(subj);
    return s ? std::string(s) : std::string();
}
} // namespace

std::optional<std::vector<std::string>> get_temp_graph_visibility_snapshot() {
    if (!s_visibility_snapshot)
        return std::nullopt;
    if (s_visibility_snapshot->printer_name != current_printer_name())
        return std::nullopt;
    return s_visibility_snapshot->klipper_names;
}

namespace helix::test_access {
void set_temp_graph_visibility_snapshot(std::optional<std::vector<std::string>> snapshot) {
    if (snapshot) {
        s_visibility_snapshot = VisibilitySnapshot{current_printer_name(), std::move(*snapshot)};
    } else {
        s_visibility_snapshot.reset();
    }
}
} // namespace helix::test_access

// ─────────────────────────────────────────────────────────────────────────────
// Construction / Destruction
// ─────────────────────────────────────────────────────────────────────────────

TempGraphOverlay::~TempGraphOverlay() {
    controller_.reset();
}

// ─────────────────────────────────────────────────────────────────────────────
// OverlayBase interface
// ─────────────────────────────────────────────────────────────────────────────

void TempGraphOverlay::init_subjects() {
    {
        // mode_ is set by open() before this first runs; seeding the subject
        // with the current value avoids a transient wrong-mode frame between
        // XML create and the first lv_subject_set_int in open().
        UI_MANAGED_SUBJECT_INT(mode_subject_, static_cast<int>(mode_), "temp_graph_mode",
                               subjects_);
        static const char* const kPresetVisible[kMaxPresets] = {
            "temp_graph_preset_0_visible", "temp_graph_preset_1_visible",
            "temp_graph_preset_2_visible", "temp_graph_preset_3_visible"};
        static const char* const kPresetTarget[kMaxPresets] = {
            "temp_graph_preset_0_target", "temp_graph_preset_1_target",
            "temp_graph_preset_2_target", "temp_graph_preset_3_target"};
        for (int i = 0; i < kMaxPresets; ++i) {
            UI_MANAGED_SUBJECT_INT(preset_visible_subjects_[i], 1, kPresetVisible[i], subjects_);
            UI_MANAGED_SUBJECT_INT(preset_target_subjects_[i], 0, kPresetTarget[i], subjects_);
        }
        static const char* const kPresetTemp[kTempGraphVisiblePresets] = {
            "temp_graph_preset_0_temp", "temp_graph_preset_1_temp", "temp_graph_preset_2_temp"};
        static const char* const kPresetBeside[kTempGraphVisiblePresets] = {
            "temp_graph_preset_0_mark_beside_name", "temp_graph_preset_1_mark_beside_name",
            "temp_graph_preset_2_mark_beside_name"};
        for (int i = 0; i < kTempGraphVisiblePresets; ++i) {
            UI_MANAGED_SUBJECT_STRING(preset_temp_subjects_[i], preset_temp_bufs_[i], "",
                                      kPresetTemp[i], subjects_);
            // Wide enough for the mark beside the name until the strip measures.
            UI_MANAGED_SUBJECT_INT(preset_beside_subjects_[i], 1, kPresetBeside[i], subjects_);
        }
        UI_MANAGED_SUBJECT_STRING(title_subject_, title_buf_, lv_tr("Temperature"),
                                  "temp_graph_title", subjects_);
    }
}

int TempGraphOverlay::material_preset_slot(const char* widget_name) {
    if (!widget_name) {
        return -1;
    }
    for (size_t slot = 0; slot < kPresetButtons.size(); ++slot) {
        if (std::strstr(widget_name, kPresetButtons[slot]) != nullptr) {
            return static_cast<int>(slot);
        }
    }
    return -1;
}

namespace {

/// The heater strip's button-name prefix for a mode, or nullptr for the graph alone.
const char* strip_prefix(TempGraphOverlay::Mode mode) {
    switch (mode) {
    case TempGraphOverlay::Mode::Nozzle:
        return "nozzle_";
    case TempGraphOverlay::Mode::Bed:
        return "bed_";
    case TempGraphOverlay::Mode::Chamber:
        return "chamber_";
    default:
        return nullptr;
    }
}

/// True when @p obj or any widget above it is hidden: a strip of another mode.
bool hidden_in_tree(lv_obj_t* obj) {
    for (; obj != nullptr; obj = lv_obj_get_parent(obj)) {
        if (lv_obj_is_hidden(obj)) {
            return true;
        }
    }
    return false;
}

} // namespace

void TempGraphOverlay::fit_preset_button(lv_obj_t* button) {
    // Every strip's buttons share the slot's subjects; the strip that shows
    // measures them, so a hidden strip's stale size never moves the mark.
    if (!button || hidden_in_tree(button)) {
        return;
    }
    const int slot = material_preset_slot(lv_obj_get_name(button));
    if (slot < 0) {
        return;
    }
    // Only a nozzle preset runs a macro, so only its mark takes room.
    lv_subject_t* has_macro =
        mode_ == Mode::Nozzle ? helix::presets::has_macro_subject(slot) : nullptr;
    helix::ui::fit_preset_button(button, has_macro, &preset_beside_subjects_[slot]);
}

void TempGraphOverlay::fit_preset_names() {
    const char* prefix = strip_prefix(mode_);
    if (!overlay_root_ || !prefix) {
        return;
    }
    lv_obj_update_layout(overlay_root_);
    for (const char* suffix : kPresetButtons) {
        const std::string name = std::string(prefix) + suffix;
        if (lv_obj_t* button = lv_obj_find_by_name(overlay_root_, name.c_str())) {
            fit_preset_button(button);
        }
    }
    lv_obj_update_layout(overlay_root_);
}

void TempGraphOverlay::apply_title() {
    if (!are_subjects_initialized()) {
        return;
    }
    const char* title = lv_tr("Temperature");
    switch (mode_) {
    case Mode::Nozzle:
        title = lv_tr("Nozzle");
        break;
    case Mode::Bed:
        title = lv_tr("Bed");
        break;
    case Mode::Chamber:
        title = lv_tr("Chamber");
        break;
    default:
        break;
    }
    lv_subject_set_string(&title_subject_, title);
}

void TempGraphOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_temp_graph_preset_clicked", on_temp_graph_preset_clicked},
        {"temp_graph_preset_fit",
         [](lv_event_t* e) {
             get_global_temp_graph_overlay().fit_preset_button(helix::ui::preset_button_of(
                 static_cast<lv_obj_t*>(lv_event_get_current_target(e))));
         }},
        {"on_temp_graph_custom_clicked", on_temp_graph_custom_clicked},
        {"temp_graph_chip_cb",
         [](lv_event_t* e) {
             auto& self = get_global_temp_graph_overlay();
             if (auto idx = helix::ui::event_user_int(e);
                 idx && *idx >= 0 && static_cast<size_t>(*idx) < self.series_.size()) {
                 self.toggle_series_visibility(static_cast<size_t>(*idx));
             }
         }},
    });
}

lv_obj_t* TempGraphOverlay::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }

    chip_row_ = helix::ui::find_required(overlay_root_, "chip_row", get_name());
    graph_container_ = helix::ui::find_required(overlay_root_, "graph_container", get_name());
    nozzle_strip_ = helix::ui::find_required(overlay_root_, "nozzle_control_strip", get_name());
    bed_strip_ = helix::ui::find_required(overlay_root_, "bed_control_strip", get_name());
    chamber_strip_ = helix::ui::find_required(overlay_root_, "chamber_control_strip", get_name());

    return overlay_root_;
}

void TempGraphOverlay::on_activate() {
    OverlayBase::on_activate();

    printer_state_ = &get_printer_state();
    temp_control_panel_ =
        helix::PanelWidgetManager::instance().shared_resource<TemperatureService>();

    // Thermal tint for the heater glyphs, one per control strip plus the
    // chamber card's second header (compact beside diagnostics, xl without).
    // Each binder owns its own observers, so this needs no hook into the
    // graph/series machinery below.
    nozzle_icon_binder_.bind(overlay_root_, *printer_state_, helix::HeaterType::Nozzle);
    bed_icon_binder_.bind(overlay_root_, *printer_state_, helix::HeaterType::Bed);
    chamber_icon_binder_.bind(overlay_root_, *printer_state_, helix::HeaterType::Chamber);
    chamber_hero_icon_binder_.bind(overlay_root_, *printer_state_, helix::HeaterType::Chamber,
                                   "chamber_hero_icon_glyph");

    discover_series();

    std::vector<helix::TempGraphSeriesSpec> specs;
    specs.reserve(series_.size());
    for (const auto& s : series_) {
        specs.push_back({s.klipper_name, s.color, s.has_target, s.display_name});
    }

    if (graph_container_) {
        // Detach observers synchronously then defer memory deallocation.
        // Synchronous detach prevents use-after-free when deferred delete
        // runs after LVGL objects are freed (#726). Deferred delete avoids
        // re-entrant drain() corruption (#696).
        if (controller_) {
            controller_->detach();
            auto* old = controller_.release();
            helix::ui::run_next_tick([old]() { delete old; });
        }

        helix::TempGraphControllerConfig cfg;
        // Default point_count (UI_TEMP_GRAPH_DEFAULT_POINTS = 400 points at one
        // per 3 s = a 20 min window) — the overlay is the detailed full-screen view
        cfg.axis_size = "sm";
        cfg.initial_features = TEMP_GRAPH_FEATURE_LINES | TEMP_GRAPH_FEATURE_TARGET_LINES |
                               TEMP_GRAPH_FEATURE_Y_AXIS | TEMP_GRAPH_FEATURE_X_AXIS |
                               TEMP_GRAPH_FEATURE_GRADIENTS | TEMP_GRAPH_FEATURE_TARGET_HISTORY;
        cfg.series = std::move(specs);
        controller_ = std::make_unique<helix::TempGraphController>(graph_container_, cfg);

        // Set cached_graph_bg for gradient rendering (chart sizing handled by controller)
        if (controller_->is_valid()) {
            controller_->graph()->cached_graph_bg = theme_manager_get_color("card_bg");
        }
    }

    // Tap-to-caption is opt-in per graph instance (temp_graph_tooltip.h): only
    // this full-screen overlay enables it. The home-panel mini graph already
    // uses a tap to OPEN this overlay (temp_graph_widget.cpp), so enabling the
    // tooltip there would collide with that gesture.
    if (controller_ && controller_->is_valid()) {
        ui_temp_graph_set_tooltip_enabled(controller_->graph(), true);
    }

    if (controller_ && controller_->is_valid()) {
        for (auto& s : series_) {
            s.series_id = controller_->series_id_for(s.klipper_name);
        }
    }

    // Visibility: lay down this mode's defaults, then re-apply the user's chip
    // toggles over the top when they were made on this printer in this mode.
    // Order matters — the defaults establish a baseline for any series that
    // appeared since the toggles were recorded (a sensor discovered late, a
    // second tool), and the override only touches names it actually knows.
    apply_default_visibility();
    if (s_visibility_override && s_visibility_override->mode == static_cast<int>(mode_) &&
        s_visibility_override->printer_name == current_printer_name()) {
        helix::temp_graph_restore_session_toggles(series_, s_visibility_override->per_series);
        publish_visibility_snapshot();
        spdlog::debug("[TempGraphOverlay] Restored {} saved chip toggles",
                      s_visibility_override->per_series.size());
    }
    create_chips();
    apply_title();
    configure_control_strip();
    // A preset's name and macro mark were fitted when the overlay was last up:
    // either may have changed since, and the buttons may have a new size.
    fit_preset_names();
    const auto preset_lifetime = helix::presets::get_subjects_lifetime();
    for (int slot = 0; slot < kTempGraphVisiblePresets; ++slot) {
        // A name that changes, and a mark that appears under a name already
        // fitted or leaves it, each move the width the name may take.
        preset_observers_[slot] = helix::ui::observe<const char*>(
            helix::presets::name_subject(slot), this,
            [](TempGraphOverlay* self, const char*) { self->fit_preset_names(); }, preset_lifetime);
        preset_observers_[kTempGraphVisiblePresets + slot] = helix::ui::observe<int>(
            helix::presets::has_macro_subject(slot), this,
            [](TempGraphOverlay* self, int) { self->fit_preset_names(); }, preset_lifetime);
    }
    // The heater chips and legend name their heaters in the UI language, and
    // a new language's fonts give a preset's name another width.
    language_observer_ = helix::ui::observe_language_change(this, [](TempGraphOverlay* self) {
        self->retranslate_series();
        self->apply_title();
        self->fit_preset_names();
    });

    spdlog::debug("[TempGraphOverlay] Activated with {} series, mode={}", series_.size(),
                  static_cast<int>(mode_));
}

void TempGraphOverlay::on_deactivating(DeactivateReason) {
    // Mirror the bind() calls in on_activate() — the icon widgets themselves
    // survive (cached_overlay_ persists across pushes), but printer_state_ and
    // the underlying subject lifetimes are only guaranteed valid while active.
    nozzle_icon_binder_.unbind();
    bed_icon_binder_.unbind();
    chamber_icon_binder_.unbind();
    chamber_hero_icon_binder_.unbind();

    // Clear any pinned caption before the controller (and its graph) are torn
    // down below.
    if (controller_ && controller_->is_valid()) {
        helix::temp_graph::detail::temp_graph_tooltip_clear(controller_->graph());
    }

    language_observer_.reset();
    for (auto& observer : preset_observers_) {
        observer.reset();
    }
    controller_.reset();

    series_.clear();

    if (chip_row_) {
        helix::ui::safe_clean_children(chip_row_);
    }

    spdlog::debug("[TempGraphOverlay] Deactivated");
}

void TempGraphOverlay::cleanup() {
    language_observer_.reset();
    for (auto& observer : preset_observers_) {
        observer.reset();
    }
    controller_.reset();
    series_.clear();
    OverlayBase::cleanup();
}

void TempGraphOverlay::on_ui_destroyed() {
    chip_row_ = nullptr;
    graph_container_ = nullptr;
    nozzle_strip_ = nullptr;
    bed_strip_ = nullptr;
    chamber_strip_ = nullptr;
}

// ─────────────────────────────────────────────────────────────────────────────
// Public API
// ─────────────────────────────────────────────────────────────────────────────

void TempGraphOverlay::open(Mode mode, lv_obj_t* parent_screen,
                            const std::string& nozzle_extruder) {
    mode_ = mode;
    if (!nozzle_extruder.empty()) {
        // The caller showed this tool: the card, and every surface sharing the
        // target, opens on it.
        helix::ui::TargetTool::instance().pick_extruder(nozzle_extruder);
    }
    // The requested mode is the overlay's mode from here on, whether or not show()
    // can build a tree; before_show() repeats it for a tree built below.
    if (are_subjects_initialized()) {
        lv_subject_set_int(&mode_subject_, static_cast<int>(mode_));
    }

    show(parent_screen);
}

bool TempGraphOverlay::embed_in(Mode mode, lv_obj_t* container) {
    mode_ = mode;
    if (!embed(container)) {
        return false;
    }
    lv_subject_set_int(&mode_subject_, static_cast<int>(mode_));
    return true;
}

void TempGraphOverlay::before_show() {
    // The pairing must survive a navbar panel switch.
    helix::nav::register_overlay(overlay_root_, this, true);

    // Sync the declarative mode subject on every open: the caller may have chosen
    // a different mode than last time. XML bindings (strip visibility via
    // bind_flag_if_not_eq, graph_outer width via temp_graph_full_width
    // subject_expr) refire and reflow the overlay.
    lv_subject_set_int(&mode_subject_, static_cast<int>(mode_));
}

// ─────────────────────────────────────────────────────────────────────────────
// Series discovery
// ─────────────────────────────────────────────────────────────────────────────

std::string TempGraphOverlay::heater_series_name(const std::string& heater_name) const {
    if (heater_name == "heater_bed") {
        return lv_tr("Bed");
    }
    if (heater_name == "chamber") {
        return lv_tr("Chamber");
    }
    if (printer_state_) {
        if (std::string name = helix::ui::temperature::nozzle_display_name(
                printer_state_->temperature_state(), heater_name);
            !name.empty()) {
            return name;
        }
    }
    return lv_tr("Nozzle");
}

void TempGraphOverlay::retranslate_series() {
    for (auto& s : series_) {
        if (s.is_sensor) {
            continue; // named from the printer's config, not translated
        }
        s.display_name = heater_series_name(s.heater_name);
        if (controller_) {
            controller_->set_series_name(s.klipper_name, s.display_name);
        }
    }
    const auto labels = chip_labels();
    for (size_t i = 0; i < series_.size(); ++i) {
        if (series_[i].chip) {
            helix::ui::set_row_label_text(series_[i].chip, "chip_label", labels[i].c_str());
        }
    }
}

std::vector<std::string> TempGraphOverlay::chip_labels() const {
    std::vector<std::string> names;
    names.reserve(series_.size());
    for (const auto& s : series_) {
        names.push_back(s.display_name);
    }
    return helix::temp_graph_chip_labels(names, lv_tr("{} Sensor"));
}

void TempGraphOverlay::discover_series() {
    series_.clear();
    int color_idx = 0;

    if (!printer_state_)
        return;

    const auto& temp_state = printer_state_->temperature_state();

    // 1. Nozzle(s)
    const auto& extruders = temp_state.extruders();
    if (extruders.empty()) {
        // Fallback: always add at least one nozzle
        SeriesInfo s;
        s.heater_name = "extruder";
        s.display_name = heater_series_name(s.heater_name);
        s.klipper_name = "extruder";
        s.color = helix::temp_graph_series_color(color_idx++);
        s.has_target = true;
        s.is_dynamic = false;
        series_.push_back(std::move(s));
    } else {
        // Sort extruders by name for consistent ordering
        std::vector<const helix::ExtruderInfo*> sorted_extruders;
        for (const auto& [name, info] : extruders) {
            sorted_extruders.push_back(&info);
        }
        helix::sort_small(sorted_extruders.begin(), sorted_extruders.end(),
                          [](const auto* a, const auto* b) { return a->name < b->name; });

        for (const auto* ext : sorted_extruders) {
            SeriesInfo s;
            s.heater_name = ext->name;
            s.display_name = heater_series_name(s.heater_name);
            s.klipper_name = ext->name;
            s.color = helix::temp_graph_series_color(color_idx++);
            s.has_target = true;
            s.is_dynamic = (extruders.size() > 1);
            series_.push_back(std::move(s));
        }
    }

    // 2. Bed
    {
        SeriesInfo s;
        s.heater_name = "heater_bed";
        s.display_name = heater_series_name(s.heater_name);
        s.klipper_name = "heater_bed";
        s.color = helix::temp_graph_series_color(color_idx++);
        s.has_target = true;
        s.is_dynamic = false;
        series_.push_back(std::move(s));
    }

    // 3. Chamber (if present). Prefer the heater klipper name when a heater
    // exists (enables target control); fall back to the sensor klipper name
    // so sensor-only setups still graph a live series.
    {
        lv_subject_t* chamber_gate = lv_xml_get_subject(nullptr, "printer_has_chamber");
        if (chamber_gate && lv_subject_get_int(chamber_gate) != 0) {
            const std::string& heater = temp_state.chamber_heater_name();
            const std::string& klipper = temp_state.chamber_temperature_source();
            if (!klipper.empty()) {
                SeriesInfo s;
                s.heater_name = "chamber";
                s.display_name = heater_series_name(s.heater_name);
                s.klipper_name = klipper;
                s.color = helix::temp_graph_series_color(color_idx++);
                s.has_target = !heater.empty();
                s.is_dynamic = false;
                series_.push_back(std::move(s));
            }
        }
    }

    // 4. Custom sensors from TemperatureSensorManager
    auto& sensor_mgr = helix::sensors::TemperatureSensorManager::instance();
    const auto sensors = sensor_mgr.get_sensors_sorted();
    for (const auto& entry : helix::temp_graph_sensor_series(sensors)) {
        const auto& sensor = *entry.sensor;
        SeriesInfo s;
        s.display_name = sensor.display_name;
        s.heater_name = sensor.klipper_name; // May not have history
        s.klipper_name = sensor.klipper_name;
        s.color = helix::temp_graph_series_color(color_idx++);
        s.has_target = helix::sensors::klipper_object_has_target(sensor.klipper_name);
        s.is_dynamic = true;
        s.is_sensor = true;
        s.group = entry.group;
        series_.push_back(std::move(s));
    }

    spdlog::debug("[TempGraphOverlay] Discovered {} series", series_.size());
}

void TempGraphOverlay::apply_default_visibility() {
    // GraphOnly defaults to the core heaters (nozzle(s), bed, chamber if present).
    // Heater-specific modes show only their primary sensor. Stepper driver, MCU
    // and host series follow the user's remembered choice in every mode. Users
    // can toggle additional sensors on via the chip row.
    auto& settings = helix::SettingsManager::instance();
    const helix::TempGraphSensorPrefs prefs{settings.get_temp_graph_show_mcu(),
                                            settings.get_temp_graph_show_host(),
                                            settings.get_temp_graph_show_drivers()};
    for (auto& s : series_) {
        if (s.is_sensor) {
            s.visible = helix::temp_graph_sensor_default_visible(s.group, prefs);
            continue;
        }
        switch (mode_) {
        case Mode::GraphOnly:
            s.visible = (s.heater_name.find("extruder") == 0) || (s.heater_name == "heater_bed") ||
                        (s.heater_name == "chamber");
            break;
        case Mode::Nozzle:
            // Match any extruder (extruder, extruder1, etc.)
            s.visible = (s.heater_name.find("extruder") == 0);
            break;
        case Mode::Bed:
            s.visible = (s.heater_name == "heater_bed");
            break;
        case Mode::Chamber:
            s.visible = (s.heater_name == "chamber");
            break;
        }
    }
    publish_visibility_snapshot();
}

void TempGraphOverlay::publish_visibility_snapshot() const {
    std::vector<std::string> visible;
    visible.reserve(series_.size());
    for (const auto& s : series_) {
        if (s.visible) {
            visible.push_back(s.klipper_name);
        }
    }
    s_visibility_snapshot = VisibilitySnapshot{current_printer_name(), std::move(visible)};
}

// ─────────────────────────────────────────────────────────────────────────────
// Chip creation
// ─────────────────────────────────────────────────────────────────────────────

void TempGraphOverlay::create_chips() {
    if (!chip_row_)
        return;

    helix::ui::safe_clean_children(chip_row_);

    chip_color_pool_.ensure_size(series_.size());
    chip_visible_pool_.ensure_size(series_.size());
    const auto labels = chip_labels();
    // The chips' compact geometry, as the tokens resolve at this size: a prop
    // handed to lv_xml_create is taken as written, never looked up.
    const auto token = [](const char* name) {
        const char* value = lv_xml_get_const(nullptr, name);
        return value ? value : "";
    };
    const char* chip_height = token("button_height_sm");
    const char* chip_pad = token("space_sm");
    const char* chip_font = token("font_small");
    for (size_t i = 0; i < series_.size(); ++i) {
        auto& s = series_[i];
        chip_color_pool_.set_color(i, lv_color_to_u32(s.color) & 0xFFFFFF);

        const std::string index = std::to_string(i);
        const std::string name = (s.is_sensor ? "temp_sensor_chip_" : "temp_chip_") + index;
        const std::string visible = "temp_graph_chip_visible_" + index;
        const std::string color = "temp_graph_chip_color_" + index;
        const char* attrs[] = {"name",
                               name.c_str(),
                               "index",
                               index.c_str(),
                               "callback",
                               "temp_graph_chip_cb",
                               "selected_subject",
                               visible.c_str(),
                               "swatch",
                               "1",
                               "swatch_subject",
                               color.c_str(),
                               "height",
                               chip_height,
                               "radius",
                               chip_height,
                               "min_width",
                               "0",
                               "pad_hor",
                               chip_pad,
                               "font",
                               chip_font,
                               nullptr};
        auto* chip = static_cast<lv_obj_t*>(lv_xml_create(chip_row_, "choice_chip", attrs));
        if (!chip)
            continue;

        // A sensor name is user text: as a prop a leading '#' would read as a const.
        helix::ui::set_row_label_text(chip, "chip_label", labels[i].c_str());

        s.chip = chip;

        update_chip_style(i);
        if (controller_ && controller_->is_valid() && s.series_id != SeriesId::None) {
            ui_temp_graph_show_series(controller_->graph(), s.series_id, s.visible);
        }
    }
}

void TempGraphOverlay::toggle_series_visibility(size_t series_idx) {
    if (series_idx >= series_.size())
        return;
    auto& s = series_[series_idx];

    s.visible = !s.visible;
    show_series(series_idx);

    // Drivers, MCU and host are remembered per printer, as a group: every series
    // of the group follows the chip the user tapped, so the next open matches.
    const bool remembered = s.is_sensor && s.group != helix::TempGraphSensorGroup::Auxiliary;
    if (remembered) {
        auto& settings = helix::SettingsManager::instance();
        switch (s.group) {
        case helix::TempGraphSensorGroup::Mcu:
            settings.set_temp_graph_show_mcu(s.visible);
            break;
        case helix::TempGraphSensorGroup::Host:
            settings.set_temp_graph_show_host(s.visible);
            break;
        default:
            settings.set_temp_graph_show_drivers(s.visible);
            break;
        }
        for (size_t i = 0; i < series_.size(); ++i) {
            auto& other = series_[i];
            if (i != series_idx && other.is_sensor && other.group == s.group &&
                other.visible != s.visible) {
                other.visible = s.visible;
                show_series(i);
            }
        }
    }
    publish_visibility_snapshot();

    // Persist the whole toggle set outside the overlay. on_deactivate() clears
    // series_, so without this the next activation — including the one that
    // resuming from background performs — has nothing to restore from.
    VisibilityOverride ov;
    ov.printer_name = current_printer_name();
    ov.mode = static_cast<int>(mode_);
    ov.per_series.reserve(series_.size());
    for (const auto& si : series_) {
        ov.per_series.emplace_back(si.klipper_name, si.visible);
    }
    s_visibility_override = std::move(ov);

    spdlog::debug("[TempGraphOverlay] {} series '{}' (idx={})", s.visible ? "Showed" : "Hid",
                  s.display_name, series_idx);
}

void TempGraphOverlay::show_series(size_t series_idx) {
    auto& s = series_[series_idx];
    if (controller_ && controller_->is_valid() && s.series_id != SeriesId::None) {
        auto* graph = controller_->graph();
        ui_temp_graph_show_series(graph, s.series_id, s.visible);
        if (s.has_target) {
            // Mirror chip state: target trace visibility tracks the actuals
            // visibility. The buffer's 0-sentinel handles off-period gaps via
            // the segmenter, so we don't gate on current target value — historical
            // positive-target samples remain visible when the heater is currently off.
            ui_temp_graph_show_target(graph, s.series_id, s.visible);
        }
    }
    update_chip_style(series_idx);
}

void TempGraphOverlay::update_chip_style(size_t series_idx) {
    if (series_idx >= series_.size())
        return;
    auto& s = series_[series_idx];
    if (!s.chip)
        return;

    if (series_idx < chip_visible_pool_.size()) {
        chip_visible_pool_.set_int(series_idx, s.visible ? 1 : 0);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Control strip
// ─────────────────────────────────────────────────────────────────────────────

void TempGraphOverlay::configure_control_strip() {
    // DECLARATIVE: strip visibility and graph_outer width are driven from XML
    // by the temp_graph_mode subject (bind_flag_if_not_eq per strip; graph width
    // via the temp_graph_full_width subject_expr + orthogonal bind_style_if
    // pairs on graph_outer_container). This function is the DATA half only:
    // preset values, callback user_data, and the chamber-async-clamp that can't
    // move to XML because it depends on the fetched chamber max_temp.

    helix::HeaterType heater_type;
    if (!mode_to_heater_type(mode_, heater_type))
        return;

    lv_obj_t* active_strip = nullptr;
    switch (mode_) {
    case Mode::Nozzle:
        active_strip = nozzle_strip_;
        break;
    case Mode::Bed:
        active_strip = bed_strip_;
        break;
    case Mode::Chamber:
        active_strip = chamber_strip_;
        break;
    default:
        break;
    }

    if (!active_strip)
        return;

    if (!temp_control_panel_)
        return;

    // Configure preset values for the callback. Index 0 is "Off"; index i>=1 is
    // user preset slot i-1 (helix::presets).
    //
    // Only the first kTempGraphVisiblePresets slots are surfaced here: this
    // overlay's preset strip has no room for a fourth button. That is a layout
    // constraint, not an oversight — see the constant's definition. Loop over
    // kTempGraphVisiblePresets, never kPresetCount, or this overruns the
    // buttons that actually exist in temp_graph_overlay.xml.
    const helix::HeaterPresets presets = helix::compute_heater_presets(heater_type);
    int preset_values[kMaxPresets] = {};
    preset_values[0] = presets.off;
    for (int i = 0; i < kTempGraphVisiblePresets; ++i) {
        preset_values[i + 1] = presets.material[static_cast<size_t>(i)];
    }

    // Store preset values indexed by name suffix for lookup in callback
    // (cannot use lv_obj_set_user_data — ui_button owns that slot, L069)
    for (int i = 0; i < kMaxPresets; ++i) {
        preset_data_[i] = {this, preset_values[i]};
    }

    // What the strip shows and lights: each button's target, and each
    // preset's temperature line (the chamber's whole label).
    for (int i = 0; i < kMaxPresets; ++i) {
        lv_subject_set_int(&preset_target_subjects_[i],
                           helix::temperature_rules::degrees_to_deci(preset_values[i]));
    }
    for (int i = 0; i < kTempGraphVisiblePresets; ++i) {
        lv_subject_set_string(&preset_temp_subjects_[i],
                              helix::units::format_display_temp(preset_values[i + 1]).c_str());
    }

    // Chamber: hide a preset above the configured max_temp (e.g. 60°C on a
    // 50°C chamber). The controller owns the ceiling: trigger its async fetch
    // (no-op once known), then clamp each preset against it. Nozzle and bed
    // show every preset.
    helix::TemperatureController* c =
        mode_ == Mode::Chamber ? temp_control_panel_->controller() : nullptr;
    if (c) {
        c->ensure_limits(helix::HeaterType::Chamber);
    }
    for (int i = 0; i < kMaxPresets; ++i) {
        const bool show = !c || c->preset_visible(heater_type, preset_values[i]);
        lv_subject_set_int(&preset_visible_subjects_[i], show ? 1 : 0);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Preset / Custom callbacks
// ─────────────────────────────────────────────────────────────────────────────

void TempGraphOverlay::on_temp_graph_preset_clicked(lv_event_t* e) {
    auto* btn = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (!btn)
        return;

    // Derive preset index from button name (L069: ui_button owns user_data)
    const char* name = lv_obj_get_name(btn);
    if (!name)
        return;

    auto* self = &get_global_temp_graph_overlay();
    if (!self->temp_control_panel_)
        return;

    // Map button name to preset index: "Off" is 0 and preset_N is slot N-1. A
    // button named neither is no preset, and its click sends nothing.
    int preset_idx = -1;
    if (std::strstr(name, "preset_off") != nullptr) {
        preset_idx = 0;
    } else {
        const int slot = material_preset_slot(name);
        if (slot >= 0) {
            preset_idx = slot + 1;
        }
    }

    if (preset_idx < 0 || preset_idx >= kMaxPresets)
        return;
    auto& data = self->preset_data_[preset_idx];

    helix::HeaterType type;
    if (!mode_to_heater_type(self->mode_, type))
        return;

    // A material preset reads its slot once, at the tap: the target and the bed
    // and chamber a nozzle preset sends with it come from that one read, so an
    // edit made while the overlay is open never sends a mixed pair. Off and the
    // chamber's ladder send the value the strip shows.
    const bool slot_preset = preset_idx > 0 && type != helix::HeaterType::Chamber;
    const auto temps = slot_preset ? helix::presets::slot_temps(preset_idx - 1) : std::nullopt;
    int target_c = data.preset_value;
    if (slot_preset) {
        target_c = temps ? (type == helix::HeaterType::Nozzle ? temps->nozzle : temps->bed) : 0;
    }

    spdlog::debug("[TempGraphOverlay] Preset clicked: {}°C for heater {}", target_c,
                  static_cast<int>(type));

    // A nozzle preset goes to the target tool the card displays. The service's
    // nozzle mirror tracks the machine's active tool, so the optimistic local
    // set_heater is only correct when the target is mounted.
    auto& target = helix::ui::TargetTool::instance();
    const bool aimed_elsewhere = type == helix::HeaterType::Nozzle && !target.mounted();

    const auto send_targets = [&]() {
        if (!aimed_elsewhere) {
            self->temp_control_panel_->set_heater(
                type, self->temp_control_panel_->heater(type).current,
                helix::temperature_rules::degrees_to_deci(target_c));
        }

        // Send via the controller — it resolves the klipper name internally (chamber
        // never sends a stale HEATER=chamber) and shows the standard error toast.
        if (helix::TemperatureController* c = self->temp_control_panel_->controller()) {
            if (aimed_elsewhere) {
                c->set_target(target.extruder_name(), static_cast<double>(target_c),
                              {.toast = true});
            } else {
                c->set_target(type, static_cast<double>(target_c), {.toast = true});
            }
            // A nozzle material preset heats the bed, and the chamber on a printer
            // with a chamber heater, unless "Material presets heat the bed and
            // chamber" is off. Off (index 0) touches the nozzle alone.
            if (type == helix::HeaterType::Nozzle && temps) {
                const int chamber =
                    self->printer_state_
                        ? helix::presets::chamber_request(temps->chamber,
                                                          self->printer_state_->temperature_state())
                        : 0;
                const auto targets = helix::presets::heater_targets(temps->bed, chamber);
                if (targets.bed) {
                    c->set_target(helix::HeaterType::Bed, static_cast<double>(*targets.bed),
                                  {.toast = true});
                }
                if (targets.chamber) {
                    c->set_target(helix::HeaterType::Chamber, static_cast<double>(*targets.chamber),
                                  {.toast = true});
                }
            }
        }
    };

    // A material preset runs its macro by the rule every material preset uses,
    // the Filament panel's and the Home preheat tile's: the rule sends these
    // targets, before an additive macro or alone, and sends nothing with a
    // notice when the macro is not on this printer. A heating macro heats the
    // mounted tool, so a preset aimed at another sends its targets itself.
    if (type == helix::HeaterType::Nozzle && preset_idx > 0 && !aimed_elsewhere &&
        self->printer_state_) {
        const auto& hw = self->printer_state_->get_discovery();
        execute_material_preheat(
            get_moonraker_api(),
            plan_material_preheat(
                helix::MaterialSettingsManager::instance().find_override_for_material(
                    helix::presets::macro_material(preset_idx - 1)),
                hw, self->printer_state_->print_state().get_print_lifecycle()),
            send_targets, "[TempGraphOverlay]", hw);
        return;
    }
    send_targets();
}

void TempGraphOverlay::on_temp_graph_custom_clicked(lv_event_t* e) {
    (void)e;
    auto& overlay = get_global_temp_graph_overlay();
    if (!overlay.temp_control_panel_)
        return;

    helix::HeaterType type;
    if (!mode_to_heater_type(overlay.mode_, type))
        return;

    auto& heater = overlay.temp_control_panel_->heater(type);

    // Capture the target's extruder NOW. Showing the keypad stacks it on top
    // of this overlay, which deactivates the overlay before the user confirms,
    // and the confirm must still send to the tool the user was looking at,
    // not to whoever the machine considers active by then.
    overlay.keypad_ctx_ = {&overlay, type,
                           type == helix::HeaterType::Nozzle
                               ? helix::ui::TargetTool::instance().extruder_name()
                               : std::string()};

    // The service answers through the shared keypad-ceiling authority
    // (configured max over the heater default, async fetch triggered inside);
    // no controller → the heater's static config range.
    const float max_value =
        overlay.temp_control_panel_->custom_keypad_max(type, heater.config.keypad_range.max);

    // Seed the keypad. Chamber uses the effective target (heater target when
    // Heating, fan target when Maintaining) so the keypad pre-fills the value the
    // overlay already shows. The raw heater target reads 0 during M141 maintain
    // mode and would otherwise seed 0. A nozzle seeds from the target tool's
    // own target, not the service's active-tool mirror.
    int seed_deci = heater.target;
    if (type == helix::HeaterType::Nozzle) {
        if (lv_subject_t* t = lv_xml_get_subject(nullptr, "target_nozzle_target")) {
            seed_deci = lv_subject_get_int(t);
        }
    } else if (type == helix::HeaterType::Chamber && overlay.printer_state_) {
        if (auto* subj = overlay.printer_state_->temperature_state()
                             .get_chamber_effective_target_subject()) {
            seed_deci = lv_subject_get_int(subj);
        }
    }

    // The card shows the target tool, which need not be the active one: name
    // its extruder.
    std::string title = helix::ui::temperature::heater_keypad_title(type);
    if (type == helix::HeaterType::Nozzle && overlay.printer_state_) {
        if (std::string name = helix::ui::temperature::nozzle_display_name(
                overlay.printer_state_->temperature_state(),
                helix::ui::TargetTool::instance().extruder_name());
            !name.empty()) {
            title = std::move(name);
        }
    }
    ui_keypad_config_t keypad_config = {
        .initial_value = static_cast<float>(helix::temperature_rules::deci_to_degrees(seed_deci)),
        .min_value = heater.config.keypad_range.min,
        .max_value = max_value,
        .title_label = title.c_str(),
        .unit_label = "",
        .allow_decimal = false,
        .allow_negative = false,
        .callback = keypad_value_cb,
        .user_data = &overlay.keypad_ctx_,
        .temperature = true,
    };

    ui_keypad_show(&keypad_config);
}

void TempGraphOverlay::keypad_value_cb(float value, void* user_data) {
    auto* ctx = static_cast<KeypadCtx*>(user_data);
    if (!ctx || !ctx->overlay || !ctx->overlay->temp_control_panel_)
        return;

    int temp = static_cast<int>(value);

    spdlog::debug("[TempGraphOverlay] Custom temperature: {}°C for heater {}", temp,
                  static_cast<int>(ctx->type));

    // Send via the controller — resolves the klipper name internally and shows
    // the standard error toast on failure. A nozzle sends by the klipper name
    // captured when the keypad opened: the target tool's.
    if (helix::TemperatureController* c = ctx->overlay->temp_control_panel_->controller()) {
        if (ctx->type == helix::HeaterType::Nozzle && !ctx->klipper_name.empty()) {
            c->set_target(ctx->klipper_name, static_cast<double>(temp), {.toast = true});
        } else {
            c->set_target(ctx->type, static_cast<double>(temp), {.toast = true});
        }
    }
}

/// Open the graph on @p mode's heater over the screen the tapped row is on.
static void open_from_heater_row(lv_event_t* e, TempGraphOverlay::Mode mode) {
    auto* row = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (row) {
        get_global_temp_graph_overlay().open(mode, lv_obj_get_screen(row));
    }
}

void helix::ui::register_heater_row_callbacks() {
    lv_xml_register_event_cb(nullptr, "on_heater_row_nozzle", [](lv_event_t* e) {
        open_from_heater_row(e, TempGraphOverlay::Mode::Nozzle);
    });
    lv_xml_register_event_cb(nullptr, "on_heater_row_bed", [](lv_event_t* e) {
        open_from_heater_row(e, TempGraphOverlay::Mode::Bed);
    });
    lv_xml_register_event_cb(nullptr, "on_heater_row_chamber", [](lv_event_t* e) {
        open_from_heater_row(e, TempGraphOverlay::Mode::Chamber);
    });
    lv_xml_register_event_cb(nullptr, "heater_row_fit", [](lv_event_t* e) {
        fit_heater_row(static_cast<lv_obj_t*>(lv_event_get_current_target(e)));
    });
}
