// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "preset_materials.h"

#include "core/observer_factory.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/temperature_units.h"
#include "core/text_io.h"
#include "filament_database.h"
#include "filament_variants.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "material_settings_manager.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "subject_debug_registry.h"
#include "subject_managed_panel.h"

#include <spdlog/spdlog.h>

#include <array>
#include <cstdio>
#include <memory>

namespace helix::presets {

namespace {

/// Longest label we render: "<brand> <material>" on a preset button.
constexpr size_t kLabelBufSize = 48;
/// "260°C / 100°C" plus slack.
constexpr size_t kTempBufSize = 32;

struct SubjectState {
    std::array<helix::Subject, kPresetCount> name_subjects{};
    std::array<helix::Subject, kPresetCount> temp_subjects{};
    std::array<std::array<char, kLabelBufSize>, kPresetCount> name_bufs{};
    std::array<std::array<char, kTempBufSize>, kPresetCount> temp_bufs{};
    std::array<helix::Subject, kPresetCount> nozzle_subjects{};
    std::array<std::array<char, kTempBufSize>, kPresetCount> nozzle_bufs{};
    std::array<helix::Subject, kPresetCount> has_macro_subjects{};
    std::array<helix::Subject, kPresetCount> mark_beside_subjects{};
    helix::Subject count_subject{};
    SubjectManager subjects;
    /// Re-renders the labels when "Material presets heat the bed and chamber" flips.
    ObserverGuard heat_bed_observer;
    /// The settings subjects the observer is bound to; expired once they are torn down.
    std::weak_ptr<bool> heat_bed_lifetime;
    bool ready = false;
};

SubjectState& state() {
    static SubjectState s;
    return s;
}

bool slot_valid(int slot) {
    return slot >= 0 && slot < kPresetCount;
}

void deinit_subjects() {
    auto& s = state();
    if (!s.ready) {
        return;
    }
    s.heat_bed_observer.reset();
    s.subjects.deinit_all();
    s.ready = false;
    spdlog::debug("[PresetMaterials] Subjects deinitialized");
}

} // namespace

std::string name(int slot) {
    if (!slot_valid(slot)) {
        return {};
    }
    return MaterialSettingsManager::instance().get_preset_materials()[static_cast<size_t>(slot)];
}

std::array<std::string, kPresetCount> all() {
    return MaterialSettingsManager::instance().get_preset_materials();
}

int slot_for_material(const std::string& material) {
    if (material.empty()) {
        return -1;
    }
    const auto materials = all();
    for (int i = 0; i < kPresetCount; ++i) {
        if (helix::text_io::equals_ignore_case(materials[static_cast<size_t>(i)], material)) {
            return i;
        }
    }
    // materials_compatible() calls a name it cannot read compatible with everything.
    const auto read = [](const std::string& name) {
        const auto own = filament::find_material(name);
        return own ? own : filament::find_material(filament::extract_base_material(name));
    };
    const auto info = read(material);
    for (int i = 0; i < kPresetCount && info; ++i) {
        const std::string& preset = materials[static_cast<size_t>(i)];
        const auto temps = slot_temps(i);
        // A group spans grades that print far apart: PET-CF starts above PETG's range.
        if (temps && temps->nozzle >= info->nozzle_min && temps->nozzle <= info->nozzle_max &&
            read(preset) && filament::materials_compatible(preset, material)) {
            return i;
        }
    }
    return -1;
}

namespace {

/// The materials a preset button stands for, its own first: ABS and ASA share
/// a nozzle range and compat group, so the generic ABS button stands for both.
/// name() stays "ABS": it keys temps and compat.
std::vector<std::string> button_materials(const std::string& material) {
    if (helix::text_io::to_lower(material) == "abs") {
        return {material, "ASA"};
    }
    return {material};
}

} // namespace

std::string display_label(int slot) {
    if (!slot_valid(slot)) {
        return {};
    }
    const std::string material = name(slot);
    auto branded = MaterialSettingsManager::instance().get_preset_filament(slot);
    if (branded && branded->is_branded() && !branded->brand.empty()) {
        // e.g. "Bambu PLA". set_preset_filament() writes both halves and
        // set_preset_material() drops the brand, so they never disagree.
        return branded->brand + " " + material;
    }
    const std::vector<std::string> stands_for = button_materials(material);
    return stands_for.size() > 1 ? stands_for[0] + "/" + stands_for[1] : material;
}

std::optional<SlotTemps> slot_temps(int slot) {
    if (!slot_valid(slot)) {
        return std::nullopt;
    }
    // The chamber follows the slot's material unless the branded product
    // names its own (0 there is a deliberate "no chamber heat").
    auto mat = filament::find_material(name(slot));
    auto branded = MaterialSettingsManager::instance().get_preset_filament(slot);
    const int chamber = (branded && branded->is_branded() && branded->chamber >= 0)
                            ? branded->chamber
                            : (mat ? mat->chamber_temp_c : 0);
    if (branded && branded->is_branded()) {
        // The branded product's temps (whole °C, the same unit as MaterialInfo).
        // A product saved without one reads 0 there, and the material's stands in.
        const auto or_material = [](int product, int material) {
            return product > 0 ? product : material;
        };
        return SlotTemps{or_material(branded->nozzle, mat ? mat->nozzle_recommended() : 0),
                         or_material(branded->bed, mat ? mat->bed_temp : 0), chamber};
    }
    if (!mat) {
        return std::nullopt;
    }
    return SlotTemps{mat->nozzle_recommended(), mat->bed_temp, chamber};
}

HeaterTargets heater_targets(int bed, int chamber) {
    if (!SettingsManager::instance().get_material_presets_heat_bed_and_chamber()) {
        return {};
    }
    return {bed, chamber > 0 ? std::optional<int>{chamber} : std::nullopt};
}

int chamber_request(int material_chamber_c, const PrinterTemperatureState& temps) {
    if (temps.chamber_heater_name().empty() || material_chamber_c <= 0) {
        return 0;
    }
    return material_chamber_c;
}

std::string temp_label(int slot) {
    if (!slot_valid(slot)) {
        return {};
    }
    const auto temps = slot_temps(slot);
    if (!temps) {
        return "---";
    }
    // The bed half is what heater_targets() would send: a preset that leaves
    // the bed alone does not advertise one.
    const auto bed = heater_targets(temps->bed).bed;
    if (!bed) {
        return nozzle_temp_label(slot);
    }
    char buf[kTempBufSize];
    std::snprintf(buf, sizeof(buf), "%s / %s", units::format_display_temp(temps->nozzle).c_str(),
                  units::format_display_temp(*bed).c_str());
    return buf;
}

std::string nozzle_temp_label(int slot) {
    if (!slot_valid(slot)) {
        return {};
    }
    const auto temps = slot_temps(slot);
    return temps ? units::format_display_temp(temps->nozzle) : "---";
}

std::string macro_material(int slot) {
    if (!slot_valid(slot)) {
        return {};
    }
    const std::vector<std::string> stands_for = button_materials(name(slot));
    const auto& settings = MaterialSettingsManager::instance();
    for (const std::string& material : stands_for) {
        const auto* override = settings.find_override_for_material(material);
        if (override && override->names_a_macro()) {
            return material;
        }
    }
    return stands_for.front();
}

bool has_macro(int slot) {
    if (!slot_valid(slot)) {
        return false;
    }
    // The same lookup a tap on the preset makes for its macro.
    const auto* override =
        MaterialSettingsManager::instance().find_override_for_material(macro_material(slot));
    return override && override->names_a_macro();
}

lv_subject_t* has_macro_subject(int slot) {
    return slot_valid(slot) && state().ready
               ? &state().has_macro_subjects[static_cast<size_t>(slot)]
               : nullptr;
}

lv_subject_t* name_subject(int slot) {
    return slot_valid(slot) && state().ready ? &state().name_subjects[static_cast<size_t>(slot)]
                                             : nullptr;
}

lv_subject_t* temps_subject(int slot) {
    return slot_valid(slot) && state().ready ? &state().temp_subjects[static_cast<size_t>(slot)]
                                             : nullptr;
}

lv_subject_t* nozzle_temp_subject(int slot) {
    return slot_valid(slot) && state().ready ? &state().nozzle_subjects[static_cast<size_t>(slot)]
                                             : nullptr;
}

SubjectLifetime get_subjects_lifetime() {
    return state().subjects.get_subjects_lifetime();
}

lv_subject_t* mark_beside_name_subject(int slot) {
    return slot_valid(slot) && state().ready
               ? &state().mark_beside_subjects[static_cast<size_t>(slot)]
               : nullptr;
}

namespace {

// The setting decides whether temp_label() shows the bed. Immediate: the
// handler only rewrites the label subjects, no observer or widget lifecycle.
void bind_heat_bed_observer(SubjectState& s) {
    auto& settings = SettingsManager::instance();
    settings.init_subjects(); // idempotent; the observer needs the setting's subject
    const SubjectLifetime lifetime = settings.get_subjects_lifetime();
    s.heat_bed_lifetime = lifetime;
    s.heat_bed_observer = ui::observe<int>(
        settings.subject_material_presets_heat_bed_and_chamber(), &s,
        [](SubjectState*, int) { refresh_subjects(); }, lifetime, ui::Dispatch::Immediate);
}

} // namespace

void init_subjects() {
    auto& s = state();
    if (s.ready) {
        // Settings torn down and brought back leave the observer on the old
        // subject: bind it to the live one so the labels keep following it.
        // The token's value, not its refcount, says the subjects are live.
        const SubjectLifetime watched = s.heat_bed_lifetime.lock();
        if (!watched || !*watched) {
            bind_heat_bed_observer(s);
            refresh_subjects();
        }
        return;
    }

    // Slot-indexed names on purpose. A material-named subject
    // ("filament_preset_pla_name") would imply slot 0 is always PLA, which is
    // exactly the assumption this module exists to remove.
    static constexpr const char* kNameSubjects[kPresetCount] = {
        "preset_material_0_name", "preset_material_1_name", "preset_material_2_name",
        "preset_material_3_name"};
    static constexpr const char* kTempSubjects[kPresetCount] = {
        "preset_material_0_temps", "preset_material_1_temps", "preset_material_2_temps",
        "preset_material_3_temps"};
    static constexpr const char* kNozzleSubjects[kPresetCount] = {
        "preset_material_0_nozzle_temp", "preset_material_1_nozzle_temp",
        "preset_material_2_nozzle_temp", "preset_material_3_nozzle_temp"};
    static constexpr const char* kHasMacroSubjects[kPresetCount] = {
        "preset_material_0_has_macro", "preset_material_1_has_macro", "preset_material_2_has_macro",
        "preset_material_3_has_macro"};
    static constexpr const char* kMarkBesideSubjects[kPresetCount] = {
        "preset_material_0_mark_beside_name", "preset_material_1_mark_beside_name",
        "preset_material_2_mark_beside_name", "preset_material_3_mark_beside_name"};

    for (int i = 0; i < kPresetCount; ++i) {
        s.name_bufs[i][0] = '\0';
        s.temp_bufs[i][0] = '\0';

        s.name_subjects[i].init_string(s.name_bufs[i].data(), nullptr, s.name_bufs[i].size(),
                                       s.name_bufs[i].data());
        s.subjects.publish(kNameSubjects[i], &s.name_subjects[i]);
        HELIX_SUBJECT_DEBUG_REGISTER(&s.name_subjects[i], kNameSubjects[i], LV_SUBJECT_TYPE_STRING);

        s.temp_subjects[i].init_string(s.temp_bufs[i].data(), nullptr, s.temp_bufs[i].size(),
                                       s.temp_bufs[i].data());
        s.subjects.publish(kTempSubjects[i], &s.temp_subjects[i]);
        HELIX_SUBJECT_DEBUG_REGISTER(&s.temp_subjects[i], kTempSubjects[i], LV_SUBJECT_TYPE_STRING);

        s.nozzle_bufs[i][0] = '\0';
        s.nozzle_subjects[i].init_string(s.nozzle_bufs[i].data(), nullptr, s.nozzle_bufs[i].size(),
                                         s.nozzle_bufs[i].data());
        s.subjects.publish(kNozzleSubjects[i], &s.nozzle_subjects[i]);
        HELIX_SUBJECT_DEBUG_REGISTER(&s.nozzle_subjects[i], kNozzleSubjects[i],
                                     LV_SUBJECT_TYPE_STRING);

        s.has_macro_subjects[i].init_int(0);
        s.subjects.publish(kHasMacroSubjects[i], &s.has_macro_subjects[i]);
        HELIX_SUBJECT_DEBUG_REGISTER(&s.has_macro_subjects[i], kHasMacroSubjects[i],
                                     LV_SUBJECT_TYPE_INT);

        // Wide enough for the mark beside the name until the panel measures.
        s.mark_beside_subjects[i].init_int(1);
        s.subjects.publish(kMarkBesideSubjects[i], &s.mark_beside_subjects[i]);
        HELIX_SUBJECT_DEBUG_REGISTER(&s.mark_beside_subjects[i], kMarkBesideSubjects[i],
                                     LV_SUBJECT_TYPE_INT);
    }

    s.count_subject.init_int(kPresetCount);
    s.subjects.publish("preset_material_count", &s.count_subject);
    HELIX_SUBJECT_DEBUG_REGISTER(&s.count_subject, "preset_material_count", LV_SUBJECT_TYPE_INT);

    s.ready = true;
    bind_heat_bed_observer(s);

    // Co-locate init + cleanup so the registration can't be forgotten (CLAUDE.md
    // subject shutdown safety rule).
    StaticSubjectRegistry::instance().register_deinit("PresetMaterials", deinit_subjects);

    refresh_subjects();
    spdlog::debug("[PresetMaterials] Subjects initialized ({} slots)", kPresetCount);
}

void refresh_subjects() {
    auto& s = state();
    if (!s.ready) {
        return; // plain-accessor-only contexts (unit tests) never init subjects
    }
    for (int i = 0; i < kPresetCount; ++i) {
        const std::string label = display_label(i);
        const std::string temps = temp_label(i);
        std::snprintf(s.name_bufs[i].data(), s.name_bufs[i].size(), "%s", label.c_str());
        std::snprintf(s.temp_bufs[i].data(), s.temp_bufs[i].size(), "%s", temps.c_str());
        lv_subject_set_string(&s.name_subjects[i], s.name_bufs[i].data());
        lv_subject_set_string(&s.temp_subjects[i], s.temp_bufs[i].data());
        std::snprintf(s.nozzle_bufs[i].data(), s.nozzle_bufs[i].size(), "%s",
                      nozzle_temp_label(i).c_str());
        lv_subject_set_string(&s.nozzle_subjects[i], s.nozzle_bufs[i].data());
        lv_subject_set_int(&s.has_macro_subjects[i], has_macro(i) ? 1 : 0);
    }
}

bool subjects_ready() {
    return state().ready;
}

} // namespace helix::presets
