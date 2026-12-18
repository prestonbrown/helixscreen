// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_product_edit_modal.h"

#include "ui_toast_manager.h"

#include "core/subject.h"
#include "core/temperature_units.h"
#include "core/text_io.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "json_utils.h"
#include "lvgl.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>
#include <vector>

namespace helix::ui {

using helix::printer::EffectiveFilament;
using helix::printer::FilamentCatalog;

namespace {

/// True if @p id is present in the shipped (built-in-only) catalog. Decides the
/// secondary button label (Delete vs Restore Defaults); the resolved values
/// themselves come from FilamentCatalog::load_full().
bool id_in_builtin(const std::string& id) {
    const std::string path = FilamentCatalog::builtin_asset_path();
    if (path.empty())
        return false;
    FilamentCatalog builtin = FilamentCatalog::load_from_file(path, /*codes_only=*/false, "");
    return builtin.resolve_id(id) != nullptr;
}

/// True if an authored overlay entry already exists for @p id.
bool id_in_overlay(const std::string& id) {
    for (const auto& p : FilamentCatalog::load_user_products()) {
        if (p.is_object() && helix::json_util::safe_string(p, "id", "") == id)
            return true;
    }
    return false;
}

void set_input_text(lv_obj_t* dialog, const char* name, const std::string& text) {
    lv_obj_t* w = lv_obj_find_by_name(dialog, name);
    if (w)
        lv_textarea_set_text(w, text.c_str());
}

std::string get_input_text(lv_obj_t* dialog, const char* name) {
    lv_obj_t* w = lv_obj_find_by_name(dialog, name);
    if (!w)
        return {};
    const char* t = lv_textarea_get_text(w);
    return t ? t : "";
}

// Numeric field -> its display string; blank when <= 0 so an unset/zero value
// shows as an empty (omittable) field rather than a literal "0".
std::string int_to_field(int v) {
    return v > 0 ? std::to_string(v) : std::string{};
}

// A Celsius temperature as its field shows it, in the display unit.
std::string temp_to_field(int celsius) {
    return celsius > 0 ? std::to_string(helix::units::to_display_temp_whole(celsius))
                       : std::string{};
}

// A temperature field's text as the Celsius value the form stores; blank stays blank.
std::string field_to_temp(const std::string& text) {
    const std::string_view trimmed = helix::text_io::trim(text);
    if (trimmed.empty())
        return {};
    return std::to_string(
        helix::units::display_temp_to_celsius(std::atoi(std::string(trimmed).c_str())));
}

// The chamber field: a product's own 0 is "no chamber heat" and shows as 0 so the
// next save keeps it; a material's default of 0 stays blank (the material decides).
std::string chamber_to_field(const helix::printer::EffectiveFilament& ef) {
    if (ef.chamber_set || ef.chamber_temp_c > 0)
        return std::to_string(helix::units::to_display_temp_whole(ef.chamber_temp_c));
    return {};
}

// The chamber field's text as Celsius; a value below 0 C (0 typed in F) means off.
std::string field_to_chamber(const std::string& text) {
    const std::string celsius = field_to_temp(text);
    if (celsius.empty())
        return celsius;
    return std::to_string(std::max(0, std::atoi(celsius.c_str())));
}

std::string density_to_field(float v) {
    if (v <= 0.0f)
        return {};
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.2f", v);
    return buf;
}

} // namespace

// Static members
bool FilamentProductEditModal::callbacks_registered_ = false;

FilamentProductEditModal::FilamentProductEditModal() = default;

FilamentProductEditModal::~FilamentProductEditModal() = default;

void FilamentProductEditModal::set_on_saved(SavedCallback cb) {
    on_saved_ = std::move(cb);
}

// Show entry points

bool FilamentProductEditModal::show_for_add(lv_obj_t* parent) {
    register_callbacks();
    init_subjects();
    mode_ = Mode::Add;
    edit_id_.clear();
    is_builtin_ = false;
    has_overlay_ = false;
    return Modal::show(parent, names_.attrs());
}

bool FilamentProductEditModal::show_for_edit(lv_obj_t* parent, const std::string& product_id) {
    register_callbacks();
    init_subjects();
    mode_ = Mode::Edit;
    edit_id_ = product_id;
    is_builtin_ = id_in_builtin(product_id);
    has_overlay_ = id_in_overlay(product_id);
    return Modal::show(parent, names_.attrs());
}

// Modal hooks

void FilamentProductEditModal::on_show() {
    lv_subject_set_string(&title_subject_,
                          mode_ == Mode::Add ? lv_tr("Add Filament") : lv_tr("Edit Filament"));
    populate_fields();
    register_keyboards();
    configure_secondary_button();
}

// Internal

void FilamentProductEditModal::init_subjects() {
    if (!names_.empty())
        return;
    secondary_text_subject_.init_string(secondary_text_buf_, nullptr, sizeof(secondary_text_buf_),
                                        lv_tr("Delete"));
    names_.publish(&secondary_text_subject_, "secondary_text_subject", "secondary_text");
    show_secondary_subject_.init_int(0);
    names_.publish(&show_secondary_subject_, "show_secondary_subject", "show_secondary");
    title_subject_.init_string(title_buf_, nullptr, sizeof(title_buf_), "");
    names_.publish(&title_subject_, "title_subject", "title");
}

void FilamentProductEditModal::populate_type_dropdown(const std::string& selected_type) {
    lv_obj_t* dd = find_widget("type_dropdown");
    if (!dd)
        return;
    auto names = filament::get_all_material_names(); // std::vector<const char*>
    std::string options;
    uint32_t sel = 0;
    for (size_t i = 0; i < names.size(); ++i) {
        if (i > 0)
            options += '\n';
        options += names[i];
        if (!selected_type.empty() && selected_type == names[i])
            sel = static_cast<uint32_t>(i);
    }
    lv_dropdown_set_options(dd, options.c_str());
    lv_dropdown_set_selected(dd, sel);
}

void FilamentProductEditModal::populate_fields() {
    if (!dialog_)
        return;

    if (mode_ == Mode::Add) {
        set_input_text(dialog_, "field_id", "");
        set_input_text(dialog_, "field_brand", "");
        set_input_text(dialog_, "field_name", "");
        set_input_text(dialog_, "field_nozzle_min", "");
        set_input_text(dialog_, "field_nozzle_max", "");
        set_input_text(dialog_, "field_nozzle", "");
        set_input_text(dialog_, "field_bed", "");
        set_input_text(dialog_, "field_chamber", "");
        set_input_text(dialog_, "field_density", "");
        populate_type_dropdown(""); // defaults to first material
        return;
    }

    // Edit: pre-fill from the resolved (inheritance-applied) catalog entry so
    // unchanged fields display sensible values.
    FilamentCatalog full = FilamentCatalog::load_full();
    const EffectiveFilament* ef = full.resolve_id(edit_id_);
    if (!ef) {
        spdlog::warn("[FilamentProductEditModal] edit id '{}' did not resolve", edit_id_);
        set_input_text(dialog_, "field_id", edit_id_);
        populate_type_dropdown("");
        return;
    }

    set_input_text(dialog_, "field_id", ef->id);
    set_input_text(dialog_, "field_brand", ef->brand);
    set_input_text(dialog_, "field_name", ef->name);
    set_input_text(dialog_, "field_nozzle_min", temp_to_field(ef->nozzle_min));
    set_input_text(dialog_, "field_nozzle_max", temp_to_field(ef->nozzle_max));
    set_input_text(dialog_, "field_nozzle", temp_to_field(ef->nozzle_recommended));
    set_input_text(dialog_, "field_bed", temp_to_field(ef->bed_temp));
    set_input_text(dialog_, "field_chamber", chamber_to_field(*ef));
    set_input_text(dialog_, "field_density", density_to_field(ef->density_g_cm3));
    populate_type_dropdown(ef->type);
}

void FilamentProductEditModal::register_keyboards() {
    if (!dialog_)
        return;
    static constexpr const char* fields[] = {
        "field_id",         "field_brand", "field_name",    "field_nozzle_min", "field_nozzle",
        "field_nozzle_max", "field_bed",   "field_chamber", "field_density",
    };
    for (const char* name : fields) {
        lv_obj_t* w = lv_obj_find_by_name(dialog_, name);
        if (w)
            modal_register_keyboard(dialog_, w);
    }
}

FilamentFormValues FilamentProductEditModal::read_form() const {
    FilamentFormValues v;
    if (!dialog_)
        return v;
    v.id = get_input_text(dialog_, "field_id");
    v.brand = get_input_text(dialog_, "field_brand");
    v.name = get_input_text(dialog_, "field_name");

    if (lv_obj_t* dd = helix::ui::find_required(dialog_, "type_dropdown", get_name())) {
        char buf[64] = {};
        lv_dropdown_get_selected_str(dd, buf, sizeof(buf));
        v.type = buf;
    }

    v.nozzle_min = field_to_temp(get_input_text(dialog_, "field_nozzle_min"));
    v.nozzle_max = field_to_temp(get_input_text(dialog_, "field_nozzle_max"));
    v.nozzle = field_to_temp(get_input_text(dialog_, "field_nozzle"));
    v.bed = field_to_temp(get_input_text(dialog_, "field_bed"));
    v.chamber = field_to_chamber(get_input_text(dialog_, "field_chamber"));
    v.density = get_input_text(dialog_, "field_density");
    return v;
}

void FilamentProductEditModal::configure_secondary_button() {
    // Add mode has no destructive action; edit of a pristine built-in (no
    // override yet) likewise has nothing to remove. The button shows otherwise.
    const bool show_secondary = (mode_ == Mode::Edit) && (has_overlay_ || !is_builtin_);
    lv_subject_set_int(&show_secondary_subject_, show_secondary ? 1 : 0);
    // Built-in with an override -> restore; purely user entry -> delete.
    lv_subject_set_string(&secondary_text_subject_,
                          is_builtin_ ? lv_tr("Restore Defaults") : lv_tr("Delete"));
}

// Actions

void FilamentProductEditModal::handle_save() {
    FilamentFormValues v = read_form();

    std::string error;
    if (!validate_product_form(v, error)) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr(error.c_str()), 3000);
        return; // keep modal open
    }

    const nlohmann::json sparse = build_product_json(v);
    const std::string id = helix::json_util::safe_string(sparse, "id", "");

    auto products = FilamentCatalog::load_user_products();

    // Preserve any previously authored fields (codes, etc.) for this id by
    // merge-patching the sparse form values over the existing overlay entry.
    nlohmann::json to_write = sparse;
    for (const auto& p : products) {
        if (p.is_object() && helix::json_util::safe_string(p, "id", "") == id) {
            to_write = p;                 // start from the existing authored entry
            to_write.merge_patch(sparse); // overlay the form's fields
            break;
        }
    }
    FilamentCatalog::upsert_product(products, to_write); // replace-by-id or append

    if (!FilamentCatalog::save_user_products(products)) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Could not save filament"), 3000);
        return;
    }

    ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Filament saved"), 2000);
    spdlog::info("[FilamentProductEditModal] saved product '{}'", id);
    if (on_saved_)
        on_saved_(id);
    hide();
}

