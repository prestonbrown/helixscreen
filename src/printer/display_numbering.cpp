// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "display_numbering.h"

#include "ams_backend.h"
#include "ams_lane_nouns.h"
#include "ams_own_tool_numbers.h"
#include "ams_shared_spool_lanes.h"
#include "ams_state.h"
#include "external_spool_slot.h"
#include "klipper_extruder_naming.h"
#include "lvgl.h"
#include "settings_manager.h"
#include "tool_state.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <atomic>

namespace helix::ui {

std::string noun_text_plural(LaneNoun noun) {
    switch (noun) {
    case LaneNoun::Lane:
        return lv_tr("Lanes");
    case LaneNoun::Gate:
        return lv_tr("Gates");
    case LaneNoun::Tool:
        return lv_tr("Tools");
    case LaneNoun::Feeder:
        return lv_tr("Feeders");
    case LaneNoun::Toolhead:
        return lv_tr("Toolheads");
    case LaneNoun::Slot:
        break;
    }
    return lv_tr("Slots");
}

namespace {

std::atomic<bool> g_lane_numbering_from_zero{false};
} // namespace

std::string tool_label(int gcode_tool) {
    if (gcode_tool < 0)
        return {};
    return "T" + std::to_string(gcode_tool);
}

std::vector<int> lane_tools_active_first(int active, const std::vector<int>& lane_tools) {
    std::vector<int> ordered;
    if (active >= 0)
        ordered.push_back(active);
    for (const int tool : lane_tools) {
        if (tool >= 0 && tool != active)
            ordered.push_back(tool);
    }
    return ordered;
}

std::string lane_tools_text(int active, const std::vector<int>& lane_tools) {
    const std::vector<int> ordered = lane_tools_active_first(active, lane_tools);
    if (ordered.size() < 2)
        return {};
    std::string text;
    for (const int tool : ordered)
        text += (text.empty() ? "" : ", ") + tool_label(tool);
    return text;
}

std::string lane_tool_badge_text(int active, const std::vector<int>& lane_tools, bool compact) {
    const std::vector<int> ordered = lane_tools_active_first(active, lane_tools);
    if (ordered.size() < 2)
        return tool_label(active);
    if (compact)
        return tool_label(ordered.front()) + " +";
    return tool_label(ordered.front()) + " +" + std::to_string(ordered.size() - 1);
}

std::string extruder_label(int index) {
    const int n = lane_number(index);
    return n < 0 ? std::string() : "E" + std::to_string(n);
}

std::string tool_number_text(ToolNumberStyle style, std::string_view name, int index) {
    if (index < 0)
        return {};
    if (style == ToolNumberStyle::Physical)
        return lane_number_text(index);
    return is_generated_tool_name(name) ? std::string(name) : tool_label(index);
}

std::string tool_badge_label(ToolNumberStyle style, std::string_view name, int index) {
    if (index < 0)
        return {};
    if (!is_generated_tool_name(name))
        return std::string(name);
    return tool_number_text(style, name, index);
}

std::string tool_name_label(LaneNoun noun, ToolNumberStyle style, std::string_view name,
                            int index) {
    if (index < 0)
        return {};
    if (!is_generated_tool_name(name))
        return std::string(name);
    return style == ToolNumberStyle::Gcode ? std::string(name) : lane_label(noun, index);
}

std::string tool_label_in_form(LaneNoun noun, ToolNumberStyle style, std::string_view name,
                               int index, ToolLabelForm form) {
    if (index < 0)
        return {};
    const bool generated = is_generated_tool_name(name);
    if (form == ToolLabelForm::Short)
        return tool_number_text(style, name, index);
    const std::string code = generated ? std::string(name) : tool_label(index);
    if (form != ToolLabelForm::Full)
        return code;
    const std::string label = tool_name_label(noun, style, name, index);
    if (label == code)
        return code;
    // Where the G-code name is the number the label shows ("Tool 2" for a T2,
    // or "Tool 0" counting from zero), the pair would only repeat it.
    if (generated && code == tool_label(lane_number(index)))
        return label;
    return fmt::format(lv_tr("{} ({})"), label, code);
}

std::string head_number_text(ToolNumberStyle style, const HeadIdentity& head) {
    if (head.name.empty())
        return style == ToolNumberStyle::Gcode ? extruder_label(head.index)
                                               : lane_number_text(head.index);
    return tool_number_text(style, head.name, head.index);
}

std::string head_badge_label(ToolNumberStyle style, const HeadIdentity& head) {
    if (head.name.empty())
        return head_number_text(style, head);
    return tool_badge_label(style, head.name, head.index);
}

std::string head_name_label(LaneNoun noun, ToolNumberStyle style, const HeadIdentity& head) {
    if (head.name.empty())
        return style == ToolNumberStyle::Gcode ? extruder_label(head.index)
                                               : lane_label(noun, head.index);
    return tool_name_label(noun, style, head.name, head.index);
}

std::string head_label_in_form(LaneNoun noun, ToolNumberStyle style, const HeadIdentity& head,
                               ToolLabelForm form) {
    if (!head.name.empty())
        return tool_label_in_form(noun, style, head.name, head.index, form);
    const std::string code = extruder_label(head.index);
    if (style == ToolNumberStyle::Gcode || code.empty())
        return code;
    if (form != ToolLabelForm::Full)
        return lane_number_text(head.index);
    // Never shortened to the label alone, as a counted-from-zero "Tool 0 (T0)"
    // is: "Tool 5" there reads as T5, which on a lane rig loads some lane.
    return fmt::format(lv_tr("{} ({})"), lane_label(noun, head.index), code);
}

std::string head_toolhead_badge_label(ToolNumberStyle style, const HeadIdentity& head) {
    if (head.name.empty())
        return extruder_label(head.index);
    return head_label_in_form(LaneNoun::Tool, style, head, ToolLabelForm::Short);
}

std::string fed_lane_tool_label(std::string_view lane, int tool, ToolLabelForm form) {
    if (lane.empty() || tool < 0)
        return {};
    const std::string code = tool_label(tool);
    if (form != ToolLabelForm::Full)
        return code;
    return fmt::format(lv_tr("{} ({})"), lane, code);
}

ToolLabelForm pick_tool_label_form(const std::function<bool(ToolLabelForm)>& fits) {
    for (ToolLabelForm form : kToolLabelForms) {
        if (fits(form))
            return form;
    }
    return ToolLabelForm::Short;
}

void set_lane_numbering_from_zero(bool from_zero) {
    g_lane_numbering_from_zero.store(from_zero, std::memory_order_relaxed);
}

bool lane_numbering_from_zero() {
    return g_lane_numbering_from_zero.load(std::memory_order_relaxed);
}

int lane_number(int index) {
    if (index < 0)
        return -1;
    return lane_numbering_from_zero() ? index : index + 1;
}

int display_ordinal(int index) {
    if (index < 0)
        return -1;
    return index + 1;
}

std::string lane_number_text(int index) {
    const int n = lane_number(index);
    if (n < 0)
        return {};
    return std::to_string(n);
}

std::string noun_text(LaneNoun noun) {
    switch (noun) {
    case LaneNoun::Lane:
        return lv_tr("Lane");
    case LaneNoun::Gate:
        return lv_tr("Gate");
    case LaneNoun::Tool:
        return lv_tr("Tool");
    case LaneNoun::Feeder:
        return lv_tr("Feeder");
    case LaneNoun::Toolhead:
        return lv_tr("Toolhead");
    case LaneNoun::Slot:
        break;
    }
    return lv_tr("Slot");
}

std::string backup_lane_text(LaneNoun noun) {
    switch (noun) {
    case LaneNoun::Lane:
        return lv_tr("Backup Lane");
    case LaneNoun::Gate:
        return lv_tr("Backup Gate");
    case LaneNoun::Tool:
        return lv_tr("Backup Tool");
    case LaneNoun::Feeder:
        return lv_tr("Backup Feeder");
    case LaneNoun::Toolhead:
        return lv_tr("Backup Toolhead");
    case LaneNoun::Slot:
        break;
    }
    return lv_tr("Backup Slot");
}

std::string lane_label(LaneNoun noun, int index) {
    const int n = lane_number(index);
    if (n < 0)
        return {};
    return noun_text(noun) + " " + std::to_string(n);
}

namespace {
bool lane_is_gcode_tool(LaneNoun noun, ToolNumberStyle style) {
    return (noun == LaneNoun::Tool || noun == LaneNoun::Toolhead) &&
           style == ToolNumberStyle::Gcode;
}
} // namespace

std::string tool_lane_label(LaneNoun noun, ToolNumberStyle style, int index, int tool_number) {
    if (index < 0)
        return {};
    if (lane_is_gcode_tool(noun, style))
        // HEAD_LABEL_OK: a lane that is a tool, named, never mounted
        return tool_label(tool_number >= 0 ? tool_number : index);
    return lane_label(noun, index);
}

std::string tool_lane_label(LaneNoun noun, ToolNumberStyle style,
                            std::string_view unit_display_name, int index, int tool_number) {
    const std::string body = tool_lane_label(noun, style, index, tool_number);
    if (unit_display_name.empty() || body.empty())
        return body;
    return unit_scoped_label(unit_display_name, body);
}

std::string tool_lane_number_text(LaneNoun noun, ToolNumberStyle style, int index,
                                  int tool_number) {
    if (index < 0)
        return {};
    if (lane_is_gcode_tool(noun, style))
        // HEAD_LABEL_OK: a lane that is a tool, named, never mounted
        return tool_label(tool_number >= 0 ? tool_number : index);
    return lane_number_text(index);
}

std::string clear_spool_blocked_hint(LaneNoun noun, int index) {
    // lv_tr() returns the format string in the active locale; fmt::format
    // substitutes the label, the same composition NOTIFY_INFO uses for the
    // "{} spool cleared" toast.
    return fmt::format(lv_tr("{} is feeding the current print. Clear it after the print ends."),
                       lane_label(noun, index));
}

std::string unit_scoped_label(std::string_view unit_display_name, std::string_view body) {
    if (unit_display_name.empty() || body.empty())
        return std::string(body);
    return std::string(unit_display_name) + " " + kUnitSeparator + " " + std::string(body);
}

std::string lane_label(LaneNoun noun, std::string_view unit_display_name, int index) {
    if (unit_display_name.empty())
        return lane_label(noun, index);
    const std::string body = lane_label(noun, index);
    if (body.empty())
        return {};
    return unit_scoped_label(unit_display_name, body);
}

std::string lane_range_label(LaneNoun noun, int first_index, int last_index) {
    const int first = lane_number(first_index);
    const int last = lane_number(last_index);
    if (first < 0 || last < 0 || last < first)
        return {};
    // "Slots 3-3" is not how anyone says it, and a plural header over one
    // position is wrong in every locale that inflects.
    if (first == last)
        return lane_label(noun, first_index);
    return noun_text_plural(noun) + " " + std::to_string(first) + "-" + std::to_string(last);
}

LaneNoun active_lane_noun() {
    auto& ams = AmsState::instance();
    const auto* backend = ams.get_backend();
    return backend ? backend->lane_noun() : LaneNoun::Slot;
}

std::string backend_lane_label(const AmsBackend& backend, int slot) {
    std::string name = backend.lane_name(slot);
    return name.empty() ? lane_label(helix::lane_noun_for(backend, slot), slot) : name;
}

std::string upstream_lane_caption(const helix::AmsSystemInfo& info, const AmsBackend& backend,
                                  int slot, UpstreamLaneForm form) {
    const auto upstream = helix::upstream_slot(backend, slot);
    if (!upstream) {
        return {};
    }
    for (size_t u = 0; u < info.units.size(); ++u) {
        const helix::AmsUnit& unit = info.units[u];
        if (*upstream >= unit.first_slot_global_index &&
            *upstream < unit.first_slot_global_index + unit.slot_count) {
            const int local = *upstream - unit.first_slot_global_index;
            const std::string name = unit_display_name(unit, static_cast<int>(u));
            if (form == UpstreamLaneForm::Label) {
                return name + " " + lane_label(helix::lane_noun_for(backend, *upstream), local);
            }
            return unit_scoped_label(name, lane_number_text(local));
        }
    }
    return {};
}

std::string active_lane_label(int slot) {
    auto& ams = AmsState::instance();
    const auto* backend = ams.get_backend();
    return backend ? backend_lane_label(*backend, slot) : lane_label(LaneNoun::Slot, slot);
}

LaneNoun active_tool_noun() {
    auto& ams = AmsState::instance();
    const auto* backend = ams.get_backend();
    return backend ? backend->tool_noun() : LaneNoun::Tool;
}

ToolNumberStyle resolve_tool_number_style(ToolNumberStyleSetting setting,
                                          ToolNumberStyle backend_hint) {
    switch (setting) {
    case ToolNumberStyleSetting::Physical:
        return ToolNumberStyle::Physical;
    case ToolNumberStyleSetting::Gcode:
        return ToolNumberStyle::Gcode;
    case ToolNumberStyleSetting::Auto:
        break;
    }
    return backend_hint;
}

ToolNumberStyle tool_number_style_with_setting(ToolNumberStyle backend_hint) {
    return resolve_tool_number_style(
        SettingsManager::instance().get_tool_number_style_setting_any_thread(), backend_hint);
}

ToolNumberStyle active_tool_number_style() {
    auto& ams = AmsState::instance();
    const auto* backend = ams.get_backend();
    return tool_number_style_with_setting(backend ? backend->tool_number_style()
                                                  : ToolNumberStyle::Physical);
}

namespace {
/// The number the active backend's lane @p index owns, or -1.
int active_lane_own_tool_number(int index) {
    const auto* backend = AmsState::instance().get_backend();
    const auto* numbers = backend ? backend->as<IOwnToolNumbers>() : nullptr;
    return numbers ? numbers->lane_own_tool_number(index) : -1;
}
} // namespace

std::string active_tool_lane_label(LaneNoun noun, int index) {
    return tool_lane_label(noun, active_tool_number_style(), index,
                           active_lane_own_tool_number(index));
}

std::string active_place_label(int slot) {
    if (slot == kExternalSpoolSlot) {
        return lv_tr("External Spool");
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    return active_tool_lane_label(
        backend ? helix::lane_noun_for(*backend, slot) : active_lane_noun(), slot);
}

std::string active_tool_lane_label(LaneNoun noun, std::string_view unit_display_name, int index) {
    return tool_lane_label(noun, active_tool_number_style(), unit_display_name, index,
                           active_lane_own_tool_number(index));
}

std::string active_tool_lane_number_text(LaneNoun noun, int index) {
    return tool_lane_number_text(noun, active_tool_number_style(), index,
                                 active_lane_own_tool_number(index));
}

std::string active_tool_badge_label(std::string_view name, int index) {
    return tool_badge_label(active_tool_number_style(), name, index);
}

std::string active_tool_name_label(std::string_view name, int index) {
    return tool_name_label(active_tool_noun(), active_tool_number_style(), name, index);
}

std::string active_tool_label(std::string_view name, int index, ToolLabelForm form) {
    return tool_label_in_form(active_tool_noun(), active_tool_number_style(), name, index, form);
}

std::string active_head_name_label(const HeadIdentity& head) {
    return head_name_label(active_tool_noun(), active_tool_number_style(), head);
}

std::string active_head_label(const HeadIdentity& head, ToolLabelForm form) {
    return head_label_in_form(active_tool_noun(), active_tool_number_style(), head, form);
}

namespace {

/// The head ToolState holds for @p extruder, or an identity with index -1. An
/// extruder several docked heads share (INDX's Smart Head) names none of them.
HeadIdentity head_for_extruder(const std::string& extruder) {
    if (extruder.empty())
        return {};
    const auto& ts = ToolState::instance();
    const auto& heads = ts.physical_heads();
    if (std::count_if(heads.begin(), heads.end(),
                      [&](const PhysicalHead& h) { return h.extruder_name == extruder; }) != 1)
        return {};
    return ts.head_identity_for_extruder(extruder);
}

/// The extruder @p backend says its head @p head prints through, or empty.
std::string extruder_of_head(const AmsBackend& backend, const AmsSystemInfo& info, int head) {
    for (int slot = 0; slot < info.total_slots; ++slot) {
        if (backend.head_for_slot(slot) != head)
            continue;
        if (const SlotInfo* s = info.get_slot_global(slot); s && !s->extruder_name.empty())
            return s->extruder_name;
    }
    const int extruders = std::max(info.total_slots, backend.filament_head_count());
    for (int e = 0; e < extruders; ++e) {
        const auto slot = backend.slot_for_extruder(e);
        if (slot && backend.head_for_slot(*slot) == head)
            return helix::extruder_name_for_tool(e);
    }
    return {};
}

/// The extruder that tells @p backend's head @p head apart, or empty when it
/// names none or another of the backend's heads names the same one (INDX's
/// docked heads all print through its Smart Head's one extruder).
std::string backend_head_extruder(const AmsBackend& backend, const AmsSystemInfo& info, int head) {
    const std::string extruder = extruder_of_head(backend, info, head);
    if (extruder.empty())
        return {};
    for (int other = 0; other < backend.filament_head_count(); ++other) {
        if (other != head && extruder_of_head(backend, info, other) == extruder)
            return {};
    }
    return extruder;
}

} // namespace

std::string active_head_label_for_tool(int tool, ToolLabelForm form) {
    if (tool < 0)
        return {};
    const HeadIdentity head = ToolState::instance().head_identity_for_tool(tool);
    return head.index < 0 ? active_tool_label(tool_label(tool), tool, form)
                          : active_head_label(head, form);
}

std::string active_head_name_label_for_tool(int tool) {
    if (tool < 0)
        return {};
    const HeadIdentity head = ToolState::instance().head_identity_for_tool(tool);
    return head.index < 0 ? active_tool_name_label(tool_label(tool), tool)
                          : active_head_name_label(head);
}

std::string active_backend_head_name_label(const AmsBackend& backend, int head) {
    if (head < 0)
        return {};
    const HeadIdentity identity =
        head_for_extruder(backend_head_extruder(backend, backend.get_system_info(), head));
    return identity.index < 0 ? active_head_name_label_for_tool(head)
                              : active_head_name_label(identity);
}

std::string active_extruder_head_badge_label(std::string_view extruder) {
    HeadIdentity identity = head_for_extruder(std::string(extruder));
    if (identity.index < 0) {
        const auto number = helix::tool_number_for_extruder(extruder);
        if (!number)
            return {};
        identity = HeadIdentity{{}, *number, {}};
    }
    return head_toolhead_badge_label(active_tool_number_style(), identity);
}

std::string active_toolhead_badge_label_for_tool(int tool) {
    if (tool < 0)
        return {};
    const HeadIdentity head = ToolState::instance().head_identity_for_tool(tool);
    return head.index < 0 ? active_tool_label(tool_label(tool), tool, ToolLabelForm::Short)
                          : head_toolhead_badge_label(active_tool_number_style(), head);
}

namespace {
/// The badge on @p backend's head @p head where its extruder tells it apart,
/// else empty.
std::string backend_head_badge(const AmsBackend& backend, const AmsSystemInfo& info, int head) {
    const HeadIdentity identity = head_for_extruder(backend_head_extruder(backend, info, head));
    return identity.index >= 0 ? head_toolhead_badge_label(active_tool_number_style(), identity)
                               : std::string();
}
} // namespace

std::string active_backend_head_badge_label(const AmsBackend& backend, const AmsSystemInfo& info,
                                            int head) {
    if (head < 0)
        return {};
    std::string badge = backend_head_badge(backend, info, head);
    return badge.empty() ? active_toolhead_badge_label_for_tool(head) : badge;
}

std::string active_slot_head_badge_label(const AmsBackend& backend, const AmsSystemInfo& info,
                                         int slot) {
    if (slot < 0)
        return {};
    if (const auto head = backend.head_for_slot(slot)) {
        std::string badge = backend_head_badge(backend, info, *head);
        if (!badge.empty())
            return badge;
    }
    const SlotInfo* s = info.get_slot_global(slot);
    const int mapped = s ? s->mapped_tool : -1;
    return active_toolhead_badge_label_for_tool(mapped >= 0 ? mapped : slot);
}

std::string active_slot_head_extruder(const AmsBackend& backend, const AmsSystemInfo& info,
                                      int slot) {
    if (slot < 0)
        return {};
    if (const auto head = backend.head_for_slot(slot)) {
        std::string extruder = backend_head_extruder(backend, info, *head);
        if (!extruder.empty())
            return extruder;
    }
    const SlotInfo* s = info.get_slot_global(slot);
    const int mapped = s ? s->mapped_tool : -1;
    return ToolState::instance().extruder_name_for_tool(mapped >= 0 ? mapped : slot);
}

std::string active_slot_head_label(const AmsBackend& backend, const AmsSystemInfo& info, int slot,
                                   ToolLabelForm form) {
    if (slot < 0)
        return {};
    if (const auto head = backend.head_for_slot(slot)) {
        const HeadIdentity identity =
            head_for_extruder(backend_head_extruder(backend, info, *head));
        if (identity.index >= 0)
            return active_head_label(identity, form);
    }
    const SlotInfo* s = info.get_slot_global(slot);
    const int mapped = s ? s->mapped_tool : -1;
    return active_head_label_for_tool(mapped >= 0 ? mapped : slot, form);
}

std::string active_slot_head_name_label(const AmsBackend& backend, int slot) {
    const auto head = backend.head_for_slot(slot);
    return head ? active_backend_head_name_label(backend, *head) : std::string();
}

std::string active_head_badge_label(const HeadIdentity& head) {
    return head_badge_label(active_tool_number_style(), head);
}

bool tool_badges_add_information(const std::vector<int>& tool_to_slot, int slot_count) {
    if (tool_to_slot.empty())
        return true;
    for (size_t tool = 0; tool < tool_to_slot.size(); ++tool) {
        const int slot = tool_to_slot[tool];
        if (slot < 0 || slot >= slot_count || slot != static_cast<int>(tool))
            return true;
    }
    return false;
}

std::string unit_display_name(const helix::AmsUnit& unit, int unit_index) {
    // Prefer display_name (short, pretty) over internal name
    std::string raw;
    if (!unit.display_name.empty()) {
        raw = unit.display_name;
    } else if (!unit.name.empty()) {
        raw = unit.name;
    } else {
        return "Unit " + std::to_string(display_ordinal(unit_index));
    }

    std::replace(raw.begin(), raw.end(), '_', ' ');
    return raw;
}

} // namespace helix::ui
