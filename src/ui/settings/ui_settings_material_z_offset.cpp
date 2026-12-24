// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_material_z_offset.h"

#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_modal.h"
#include "ui_panel_common.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/text_io.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "material_z_offset.h"
#include "material_z_offset_state.h"
#if !defined(HELIX_PLATFORM_ESP32)
#include "ui_settings_zoffset_start_macro.h"

#include "macro_edit_ui.h"
#include "material_z_offset_start_macro.h"
#endif
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>

namespace helix::settings {

namespace {

/// The material the state writes: "" is DEFAULT.
std::string stored_material(const std::string& row_material) {
    return row_material == "DEFAULT" ? std::string() : row_material;
}

} // namespace

/// A material as a widget or subject name part: letters and digits lower-cased, every
/// other character an underscore escape (`_` itself `__`), so two materials never share one.
std::string zoffset_name_part(const std::string& material) {
    std::string out;
    for (char c : material) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u)) {
            out += static_cast<char>(std::tolower(u));
        } else if (c == '_') {
            out += "__";
        } else {
            out += fmt::format("_{:02x}", u);
        }
    }
    return out;
}

std::optional<int> zoffset_stored_microns(const std::string& row_material) {
    const auto& table = material_zoffset::MaterialZOffsetState::instance().table();
    const auto key = material_zoffset::material_key(get_printer_state().get_discovery(),
                                                    stored_material(row_material));
    const auto it = key ? table.offsets.find(*key) : table.offsets.end();
    if (it != table.offsets.end()) {
        return it->second;
    }
    // Written to the config file, not read back until Klipper restarts.
    const auto& unread = material_zoffset::MaterialZOffsetState::instance().restart_pending();
    const auto pending = key ? unread.find(*key) : unread.end();
    return pending == unread.end() ? std::nullopt : std::optional<int>(pending->second);
}

std::vector<std::string> zoffset_row_materials() {
    const auto& state = material_zoffset::MaterialZOffsetState::instance();
    const auto& hw = get_printer_state().get_discovery();
    std::set<std::string> listed;
    std::vector<std::string> rows;
    for (const char* m : MaterialZOffsetOverlay::kMaterials) {
        rows.emplace_back(m);
        if (const auto key = material_zoffset::material_key(hw, stored_material(m))) {
            listed.insert(*key);
        }
    }
    std::set<std::string> custom;
    for (const auto& entry : state.table().offsets) {
        custom.insert(entry.first);
    }
    for (const auto& entry : state.restart_pending()) {
        custom.insert(entry.first);
    }
    for (const std::string& key : custom) {
        if (!listed.count(key)) {
            rows.push_back(material_zoffset::display_name(key));
        }
    }
    return rows;
}

std::string zoffset_row_note(const std::string& row_material) {
    const std::string material = stored_material(row_material);
    const auto& state = material_zoffset::MaterialZOffsetState::instance();
    const auto key = material_zoffset::material_key(get_printer_state().get_discovery(), material);
    if (key && state.restart_pending().count(*key)) {
        return lv_tr("Applies after the next Klipper restart");
    }
    const int bed = material.empty() ? -1 : material_zoffset::usual_bed_temp(material);
    if (bed > 0) {
        return fmt::format(fmt::runtime(lv_tr("Bed {} °C")), bed);
    }
    return material.empty() ? lv_tr("Used when a material has no entry") : "";
}

int zoffset_microns(double mm) {
    return static_cast<int>(std::lround(mm * 1000.0));
}

bool zoffset_in_range(int microns) {
    return std::abs(microns) <= zoffset_microns(kMaterialZOffsetMaxMm);
}

std::string zoffset_value_text(std::optional<int> microns) {
    if (!microns) {
        return lv_tr("Not set");
    }
    const std::string value = fmt::format("{:+.3f} mm", *microns / 1000.0);
    // Applied as stored, but the keypad would not take it now: said, so it is entered again.
    return zoffset_in_range(*microns)
               ? value
               : fmt::format(fmt::runtime(lv_tr("{} (out of range)")), value);
}

void save_zoffset_mm(const std::string& row_material, double mm,
                     std::function<void(bool ok, const std::string& message)> done) {
    const int microns = zoffset_microns(mm);
    material_zoffset::MaterialZOffsetState::instance().save_offset(
        stored_material(row_material), microns,
        [done = std::move(done)](bool ok, const std::string& message) {
            if (done) {
                done(ok, message);
            }
        });
}

void MaterialZOffsetOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_STRING(macro_line_subject_, macro_line_buf_, kZOffsetMacroLine,
                              "material_zoffset_macro_line", subjects_);
    UI_MANAGED_SUBJECT_STRING(slicer_line_subject_, slicer_line_buf_, kZOffsetSlicerLine,
                              "material_zoffset_slicer_line", subjects_);
    UI_MANAGED_SUBJECT_INT(step_print_start_subject_, 1, "material_zoffset_step_print_start",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(step_slicer_subject_, 1, "material_zoffset_step_slicer", subjects_);
    UI_MANAGED_SUBJECT_INT(step_managed_subject_, 0, "material_zoffset_step_managed", subjects_);
    UI_MANAGED_SUBJECT_INT(start_case_subject_, 0, "material_zoffset_start_case", subjects_);
    UI_MANAGED_SUBJECT_STRING(start_reason_subject_, start_reason_buf_, "",
                              "material_zoffset_start_reason", subjects_);
    UI_MANAGED_SUBJECT_STRING(managed_line_subject_, managed_line_buf_, kZOffsetManagedLine,
                              "material_zoffset_managed_line", subjects_);
}

void MaterialZOffsetOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_material_zoffset_field_clicked",
         [](lv_event_t* e) {
             const auto* material = static_cast<const char*>(lv_event_get_user_data(e));
             get_material_z_offset_overlay().edit_offset(material ? material : "");
         }},
        {"on_material_zoffset_add_clicked",
         [](lv_event_t*) { get_material_z_offset_overlay().show_add_material(); }},
        {"on_material_zoffset_add_confirm",
         [](lv_event_t*) { get_material_z_offset_overlay().confirm_add_material(); }},
        {"on_material_zoffset_add_cancel",
         [](lv_event_t*) { get_material_z_offset_overlay().cancel_add_material(); }},
        {"on_material_zoffset_enabled_changed",
         [](lv_event_t* e) {
             material_zoffset::MaterialZOffsetState::instance().set_enabled(
                 get_moonraker_api(), helix::ui::event_checked(e));
         }},
        {"on_material_pa_enabled_changed",
         [](lv_event_t* e) {
             material_zoffset::MaterialZOffsetState::instance().set_pa_enabled(
                 get_moonraker_api(), helix::ui::event_checked(e));
         }},
        {"on_material_zoffset_add_line",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             get_zoffset_start_macro_overlay().show(lv_screen_active());
#endif
         }},
        {"on_material_zoffset_slicer_done",
         [](lv_event_t*) {
             // The state's rev bump refreshes the steps of an open overlay.
             material_zoffset::MaterialZOffsetState::instance().mark_slicer_step_done();
         }},
    });
}

lv_obj_t* MaterialZOffsetOverlay::create(lv_obj_t* parent) {
    overlay_root_ = helix::ui::create_xml_hidden(parent, "material_z_offset_overlay");
    if (!overlay_root_) {
        spdlog::error("[{}] Failed to create overlay from XML", get_name());
        return nullptr;
    }
    return overlay_root_;
}

void MaterialZOffsetOverlay::before_show() {
    auto& state = material_zoffset::MaterialZOffsetState::instance();
    state.reconcile(get_moonraker_api());
    // The table fills from status while the overlay is open.
    rev_observer_ = helix::ui::observe<int>(
        state.rev_subject(), this,
        [](MaterialZOffsetOverlay* self, int) { self->refresh_values(); }, state.rev_lifetime());
    refresh_values();
}

void MaterialZOffsetOverlay::check_print_start() {
    // What a previous printer's start macro was does not carry over.
    start_case_ = 0;
    lv_subject_set_int(&start_case_subject_, 0);
    auto* api = get_moonraker_api();
    const std::string helper =
        material_zoffset::helper_call_macro(get_printer_state().get_discovery());
    if (!api || helper.empty()) {
        return;
    }
    analyzer_.analyze(
        api,
        lifetime_.bg_cb("MaterialZOffsetOverlay::print_start_analyzed",
                        [this, helper](const helix::PrintStartAnalysis& analysis) {
                            print_start_calls_ = analysis.found && analysis.calls_macro(helper);
                            spdlog::debug("[{}] {} {} {}", get_name(),
                                          analysis.found ? analysis.macro_name : "PRINT_START",
                                          *print_start_calls_ ? "calls" : "does not call", helper);
                            refresh_setup_steps();
                            if (!*print_start_calls_) {
                                check_start_macro();
                            }
                        }),
        lifetime_.bg_cb("MaterialZOffsetOverlay::print_start_unread",
                        [this](const MoonrakerError& err) {
                            spdlog::warn("[{}] Could not read the print start macro: {}",
                                         get_name(), err.message);
                        }));
}

