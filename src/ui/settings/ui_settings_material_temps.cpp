// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_material_temps.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_panel_common.h"
#include "ui_row_text.h"
#include "ui_temperature_utils.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "core/temperature_units.h"
#include "filament_database.h"
#include "i_moonraker_api.h"
#include "material_settings_manager.h"
#include "max_flow.h"
#include "printer_state.h"
#include "sort_small.h"
#include "temperature_controller.h"
#include "translation_loader.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <utility>
#include <vector>

namespace helix::settings {

/// The bounds the edit inputs accept: properties of the fields themselves.
/// The printer's live ceiling is a send-time bound (TemperatureController),
/// never a database bound.
constexpr int kNozzleInputAbsMaxC = 500;
constexpr int kBedInputAbsMaxC = 200;
constexpr int kChamberInputAbsMaxC = 120;

// A field's bounds as its error states them: the lower one bare, the upper one
// with its unit ("100-500°C" / "212-932°F"), each in the display unit.
static void temp_input_range_msg(char* msg, size_t size, const char* fmt, int min_c, int max_c) {
    snprintf(msg, size, lv_tr(fmt), helix::units::to_display_temp_whole(min_c),
             helix::units::format_display_temp(max_c).c_str());
}

/// The limit a material falls back to with no value of its own: its shipped
/// type's, else its family's.
static float default_max_flow(const std::string& material) {
    auto in = helix::max_flow::material_inputs(material, "");
    in.user = 0.0f;
    return helix::max_flow::material_limit(in).mm3_s;
}

// INITIALIZATION

void MaterialTempsOverlay::init_subjects() {
    // View toggle subject: 0=list, 1=editing
    UI_MANAGED_SUBJECT_INT(editing_subject_, 0, "material_editing", subjects_);

    // Edit view text subjects
    UI_MANAGED_SUBJECT_STRING(edit_name_subject_, edit_name_buf_, "", "material_edit_name",
                              subjects_);

    UI_MANAGED_SUBJECT_STRING(edit_defaults_subject_, edit_defaults_buf_, "",
                              "material_edit_defaults", subjects_);

    UI_MANAGED_SUBJECT_INT(has_macro_subject_, 0, "material_has_macro", subjects_);

    // A material's macro starts as its whole heat-up.
    UI_MANAGED_SUBJECT_INT(macro_heats_subject_, 1, "material_macro_heats", subjects_);

    UI_MANAGED_SUBJECT_INT(shipped_subject_, 1, "material_edit_is_shipped", subjects_);

    // 1 once a field differs from what the edit view opened with: enables Save
    // and makes Back ask before dropping the edits.
    UI_MANAGED_SUBJECT_INT(dirty_subject_, 0, "material_edit_dirty", subjects_);
}

void MaterialTempsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_material_save", [](lv_event_t*) { get_material_temps_overlay().handle_save(); }},
        {"on_material_reset_defaults",
         [](lv_event_t*) { get_material_temps_overlay().handle_reset_defaults(); }},
        {"on_macro_dropdown_changed",
         [](lv_event_t*) { get_material_temps_overlay().handle_macro_dropdown_changed(); }},
        {"on_macro_heating_changed",
         [](lv_event_t* e) { get_material_temps_overlay().handle_macro_heating_changed(e); }},
        {"on_material_field_changed",
         [](lv_event_t*) { get_material_temps_overlay().mark_dirty(); }},
        // The header's back button, so a tap in the edit view returns to the list.
        {"on_material_back_clicked", on_back_clicked},
    });
}

// UI CREATION

lv_obj_t* MaterialTempsOverlay::create(lv_obj_t* parent) {
    spdlog::debug("[{}] Creating overlay...", get_name());

    overlay_root_ = helix::ui::create_xml_hidden(parent, "material_temps_overlay");
    if (!overlay_root_) {
        spdlog::error("[{}] Failed to create overlay from XML", get_name());
        return nullptr;
    }

    // Cache view refs
    list_view_ = helix::ui::find_required(overlay_root_, "material_list_view", get_name());
    edit_view_ = helix::ui::find_required(overlay_root_, "material_edit_view", get_name());
    macro_dropdown_ = helix::ui::find_required(edit_view_, "macro_dropdown", get_name());

    spdlog::info("[{}] Overlay created", get_name());
    return overlay_root_;
}

