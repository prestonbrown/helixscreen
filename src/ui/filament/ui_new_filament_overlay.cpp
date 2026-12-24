// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_new_filament_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_color_picker_page.h"
#include "ui_swatch.h"
#include "ui_toast_manager.h"

#include "color_recents.h"
#include "color_utils.h"
#include "core/temperature_units.h"
#include "filament_database.h"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <cstdlib>

namespace helix::ui {

namespace {

lv_obj_t* field_in(lv_obj_t* root, const char* name) {
    return root ? lv_obj_find_by_name(root, name) : nullptr;
}

std::string field_text_of(lv_obj_t* root, const char* name) {
    lv_obj_t* field = field_in(root, name);
    const char* text = field ? lv_textarea_get_text(field) : nullptr;
    return text ? text : "";
}

/// The field holds the display unit; the filament stores Celsius.
int celsius_of(lv_obj_t* root, const char* name) {
    const std::string text = field_text_of(root, name);
    return text.empty() ? 0 : helix::units::display_temp_to_celsius(std::atoi(text.c_str()));
}

void set_temp_field(lv_obj_t* root, const char* name, int celsius) {
    if (lv_obj_t* field = field_in(root, name)) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", helix::units::to_display_temp_whole(celsius));
        lv_textarea_set_text(field, buf);
    }
}

} // namespace

NewFilamentOverlay::NewFilamentOverlay() = default;
NewFilamentOverlay::~NewFilamentOverlay() = default;

bool NewFilamentOverlay::open(lv_obj_t* parent, AddCallback on_add) {
    on_add_ = std::move(on_add);
    return show(parent);
}

void NewFilamentOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(material_error_subject_, 0, "new_filament_material_error", subjects_);
    UI_MANAGED_SUBJECT_INT(color_error_subject_, 0, "new_filament_color_error", subjects_);
}

void NewFilamentOverlay::register_callbacks() {
    register_xml_callbacks({
        {"new_filament_material_changed_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<NewFilamentOverlay>(e))
                 self->handle_material_changed();
         }},
        {"new_filament_pick_color_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<NewFilamentOverlay>(e))
                 self->handle_pick_color();
         }},
        {"new_filament_save_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<NewFilamentOverlay>(e))
                 self->handle_save();
         }},
    });
}

void NewFilamentOverlay::before_show() {
    FormPanelOverlay::before_show();
    lv_subject_set_int(&material_error_subject_, 0);
    lv_subject_set_int(&color_error_subject_, 0);
    color_hex_.clear();
    color_name_.clear();
    density_ = 0;

    // The material list comes from the filament database; the first entry is the default,
    // and picking one fills the temperatures and density.
    const auto names = filament::get_all_material_names();
    lv_obj_t* dropdown = field_in(get_root(), "material_dropdown");
    if (dropdown && !names.empty()) {
        std::string options;
        for (size_t i = 0; i < names.size(); ++i) {
            if (i > 0)
                options += '\n';
            options += names[i];
        }
        lv_dropdown_set_options(dropdown, options.c_str());
        lv_dropdown_set_selected(dropdown, 0);
        apply_material(names[0]);
    } else {
        material_.clear();
    }
    baseline_ = read_form();
}

void NewFilamentOverlay::on_deactivating(DeactivateReason reason) {
    if (reason != DeactivateReason::Suspended) {
        color_picker_.reset();
    }
    FormPanelOverlay::on_deactivating(reason);
}

NewFilamentDraft NewFilamentOverlay::read_form() const {
    lv_obj_t* root = get_root();
    NewFilamentDraft d;
    d.material = material_;
    d.name = field_text_of(root, "new_filament_name");
    d.color_hex = color_hex_;
    d.color_name = color_name_;
    d.nozzle_min = celsius_of(root, "nozzle_temp_min");
    d.nozzle_max = celsius_of(root, "nozzle_temp_max");
    d.bed_min = celsius_of(root, "bed_temp_min");
    d.bed_max = celsius_of(root, "bed_temp_max");
    d.density = density_;
    d.weight = std::atof(field_text_of(root, "filament_weight").c_str());
    d.spool_weight = std::atof(field_text_of(root, "filament_spool_weight").c_str());
    return d;
}

bool NewFilamentOverlay::form_dirty() const {
    return get_root() != nullptr && read_form() != baseline_;
}

void NewFilamentOverlay::apply_material(const std::string& material) {
    material_ = material;
    const auto info = filament::find_material(material);
    if (!info.has_value()) {
        spdlog::debug("[{}] Material '{}' not in the database, no auto-fill", get_name(), material);
        return;
    }
    density_ = static_cast<double>(info->density_g_cm3);
    lv_obj_t* root = get_root();
    set_temp_field(root, "nozzle_temp_min", info->nozzle_min);
    set_temp_field(root, "nozzle_temp_max", info->nozzle_max);
    set_temp_field(root, "bed_temp_min", info->bed_temp);
    set_temp_field(root, "bed_temp_max", info->bed_temp);
    spdlog::debug("[{}] Auto-filled {}: nozzle {}-{}, bed {}, density {:.2f}", get_name(), material,
                  info->nozzle_min, info->nozzle_max, info->bed_temp, density_);
}

void NewFilamentOverlay::set_color(const std::string& hex, const std::string& name) {
    color_hex_ = hex;
    color_name_ = name;
    lv_subject_set_int(&color_error_subject_, 0);
    const auto rgb = helix::parse_hex_color(hex);
    if (lv_obj_t* swatch = field_in(get_root(), "filament_color_swatch"); swatch && rgb) {
        apply_swatch_color(swatch, *rgb, "");
    }
}

void NewFilamentOverlay::handle_material_changed() {
    char buf[64] = {};
    lv_obj_t* dropdown = field_in(get_root(), "material_dropdown");
    if (!dropdown)
        return;
    lv_dropdown_get_selected_str(dropdown, buf, sizeof(buf));
    apply_material(buf);
    lv_subject_set_int(&material_error_subject_, 0);
}

void NewFilamentOverlay::handle_pick_color() {
    if (!color_picker_) {
        color_picker_ = std::make_unique<ColorPickerPanel>();
    }
    color_picker_->set_color_callback([this](uint32_t rgb, const std::string& name) {
        char hex[8];
        std::snprintf(hex, sizeof(hex), "%06X", rgb);
        set_color(hex, name);
    });
    const uint32_t initial = helix::parse_hex_color(color_hex_).value_or(0x808080);
    color_picker_->show_with_color(lv_obj_get_screen(get_root()), initial);
}

void NewFilamentOverlay::handle_save() {
    if (!begin_save())
        return;
    NewFilamentDraft draft = read_form();

    // A missing required field turns its label red.
    const bool material_missing = draft.material.empty();
    const bool color_missing = draft.color_hex.empty();
    lv_subject_set_int(&material_error_subject_, material_missing ? 1 : 0);
    lv_subject_set_int(&color_error_subject_, color_missing ? 1 : 0);
    if (material_missing || color_missing) {
        spdlog::warn("[{}] Cannot create filament: missing required fields", get_name());
        ToastManager::instance().show(ToastSeverity::WARNING,
                                      lv_tr("Please fill in the highlighted fields"));
        end_save();
        return;
    }
    if (!on_add_ || !on_add_(draft)) {
        end_save(); // refused: the panel stays open with what was typed
        return;
    }
    leave();
}

} // namespace helix::ui
