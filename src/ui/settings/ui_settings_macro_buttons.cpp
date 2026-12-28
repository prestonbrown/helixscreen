// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_macro_buttons.h"

#include "ui_callback_helpers.h"
#include "ui_dropdown_subjects.h"
#include "ui_panel_print_status.h"

#include "app_globals.h"
#include "config.h"
#include "favorite_macro_config.h"
#include "i_moonraker_api.h"
#include "paused_more_rows.h"
#include "printer_discovery.h"
#include "quick_action_slots.h"
#include "standard_macros.h"
#include "widget_subjects.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <memory>
#include <string>

namespace helix::settings {

namespace {

using helix::ui::event_selected;

void set_standard_macro(StandardMacroSlot slot, lv_event_t* e) {
    apply_standard_macro_pick(slot, event_selected(e));
}

} // namespace

void MacroButtonsOverlay::register_callbacks() {
    register_xml_callbacks({
        // Quick button dropdown callbacks
        {"on_quick_button_1_changed",
         [](lv_event_t* e) { apply_quick_button_pick(0, event_selected(e)); }},
        {"on_quick_button_2_changed",
         [](lv_event_t* e) { apply_quick_button_pick(1, event_selected(e)); }},
        {"on_quick_button_3_changed",
         [](lv_event_t* e) { apply_quick_button_pick(2, event_selected(e)); }},
        {"on_quick_button_4_changed",
         [](lv_event_t* e) { apply_quick_button_pick(3, event_selected(e)); }},
        {"on_paused_macro_1_changed",
         [](lv_event_t* e) { apply_paused_macro_pick(0, event_selected(e)); }},
        {"on_paused_macro_2_changed",
         [](lv_event_t* e) { apply_paused_macro_pick(1, event_selected(e)); }},
        // Standard macro slot callbacks
        {"on_load_filament_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::LoadFilament, e); }},
        {"on_unload_filament_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::UnloadFilament, e); }},
        {"on_purge_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::Purge, e); }},
        {"on_pause_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::Pause, e); }},
        {"on_resume_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::Resume, e); }},
        {"on_cancel_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::Cancel, e); }},
        {"on_bed_mesh_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::BedMesh, e); }},
        {"on_bed_level_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::BedLevel, e); }},
        {"on_clean_nozzle_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::CleanNozzle, e); }},
        {"on_heat_soak_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::HeatSoak, e); }},
        {"on_park_toolhead_changed",
         [](lv_event_t* e) { set_standard_macro(StandardMacroSlot::ParkToolhead, e); }},
    });
}

// LIFECYCLE

void MacroButtonsOverlay::init_subjects() {
    init_macro_choice_subjects();
}

void MacroButtonsOverlay::on_activate() {
    OverlayBase::on_activate();
    // The printer may have reconnected with other macros since the last open.
    publish_macro_choices();
}

// HELPER FUNCTIONS

std::string MacroButtonsOverlay::quick_button_index_to_slot_name(int index) {
    if (index == 0) {
        return ""; // Empty - no slot assigned
    }
    // Map index-1 to StandardMacroSlot enum order
    const auto& slots = StandardMacros::instance().all();
    if (index - 1 < static_cast<int>(slots.size())) {
        return slots[index - 1].slot_name;
    }
    if (index - 1 == static_cast<int>(slots.size())) {
        return std::string(helix::kQuickSlotLight);
    }
    return "";
}

std::vector<std::string> sorted_printer_macros() {
    std::vector<std::string> macros;
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        const auto& discovered = api->hardware().macros();
        macros.assign(discovered.begin(), discovered.end());
        std::sort(macros.begin(), macros.end());
    }
    return macros;
}

namespace {

// The automatic entry of a macro picker: what "no override" resolves to. The
// brackets and the colon are part of the translated string, so a language writes
// them its own way.
std::string automatic_entry(const std::string& name) {
    return fmt::format(fmt::runtime(lv_tr("(Auto: {})")), name);
}

/// Entry 0 of a standard slot's picker. It follows StandardMacroInfo's own priority,
/// or the row claims one thing while dispatch runs another.
std::string first_entry(const StandardMacroInfo& info) {
    if (!info.shipped_macro.empty()) {
        // A shipped sequence is multi-line gcode, not a name; printing it raw
        // would fill the dropdown with a script.
        return automatic_entry(lv_tr("printer default"));
    }
    if (!info.detected_macro.empty()) {
        return automatic_entry(info.detected_macro);
    }
    if (!info.fallback_macro.empty()) {
        return automatic_entry(info.fallback_macro);
    }
    return lv_tr("(Empty)");
}

constexpr size_t kSlotCount = static_cast<size_t>(StandardMacroSlot::COUNT);
constexpr size_t kQuickOptionsSize = 512;
struct MacroChoiceSubjects {
    Subject quick_options{};
    std::unique_ptr<char[]> quick_options_buf;
    std::array<Subject, kQuickButtonKeys.size()> quick_selected{};
    Subject paused_options{};
    helix::ui::SizedOptions paused_options_buf;
    std::array<Subject, kPausedMacroKeys.size()> paused_selected{};
    /// The paused pickers' macros as last published; entry i + 1 is paused_macros[i].
    std::vector<std::string> paused_macros;
    std::array<Subject, kSlotCount> slot_options{};
    /// Each slot's list buffer, sized to the printer's macros.
    std::array<helix::ui::SizedOptions, kSlotCount> slot_options_buf;
    std::array<Subject, kSlotCount> slot_selected{};
    /// The subjects' registered names.
    std::vector<std::string> names;
    /// The printer's macros as last published; a slot's entry i + 1 is macros[i].
    std::vector<std::string> macros;
};

WidgetSubjects s_macro_choice_subjects{"MacroChoices", StaticSubjectRegistry::Lifetime::Process};

MacroChoiceSubjects& macro_choices() {
    static MacroChoiceSubjects s;
    // Allocated on first use: most sessions never open a macro picker.
    s_macro_choice_subjects.ensure_init(
        [] {
            s.names.clear();
            s.names.reserve(2 + kQuickButtonKeys.size() + kPausedMacroKeys.size() + 2 * kSlotCount);
            auto name = [](std::string n) -> const char* {
                s.names.push_back(std::move(n));
                return s.names.back().c_str();
            };
            s.quick_options_buf = std::make_unique<char[]>(kQuickOptionsSize);
            UI_MANAGED_SUBJECT_STRING_N(s.quick_options, s.quick_options_buf.get(),
                                        kQuickOptionsSize, "", name("macro_quick_options"),
                                        s_macro_choice_subjects);
            for (size_t i = 0; i < s.quick_selected.size(); ++i) {
                UI_MANAGED_SUBJECT_INT(s.quick_selected[i], 0,
                                       name(fmt::format("macro_quick_{}_selected", i + 1)),
                                       s_macro_choice_subjects);
            }
            UI_MANAGED_SUBJECT_STRING_N(s.paused_options, s.paused_options_buf.initial(),
                                        helix::ui::SizedOptions::kInitialCapacity, "",
                                        name("macro_paused_options"), s_macro_choice_subjects);
            for (size_t i = 0; i < s.paused_selected.size(); ++i) {
                UI_MANAGED_SUBJECT_INT(s.paused_selected[i], 0,
                                       name(fmt::format("macro_paused_{}_selected", i + 1)),
                                       s_macro_choice_subjects);
            }
            for (size_t i = 0; i < kSlotCount; ++i) {
                // Named by slot, so a row binds its slot whatever order StandardMacros keeps.
                const std::string slot_name =
                    StandardMacros::slot_to_name(static_cast<StandardMacroSlot>(i));
                UI_MANAGED_SUBJECT_STRING_N(s.slot_options[i], s.slot_options_buf[i].initial(),
                                            helix::ui::SizedOptions::kInitialCapacity, "",
                                            name("macro_slot_" + slot_name + "_options"),
                                            s_macro_choice_subjects);
                UI_MANAGED_SUBJECT_INT(s.slot_selected[i], 0,
                                       name("macro_slot_" + slot_name + "_selected"),
                                       s_macro_choice_subjects);
            }
        },
        [] {});
    return s;
}

} // namespace

void init_macro_choice_subjects() {
    macro_choices();
}

void publish_macro_choices() {
    MacroChoiceSubjects& s = macro_choices();
    const auto& slots = StandardMacros::instance().all();

    // Quick buttons: "(Empty)", the standard slots, then the light.
    std::string quick = lv_tr("(Empty)");
    std::vector<std::string> slot_names;
    for (const auto& slot : slots) {
        quick += "\n" + std::string(slot.translated_name());
        slot_names.push_back(slot.slot_name);
    }
    quick += std::string("\n") + lv_tr("Light");
    helix::ui::publish_options(s.quick_options, quick);
    // Each picker shows what its slot resolves to, so a slot the light fills by
    // default reads "Light" rather than the "(Empty)" it stores.
    const StoredQuickSlots stored = read_stored_quick_slots();
    const auto kinds = resolve_current_quick_slots(stored);
    for (size_t i = 0; i < s.quick_selected.size(); ++i) {
        helix::ui::publish_selected(s.quick_selected[i],
                                    quick_slot_picker_index(kinds[i], stored.value[i], slot_names));
    }

    // Paused menu: "(Empty)", then the macros a picker offers.
    s.paused_macros.clear();
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        s.paused_macros = helix::pickable_macro_names(api->hardware().macros());
    }
    std::string paused = lv_tr("(Empty)");
    for (const auto& macro : s.paused_macros) {
        paused += "\n" + macro;
    }
    s.paused_options_buf.publish(s.paused_options, paused);
    for (size_t i = 0; i < s.paused_selected.size(); ++i) {
        const auto it =
            std::find(s.paused_macros.begin(), s.paused_macros.end(), helix::read_paused_macro(i));
        helix::ui::publish_selected(
            s.paused_selected[i],
            it == s.paused_macros.end() ? 0 : static_cast<int>(it - s.paused_macros.begin()) + 1);
    }

    // Standard slots: the automatic entry, then the printer's macros.
    s.macros = sorted_printer_macros();
    for (size_t i = 0; i < kSlotCount; ++i) {
        const StandardMacroInfo& info =
            StandardMacros::instance().get(static_cast<StandardMacroSlot>(i));
        std::string options = first_entry(info);
        for (const auto& macro : s.macros) {
            options += "\n" + macro;
        }
        s.slot_options_buf[i].publish(s.slot_options[i], options);
        int selected = 0; // the automatic entry
        for (size_t m = 0; m < s.macros.size() && !info.configured_macro.empty(); ++m) {
            if (s.macros[m] == info.configured_macro) {
                selected = static_cast<int>(m) + 1;
                break;
            }
        }
        helix::ui::publish_selected(s.slot_selected[i], selected);
    }
}

void apply_quick_button_pick(size_t button, int index) {
    if (button >= kQuickButtonKeys.size()) {
        return;
    }
    const std::string slot_name = MacroButtonsOverlay::quick_button_index_to_slot_name(index);
    Config* config = Config::get_instance();
    config->set<std::string>(kQuickButtonKeys[button], slot_name);
    config->save();
    spdlog::info("[MacroButtons] Quick button {} set to: {}", button + 1,
                 slot_name.empty() ? "(empty)" : slot_name);
    publish_macro_choices();
}

namespace {

void save_paused_macro_name(size_t i, const std::string& macro) {
    Config* config = Config::get_instance();
    config->set<std::string>(config->df() + kPausedMacroKeys[i], macro);
    config->save();
    spdlog::info("[MacroButtons] Paused menu macro {} set to: {}", i + 1,
                 macro.empty() ? "(empty)" : macro);
    publish_macro_choices();
    if (auto* panel = lazy_global_if_exists<PrintStatusPanel>()) {
        panel->refresh_paused_more();
    }
}

} // namespace

void apply_paused_macro_pick(size_t i, int index) {
    MacroChoiceSubjects& s = macro_choices();
    if (i >= kPausedMacroKeys.size() || index < 0 ||
        static_cast<size_t>(index) > s.paused_macros.size()) {
        spdlog::warn("[MacroButtons] Pick {} is not in paused macro {}'s list", index, i + 1);
        publish_macro_choices();
        return;
    }
    save_paused_macro_name(i, index == 0 ? std::string()
                                         : s.paused_macros[static_cast<size_t>(index) - 1]);
}

MacroRestore save_paused_macro(size_t i) {
    if (i >= kPausedMacroKeys.size()) {
        return nullptr;
    }
    return [i, macro = helix::read_paused_macro(i)] {
        save_paused_macro_name(i, macro);
        return true;
    };
}

void apply_standard_macro_pick(StandardMacroSlot slot, int index) {
    const auto i = static_cast<size_t>(slot);
    MacroChoiceSubjects& s = macro_choices();
    if (i >= kSlotCount || index < 0 || static_cast<size_t>(index) > s.macros.size()) {
        spdlog::warn("[MacroButtons] Pick {} is not in slot {}'s list", index, i);
        publish_macro_choices();
        return;
    }
    // Entry 0 is the automatic entry, whatever language it reads in, and it clears the
    // configured macro.
    const std::string macro = index == 0 ? std::string() : s.macros[static_cast<size_t>(index) - 1];
    StandardMacros::instance().set_macro(slot, macro);
    const auto& info = StandardMacros::instance().get(slot);
    spdlog::info("[MacroButtons] {} macro set to: {} (resolved: {})", info.display_name,
                 macro.empty() ? "(auto)" : macro, info.get_macro());
    publish_macro_choices();
}

MacroRestore save_quick_button(size_t button) {
    if (button >= kQuickButtonKeys.size()) {
        return nullptr;
    }
    const StoredQuickSlots stored = read_stored_quick_slots();
    const bool user_set = stored.user_set[button];
    const std::string value = stored.value[button];
    return [button, user_set, value] {
        Config* config = Config::get_instance();
        const std::string key = kQuickButtonKeys[button];
        if (user_set) {
            config->set<std::string>(key, value);
        } else if (config->exists(key)) {
            // Never written before: the default, and the light's fill, apply again.
            const size_t slash = key.rfind('/');
            config->get_json(key.substr(0, slash)).erase(key.substr(slash + 1));
        }
        config->save();
        publish_macro_choices();
        return true;
    };
}

MacroRestore save_standard_macro(StandardMacroSlot slot) {
    const std::string macro = StandardMacros::instance().get(slot).configured_macro;
    return [slot, macro] {
        if (StandardMacros::instance().get(slot).configured_macro == macro) {
            return true;
        }
        if (!macro.empty()) {
            const auto macros = sorted_printer_macros();
            if (std::find(macros.begin(), macros.end(), macro) == macros.end()) {
                return false;
            }
        }
        StandardMacros::instance().set_macro(slot, macro);
        publish_macro_choices();
        return true;
    };
}

} // namespace helix::settings