void MaterialTempsOverlay::before_show() {
    show_list_view();
    if (!opening_material_.empty()) {
        handle_material_row_clicked(std::exchange(opening_material_, {}));
    }
}

void MaterialTempsOverlay::show_material(lv_obj_t* parent_screen,
                                         const std::string& material_name) {
    opening_material_ = material_name;
    if (!show(parent_screen)) {
        opening_material_.clear();
    }
}

// LIFECYCLE

void MaterialTempsOverlay::on_activate() {
    OverlayBase::on_activate();
    populate_material_list();
}

// LIST VIEW

void MaterialTempsOverlay::populate_material_list() {
    if (!list_view_) {
        return;
    }

    // Clear existing children. Using safe_clean_children rather than
    // lv_obj_clean because populate_material_list() runs from inside
    // LV_EVENT_CLICKED dispatch (handle_save / handle_back / handle_reset);
    // a sync clean in that context corrupts LVGL's event linked list. [L081]
    helix::ui::safe_clean_children(list_view_);

    // Sort materials alphabetically by name
    const auto table = filament::materials();
    std::vector<const filament::MaterialInfo*> sorted;
    sorted.reserve(table->size());
    for (const auto& mat : *table) {
        sorted.push_back(&mat);
    }
    helix::sort_small(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) {
        return strcasecmp(a->name, b->name) < 0;
    });

    auto& mgr = MaterialSettingsManager::instance();

    for (const auto* entry : sorted) {
        const auto& mat = *entry;

        // The table rows already carry the user's overrides
        int nozzle_min = mat.nozzle_min;
        int nozzle_max = mat.nozzle_max;
        int bed_temp = mat.bed_temp;
        bool has_override = mgr.has_override(mat.name) && !mat.user_defined;

        char nozzle_buf[24];
        helix::ui::temperature::format_temperature_range(nozzle_min, nozzle_max, nozzle_buf,
                                                         sizeof(nozzle_buf), false);
        char temp_buf[48];
        snprintf(temp_buf, sizeof(temp_buf), "%s / %s", nozzle_buf,
                 helix::units::format_display_temp(bed_temp).c_str());

        const char* attrs[] = {
            "temps_text", temp_buf, "hide_override", has_override ? "false" : "true", nullptr,
        };
        auto* row = static_cast<lv_obj_t*>(lv_xml_create(list_view_, "material_temps_row", attrs));
        if (!row) {
            continue;
        }
        lv_obj_set_name(row, mat.name);
        helix::ui::set_row_label_text(row, "material_name", mat.name);
        lv_obj_add_event_cb(row, on_material_row_clicked, LV_EVENT_CLICKED, nullptr);
    }

    spdlog::debug("[{}] Populated {} materials", get_name(), sorted.size());
}

// EDIT VIEW