void MaterialZOffsetOverlay::refresh_setup_steps() {
    const auto& hw = get_printer_state().get_discovery();
    const auto steps = material_zoffset::setup_steps(
        material_zoffset::supported(hw), material_zoffset::helper_call_macro(hw),
        print_start_calls_, material_zoffset::MaterialZOffsetState::instance().slicer_step_done(),
        start_managed());
    lv_subject_set_int(&step_print_start_subject_, steps.print_start ? 1 : 0);
    lv_subject_set_int(&step_slicer_subject_, steps.slicer ? 1 : 0);
    lv_subject_set_int(&step_managed_subject_, steps.managed ? 1 : 0);
}

void MaterialZOffsetOverlay::on_activate() {
    OverlayBase::on_activate();
    // Back from the panel that adds the line, or from another screen.
    check_print_start();
}

void MaterialZOffsetOverlay::check_start_macro() {
#if !defined(HELIX_PLATFORM_ESP32)
    helix::ui::read_printer_config(
        get_printer_state(), config_lifetime_, "ZOffsetPage",
        [this](std::optional<macro_edit::PrinterConfig> config) {
            namespace sm = material_zoffset::start_macro;
            start_case_ = 0;
            std::string reason;
            if (config) {
                const auto plan = sm::plan(
                    *config,
                    material_zoffset::helper_call_macro(get_printer_state().get_discovery()),
                    kZOffsetMacroLine);
                start_case_ = plan.kind == sm::Kind::Add       ? 1
                              : plan.kind == sm::Kind::Managed ? 2
                                                               : 0;
                if (plan.kind == sm::Kind::ByHand) {
                    reason = zoffset_start_macro_reason(plan.why);
                }
                // The config files are the truth: a call in them applies from the next restart.
                if (plan.kind == sm::Kind::Calls) {
                    print_start_calls_ = true;
                }
                spdlog::debug("[{}] start macro {} case {}", get_name(), plan.macro, start_case_);
            }
            lv_subject_set_int(&start_case_subject_, start_case_);
            lv_subject_set_string(&start_reason_subject_, reason.c_str());
            refresh_setup_steps();
        });
#endif
}

void MaterialZOffsetOverlay::on_ui_destroyed() {
    rev_observer_.reset();
}

MaterialZOffsetOverlay::RowSubjects&
MaterialZOffsetOverlay::row_subjects(const std::string& material) {
    for (auto& row : row_subjects_) {
        if (row.material == material) {
            return row;
        }
    }
    RowSubjects& row = row_subjects_.emplace_back();
    row.material = material;
    row.value_name = "material_zoffset_value_" + zoffset_name_part(material);
    row.note_name = "material_zoffset_temp_" + zoffset_name_part(material);
    row.mesh_name = "material_zoffset_mesh_" + zoffset_name_part(material);
    UI_MANAGED_SUBJECT_STRING(row.value, row.value_buf, "", row.value_name.c_str(), subjects_);
    UI_MANAGED_SUBJECT_STRING(row.note, row.note_buf, "", row.note_name.c_str(), subjects_);
    UI_MANAGED_SUBJECT_INT(row.mesh, 0, row.mesh_name.c_str(), subjects_);
    return row;
}

void MaterialZOffsetOverlay::rebuild_rows() {
    lv_obj_t* list = overlay_root_ ? lv_obj_find_by_name(overlay_root_, "zoffset_rows") : nullptr;
    if (!list) {
        return;
    }
    const std::vector<std::string> materials = zoffset_row_materials();
    if (materials == shown_materials_ && lv_obj_get_child_count(list) == materials.size()) {
        return;
    }
    helix::ui::safe_clean_children(list);
    for (const std::string& material : materials) {
        RowSubjects& row = row_subjects(material);
        const std::string label =
            material == "DEFAULT" ? std::string(lv_tr("Any other material")) : material;
        const char* attrs[] = {"label",
                               label.c_str(),
                               "bind_description",
                               row.note_name.c_str(),
                               "marker_icon",
                               "grid_large",
                               "marker_subject",
                               row.mesh_name.c_str(),
                               "value_subject",
                               row.value_name.c_str(),
                               "callback",
                               "on_material_zoffset_field_clicked",
                               "user_data",
                               material.c_str(),
                               nullptr};
        lv_obj_t* created = static_cast<lv_obj_t*>(lv_xml_create(list, "setting_value_row", attrs));
        if (created) {
            lv_obj_set_name(created, ("row_zoffset_" + zoffset_name_part(material)).c_str());
        }
    }
    shown_materials_ = materials;
}