void FilamentProductEditModal::handle_secondary() {
    if (mode_ != Mode::Edit || edit_id_.empty()) {
        hide();
        return;
    }

    auto products = FilamentCatalog::load_user_products();
    FilamentCatalog::remove_product(products, edit_id_);
    if (!FilamentCatalog::save_user_products(products)) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Could not update filaments"),
                                      3000);
        return;
    }

    ToastManager::instance().show(
        ToastSeverity::SUCCESS,
        is_builtin_ ? lv_tr("Defaults restored") : lv_tr("Filament deleted"), 2000);
    spdlog::info("[FilamentProductEditModal] removed overlay entry '{}'", edit_id_);
    if (on_saved_)
        on_saved_(std::string{}); // removed: nothing to focus
    hide();
}

void FilamentProductEditModal::handle_close() {
    hide();
}

// Callback registration + dispatch

void FilamentProductEditModal::register_callbacks() {
    if (callbacks_registered_)
        return;
    lv_xml_register_event_cb(nullptr, "filament_product_save_cb", on_save_cb);
    lv_xml_register_event_cb(nullptr, "filament_product_secondary_cb", on_secondary_cb);
    lv_xml_register_event_cb(nullptr, "filament_product_close_cb", on_close_cb);
    callbacks_registered_ = true;
}

void FilamentProductEditModal::on_save_cb(lv_event_t* e) {
    if (auto* self = Modal::from_event<FilamentProductEditModal>(e))
        self->handle_save();
}

void FilamentProductEditModal::on_secondary_cb(lv_event_t* e) {
    if (auto* self = Modal::from_event<FilamentProductEditModal>(e))
        self->handle_secondary();
}

void FilamentProductEditModal::on_close_cb(lv_event_t* e) {
    if (auto* self = Modal::from_event<FilamentProductEditModal>(e))
        self->handle_close();
}

} // namespace helix::ui