void MaterialTempsOverlay::show_edit_view(const std::string& material_name) {
    editing_material_ = material_name;

    // The shipped row is the default. A user-defined type has none, so its own
    // values stand in and there is nothing to reset to.
    auto shipped = filament::find_shipped_material(material_name);
    auto base = shipped ? shipped : filament::find_material(material_name);
    int default_nozzle_min = base ? base->nozzle_min : 0;
    int default_nozzle_max = base ? base->nozzle_max : 0;
    int default_bed = base ? base->bed_temp : 0;
    int default_chamber = base ? base->chamber_temp_c : 0;
    lv_subject_set_int(&shipped_subject_, shipped ? 1 : 0);

    // Get current effective values (with overrides if any)
    auto& mgr = MaterialSettingsManager::instance();
    const auto* ovr = mgr.get_override(material_name);
    int cur_nozzle_min = (ovr && ovr->nozzle_min) ? *ovr->nozzle_min : default_nozzle_min;
    int cur_nozzle_max = (ovr && ovr->nozzle_max) ? *ovr->nozzle_max : default_nozzle_max;
    int cur_bed = (ovr && ovr->bed_temp) ? *ovr->bed_temp : default_bed;
    int cur_chamber = (ovr && ovr->chamber_temp) ? *ovr->chamber_temp : default_chamber;

    snprintf(edit_name_buf_, sizeof(edit_name_buf_), "%s", material_name.c_str());
    lv_subject_set_string(&edit_name_subject_, edit_name_buf_);

    // Update defaults hint. It mentions the chamber exactly when the chamber column
    // is shown, so it reads the capability that column binds.
    lv_subject_t* chamber_column = lv_xml_get_subject(nullptr, "printer_has_chamber_heater");
    const bool has_chamber = chamber_column && lv_subject_get_int(chamber_column) != 0;
    char nozzle_range[24];
    helix::ui::temperature::format_temperature_range(default_nozzle_min, default_nozzle_max,
                                                     nozzle_range, sizeof(nozzle_range));
    const float default_flow = default_max_flow(material_name);
    const std::string flow = helix::max_flow::flow_label(default_flow);
    if (has_chamber && default_flow > 0.0f) {
        snprintf(edit_defaults_buf_, sizeof(edit_defaults_buf_),
                 lv_tr("Default: %s nozzle, %s bed, %s chamber, %s flow"), nozzle_range,
                 helix::units::format_display_temp(default_bed).c_str(),
                 helix::units::format_display_temp(default_chamber).c_str(), flow.c_str());
    } else if (default_flow > 0.0f) {
        snprintf(edit_defaults_buf_, sizeof(edit_defaults_buf_),
                 lv_tr("Default: %s nozzle, %s bed, %s flow"), nozzle_range,
                 helix::units::format_display_temp(default_bed).c_str(), flow.c_str());
    } else if (has_chamber) {
        snprintf(edit_defaults_buf_, sizeof(edit_defaults_buf_),
                 lv_tr("Default: %s nozzle, %s bed, %s chamber"), nozzle_range,
                 helix::units::format_display_temp(default_bed).c_str(),
                 helix::units::format_display_temp(default_chamber).c_str());
    } else {
        snprintf(edit_defaults_buf_, sizeof(edit_defaults_buf_),
                 lv_tr("Default: %s nozzle, %s bed"), nozzle_range,
                 helix::units::format_display_temp(default_bed).c_str());
    }
    lv_subject_set_string(&edit_defaults_subject_, edit_defaults_buf_);

    // Populate input fields. The chamber input is always filled even when its
    // column is hidden: handle_save() reads it back, which keeps a stored
    // chamber override intact on a printer whose heater is (currently) absent.
    if (edit_view_) {
        lv_obj_t* nozzle_min_input =
            helix::ui::find_required(edit_view_, "edit_nozzle_min", get_name());
        lv_obj_t* nozzle_max_input =
            helix::ui::find_required(edit_view_, "edit_nozzle_max", get_name());
        lv_obj_t* bed_temp_input =
            helix::ui::find_required(edit_view_, "edit_bed_temp", get_name());
        lv_obj_t* chamber_temp_input =
            helix::ui::find_required(edit_view_, "edit_chamber_temp", get_name());

        char buf[8];
        if (nozzle_min_input) {
            snprintf(buf, sizeof(buf), "%d", helix::units::to_display_temp_whole(cur_nozzle_min));
            lv_textarea_set_text(nozzle_min_input, buf);
        }
        if (nozzle_max_input) {
            snprintf(buf, sizeof(buf), "%d", helix::units::to_display_temp_whole(cur_nozzle_max));
            lv_textarea_set_text(nozzle_max_input, buf);
        }
        if (bed_temp_input) {
            snprintf(buf, sizeof(buf), "%d", helix::units::to_display_temp_whole(cur_bed));
            lv_textarea_set_text(bed_temp_input, buf);
        }
        if (chamber_temp_input) {
            snprintf(buf, sizeof(buf), "%d", helix::units::to_display_temp_whole(cur_chamber));
            lv_textarea_set_text(chamber_temp_input, buf);
        }
        // Empty uses the default, which the placeholder shows.
        if (lv_obj_t* flow_input =
                helix::ui::find_required(edit_view_, "edit_max_flow", get_name())) {
            const float user = (ovr && ovr->max_flow_mm3_s) ? *ovr->max_flow_mm3_s : 0.0f;
            lv_textarea_set_text(flow_input, helix::max_flow::text_for_field(user).c_str());
            lv_textarea_set_placeholder_text(
                flow_input,
                helix::max_flow::text_for_field(default_max_flow(material_name)).c_str());
        }
    }

    // Populate macro dropdown and select current override
    populate_macro_dropdown();
    std::string current_macro;
    if (ovr && ovr->names_a_macro()) {
        current_macro = *ovr->preheat_macro;
    }
    const bool switch_on = !ovr || ovr->macro_heats();
    // Select the current macro in the dropdown
    if (macro_dropdown_) {
        uint32_t sel = 0; // Default to "None"
        for (size_t i = 0; i < macro_names_.size(); ++i) {
            if (macro_names_[i] == current_macro) {
                sel = static_cast<uint32_t>(i);
                break;
            }
        }
        lv_dropdown_set_selected(macro_dropdown_, sel);
    }
    lv_subject_set_int(&has_macro_subject_, current_macro.empty() ? 0 : 1);

    lv_subject_set_int(&macro_heats_subject_, switch_on ? 1 : 0);

    // Filling the inputs fired their change events; what the view opened with
    // is the clean state.
    set_dirty(false);

    // Switch to edit view
    lv_subject_set_int(&editing_subject_, 1);
    spdlog::debug("[{}] Editing material: {}", get_name(), material_name);
}

