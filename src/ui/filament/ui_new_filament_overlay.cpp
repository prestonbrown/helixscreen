// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_new_filament_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_toast_manager.h"

#include "core/temperature_units.h"
#include "core/text_io.h"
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

bool NewFilamentOverlay::open(lv_obj_t* parent, std::string brand, std::string material,
                              std::vector<std::string> materials, AddCallback on_add) {
    materials_ = std::move(materials);
    opening_brand_ = std::move(brand);
    opening_material_ = std::move(material);
    on_add_ = std::move(on_add);
    return show(parent);
}

void NewFilamentOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(brand_error_subject_, 0, "new_filament_brand_error", subjects_);
}

void NewFilamentOverlay::register_callbacks() {
    register_xml_callbacks({
        {"new_filament_material_changed_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<NewFilamentOverlay>(e))
                 self->handle_material_changed();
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
    lv_subject_set_int(&brand_error_subject_, 0);
    density_ = 0;
    lv_obj_t* root = get_root();
    if (lv_obj_t* brand = field_in(root, "new_filament_brand")) {
        lv_textarea_set_text(brand, opening_brand_.c_str());
    }

    // Picking a material the filament database knows fills the temperatures and density.
    const auto& names = materials_;
    lv_obj_t* dropdown = field_in(root, "material_dropdown");
    material_.clear();
    if (dropdown && !names.empty()) {
        std::string options;
        uint32_t selected = 0;
        for (size_t i = 0; i < names.size(); ++i) {
            if (i > 0)
                options += '\n';
            options += names[i];
            if (helix::text_io::equals_ignore_case(names[i], opening_material_)) {
                selected = static_cast<uint32_t>(i);
            }
        }
        lv_dropdown_set_options(dropdown, options.c_str());
        lv_dropdown_set_selected(dropdown, selected);
        apply_material(names[selected]);
    }
    baseline_ = read_form();
}

NewFilamentDraft NewFilamentOverlay::read_form() const {
    lv_obj_t* root = get_root();
    NewFilamentDraft d;
    d.brand = helix::text_io::trim(field_text_of(root, "new_filament_brand"));
    d.name = helix::text_io::trim(field_text_of(root, "new_filament_name"));
    d.material = material_;
    d.nozzle_min = celsius_of(root, "nozzle_temp_min");
    d.nozzle_max = celsius_of(root, "nozzle_temp_max");
    d.bed_min = celsius_of(root, "bed_temp_min");
    d.bed_max = celsius_of(root, "bed_temp_max");
    d.density = density_;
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
    density_ = info->density_g_cm3;
    lv_obj_t* root = get_root();
    set_temp_field(root, "nozzle_temp_min", info->nozzle_min);
    set_temp_field(root, "nozzle_temp_max", info->nozzle_max);
    set_temp_field(root, "bed_temp_min", info->bed_temp);
    set_temp_field(root, "bed_temp_max", info->bed_temp);
}

void NewFilamentOverlay::handle_material_changed() {
    char buf[64] = {};
    lv_obj_t* dropdown = field_in(get_root(), "material_dropdown");
    if (!dropdown)
        return;
    lv_dropdown_get_selected_str(dropdown, buf, sizeof(buf));
    apply_material(buf);
}

void NewFilamentOverlay::handle_save() {
    if (!begin_save())
        return;
    const NewFilamentDraft draft = read_form();

    // A missing brand turns its label red.
    lv_subject_set_int(&brand_error_subject_, draft.brand.empty() ? 1 : 0);
    if (draft.brand.empty()) {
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