void MaterialZOffsetOverlay::refresh_values() {
    refresh_setup_steps();
    rebuild_rows();
    const auto& state = material_zoffset::MaterialZOffsetState::instance();
    const auto& hw = get_printer_state().get_discovery();
    const auto& table = state.table();
    for (const std::string& material_name : shown_materials_) {
        RowSubjects& row = row_subjects(material_name);
        const auto key = material_zoffset::material_key(hw, stored_material(material_name));
        std::snprintf(row.value_buf, sizeof(row.value_buf), "%s",
                      zoffset_value_text(zoffset_stored_microns(material_name)).c_str());
        lv_subject_set_string(&row.value, row.value_buf);

        std::snprintf(row.note_buf, sizeof(row.note_buf), "%s",
                      zoffset_row_note(material_name).c_str());
        lv_subject_set_string(&row.note, row.note_buf);

        lv_subject_set_int(&row.mesh, key && table.meshes.count(*key) ? 1 : 0);
    }
}

void MaterialZOffsetOverlay::show_add_material() {
    add_modal_ = helix::ui::ComponentModal::show_owned("material_zoffset_add_modal");
    if (!add_modal_) {
        spdlog::error("[{}] Failed to show material_zoffset_add_modal", get_name());
    }
}

void MaterialZOffsetOverlay::cancel_add_material() {
    if (add_modal_) {
        helix::ui::modal_hide(add_modal_);
        add_modal_ = nullptr;
    }
}

void MaterialZOffsetOverlay::confirm_add_material() {
    lv_obj_t* input =
        add_modal_ ? lv_obj_find_by_name(add_modal_, "material_zoffset_add_input") : nullptr;
    const char* text = input ? lv_textarea_get_text(input) : nullptr;
    const std::string name = material_zoffset::display_name(helix::text_io::trim(text ? text : ""));
    const auto key = material_zoffset::material_key(get_printer_state().get_discovery(), name);
    cancel_add_material();
    if (name.empty() || name == "DEFAULT" || !key) {
        ToastManager::instance().show(
            ToastSeverity::ERROR,
            name.empty()
                ? lv_tr("Enter a material name")
                : fmt::format(fmt::runtime(lv_tr("{} cannot be stored on this printer.")), name)
                      .c_str(),
            4000);
        return;
    }
    // A name that matches a listed row edits that row.
    for (const std::string& row : zoffset_row_materials()) {
        if (material_zoffset::material_key(get_printer_state().get_discovery(), row) == key) {
            edit_offset(row);
            return;
        }
    }
    edit_offset(name);
}

void MaterialZOffsetOverlay::edit_offset(const std::string& row_material) {
    const std::string material = stored_material(row_material);
    const auto& state = material_zoffset::MaterialZOffsetState::instance();
    const auto stored = material_zoffset::applied_offset(get_printer_state().get_discovery(),
                                                         state.table(), material);
    ui_keypad_config_t config{};
    config.initial_value = static_cast<float>(stored.value_or(0)) / 1000.0f;
    config.min_value = static_cast<float>(-kMaterialZOffsetMaxMm);
    config.max_value = static_cast<float>(kMaterialZOffsetMaxMm);
    config.allow_decimal = true;
    config.allow_negative = true;
    config.max_fraction_digits = kZOffsetDecimals;
    // The keypad keeps the title pointer while it is open.
    editing_title_ = material.empty() ? std::string(lv_tr("Any other material")) : row_material;
    config.title_label = editing_title_.c_str();
    config.unit_label = "mm";
    config.on_confirm = [row_material](float v) {
        save_zoffset_mm(
            row_material, static_cast<double>(v), [](bool ok, const std::string& message) {
                ToastManager::instance().show(ok ? ToastSeverity::SUCCESS : ToastSeverity::ERROR,
                                              message.c_str(), ok ? 2500 : 5000);
            });
    };
    ui_keypad_show(&config);
}

} // namespace helix::settings