void MaterialTempsOverlay::show_list_view() {
    editing_material_.clear();
    set_dirty(false);
    lv_subject_set_int(&editing_subject_, 0);
}

void MaterialTempsOverlay::return_to_list() {
    int scroll_y = list_view_ ? lv_obj_get_scroll_y(list_view_) : 0;
    show_list_view();
    populate_material_list();
    if (list_view_ && scroll_y > 0) {
        lv_obj_scroll_to_y(list_view_, scroll_y, LV_ANIM_OFF);
    }
}

void MaterialTempsOverlay::mark_dirty() {
    if (!editing_material_.empty()) {
        set_dirty(true);
    }
}

void MaterialTempsOverlay::set_dirty(bool dirty) {
    lv_subject_set_int(&dirty_subject_, dirty ? 1 : 0);
}

bool MaterialTempsOverlay::is_dirty() const {
    return lv_subject_get_int(dirty_subject_.get()) != 0;
}

// EVENT HANDLERS

void MaterialTempsOverlay::handle_material_row_clicked(const std::string& material_name) {
    spdlog::debug("[{}] Material row clicked: {}", get_name(), material_name);
    show_edit_view(material_name);
}

void MaterialTempsOverlay::handle_save() {
    if (editing_material_.empty() || !edit_view_) {
        return;
    }

    // Read input values
    lv_obj_t* nozzle_min_input =
        helix::ui::find_required(edit_view_, "edit_nozzle_min", get_name());
    lv_obj_t* nozzle_max_input =
        helix::ui::find_required(edit_view_, "edit_nozzle_max", get_name());
    lv_obj_t* bed_temp_input = helix::ui::find_required(edit_view_, "edit_bed_temp", get_name());
    lv_obj_t* chamber_temp_input =
        helix::ui::find_required(edit_view_, "edit_chamber_temp", get_name());

    if (!nozzle_min_input || !nozzle_max_input || !bed_temp_input || !chamber_temp_input) {
        return;
    }

    const char* min_text = lv_textarea_get_text(nozzle_min_input);
    const char* max_text = lv_textarea_get_text(nozzle_max_input);
    const char* bed_text = lv_textarea_get_text(bed_temp_input);
    const char* chamber_text = lv_textarea_get_text(chamber_temp_input);

    if (!min_text || !min_text[0] || !max_text || !max_text[0] || !bed_text || !bed_text[0] ||
        !chamber_text || !chamber_text[0]) {
        ToastManager::instance().show(ToastSeverity::WARNING, lv_tr("All fields are required"),
                                      3000);
        return;
    }

    // The fields hold the display unit; the material stores Celsius.
    int nozzle_min = helix::units::display_temp_to_celsius(atoi(min_text));
    int nozzle_max = helix::units::display_temp_to_celsius(atoi(max_text));
    int bed_temp = helix::units::display_temp_to_celsius(atoi(bed_text));
    int chamber_temp = helix::units::display_temp_to_celsius(atoi(chamber_text));

    // The edit view enforces only the fields' own bounds. The printer's live
    // ceiling is applied where a target is sent (TemperatureController), so a
    // material definition can carry values the current printer cannot reach -
    // they clamp at send, not at save.
    if (nozzle_min < 100 || nozzle_max < 100 || nozzle_min > kNozzleInputAbsMaxC ||
        nozzle_max > kNozzleInputAbsMaxC) {
        char msg[kToastBufBytes];
        temp_input_range_msg(msg, sizeof(msg), TR_NOOP("Nozzle temp must be %d-%s"), 100,
                             kNozzleInputAbsMaxC);
        ToastManager::instance().show(ToastSeverity::WARNING, msg, 3000);
        return;
    }
    if (bed_temp < 0 || bed_temp > kBedInputAbsMaxC) {
        char msg[kToastBufBytes];
        temp_input_range_msg(msg, sizeof(msg), TR_NOOP("Bed temp must be %d-%s"), 0,
                             kBedInputAbsMaxC);
        ToastManager::instance().show(ToastSeverity::WARNING, msg, 3000);
        return;
    }
    if (chamber_temp < 0 || chamber_temp > kChamberInputAbsMaxC) {
        char msg[kToastBufBytes];
        temp_input_range_msg(msg, sizeof(msg), TR_NOOP("Chamber temp must be %d-%s"), 0,
                             kChamberInputAbsMaxC);
        ToastManager::instance().show(ToastSeverity::WARNING, msg, 3000);
        return;
    }
    if (nozzle_min > nozzle_max) {
        ToastManager::instance().show(ToastSeverity::WARNING, lv_tr("Nozzle min cannot exceed max"),
                                      3000);
        return;
    }
    std::optional<float> max_flow;
    if (lv_obj_t* flow_input = helix::ui::find_required(edit_view_, "edit_max_flow", get_name())) {
        const char* flow_text = lv_textarea_get_text(flow_input);
        max_flow = helix::max_flow::parse_field(flow_text ? flow_text : "");
        if (max_flow && *max_flow <= 0.0f) {
            char msg[kToastBufBytes];
            snprintf(msg, sizeof(msg), lv_tr("Max flow must be %s-%s mm³/s"),
                     helix::max_flow::text_for_field(helix::max_flow::kMinSettableMm3S).c_str(),
                     helix::max_flow::text_for_field(helix::max_flow::kMaxSettableMm3S).c_str());
            ToastManager::instance().show(ToastSeverity::WARNING, msg, 3000);
            return;
        }
    }

    // Sparse against the shipped row. A user-defined type has no shipped row,
    // so every value is written: they are its definition.
    filament::MaterialOverride ovr;
    const auto shipped = filament::find_shipped_material(editing_material_);
    if (!shipped || nozzle_min != shipped->nozzle_min)
        ovr.nozzle_min = nozzle_min;
    if (!shipped || nozzle_max != shipped->nozzle_max)
        ovr.nozzle_max = nozzle_max;
    if (!shipped || bed_temp != shipped->bed_temp)
        ovr.bed_temp = bed_temp;
    if (!shipped || chamber_temp != shipped->chamber_temp_c)
        ovr.chamber_temp = chamber_temp;
    if (max_flow && (!shipped || *max_flow != default_max_flow(editing_material_)))
        ovr.max_flow_mm3_s = max_flow;

    if (macro_dropdown_) {
        uint32_t sel = lv_dropdown_get_selected(macro_dropdown_);
        if (sel < macro_names_.size() && !macro_names_[sel].empty()) {
            ovr.preheat_macro = macro_names_[sel];
            const bool switch_checked = lv_subject_get_int(&macro_heats_subject_) != 0;
            if (!switch_checked) {
                ovr.macro_handles_heating = false;
            }
        }
    }

    // Only save if there are actual overrides
    if (ovr.nozzle_min || ovr.nozzle_max || ovr.bed_temp || ovr.chamber_temp || ovr.preheat_macro ||
        ovr.max_flow_mm3_s) {
        MaterialSettingsManager::instance().set_override(editing_material_, ovr);
    } else {
        // All values match defaults — clear any existing override
        MaterialSettingsManager::instance().clear_override(editing_material_);
    }

    spdlog::info("[{}] Saved overrides for {}", get_name(), editing_material_);
    ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Temperatures saved"), 2000);
    return_to_list();
}

void MaterialTempsOverlay::handle_back_clicked() {
    if (lv_subject_get_int(&editing_subject_) != 0) {
        if (is_dirty()) {
            show_discard_confirmation();
        } else {
            return_to_list();
        }
    } else {
        // In list view — close overlay
        helix::nav::go_back();
    }
}

void MaterialTempsOverlay::handle_reset_defaults() {
    if (editing_material_.empty()) {
        return;
    }

    MaterialSettingsManager::instance().clear_override(editing_material_);
    spdlog::info("[{}] Reset {} to defaults", get_name(), editing_material_);
    return_to_list();
}

void MaterialTempsOverlay::show_discard_confirmation() {
    if (discard_dialog_) {
        return;
    }
    // Every way the dialog closes clears the handle; only Discard leaves the edits.
    helix::ui::ConfirmOptions opts;
    opts.on_cancel = [] { get_material_temps_overlay().discard_dialog_ = nullptr; };
    opts.on_dismiss = [] { get_material_temps_overlay().discard_dialog_ = nullptr; };
    discard_dialog_ = helix::ui::modal_confirm(
        lv_tr("Discard Changes?"), lv_tr("You have unsaved changes. Discard them?"),
        ModalSeverity::Warning, lv_tr("Discard"),
        [] {
            auto& overlay = get_material_temps_overlay();
            overlay.discard_dialog_ = nullptr;
            overlay.return_to_list();
        },
        opts);
    if (!discard_dialog_) {
        spdlog::error("[{}] Failed to show discard confirmation dialog", get_name());
    }
}

void MaterialTempsOverlay::on_ui_destroyed() {
    if (discard_dialog_) {
        Modal::hide(discard_dialog_);
        discard_dialog_ = nullptr;
    }
    list_view_ = nullptr;
    edit_view_ = nullptr;
    macro_dropdown_ = nullptr;
}

// MACRO DROPDOWN

void MaterialTempsOverlay::populate_macro_dropdown() {
    if (!macro_dropdown_)
        return;

    macro_names_.clear();
    macro_names_.push_back(""); // Index 0 = "None" (empty string = no macro)

    std::string options = lv_tr("None");

    auto* api = get_moonraker_api();
    if (api) {
        const auto& macros = api->hardware().macros();
        std::vector<std::string> sorted(macros.begin(), macros.end());
        std::sort(sorted.begin(), sorted.end());

        for (const auto& name : sorted) {
            if (!name.empty() && name[0] == '_')
                continue; // Skip system macros
            macro_names_.push_back(name);
            options += "\n";
            options += name;
        }
    }

    lv_dropdown_set_options(macro_dropdown_, options.c_str());
}

void MaterialTempsOverlay::handle_macro_dropdown_changed() {
    if (!macro_dropdown_)
        return;

    uint32_t sel = lv_dropdown_get_selected(macro_dropdown_);
    bool has_macro = sel < macro_names_.size() && !macro_names_[sel].empty();
    lv_subject_set_int(&has_macro_subject_, has_macro ? 1 : 0);
    mark_dirty();

    spdlog::debug("[{}] Macro dropdown changed: index={} name='{}'", get_name(), sel,
                  (sel < macro_names_.size()) ? macro_names_[sel] : "(invalid)");
}

void MaterialTempsOverlay::handle_macro_heating_changed(lv_event_t* e) {
    const auto* toggle = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    lv_subject_set_int(&macro_heats_subject_, lv_obj_has_state(toggle, LV_STATE_CHECKED) ? 1 : 0);
    mark_dirty();
}

// STATIC CALLBACKS

// Attached with lv_obj_add_event_cb: the rows and the back button are built in
// code, so there is no XML slot to register against.
void MaterialTempsOverlay::on_material_row_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[MaterialTempsOverlay] on_material_row_clicked");
    auto* row = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    const char* name = lv_obj_get_name(row);
    if (name) {
        get_material_temps_overlay().handle_material_row_clicked(name);
    }
    LVGL_SAFE_EVENT_CB_END();
}

void MaterialTempsOverlay::on_back_clicked(lv_event_t* /*e*/) {
    LVGL_SAFE_EVENT_CB_BEGIN("[MaterialTempsOverlay] on_back_clicked");
    get_material_temps_overlay().handle_back_clicked();
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace helix::settings
