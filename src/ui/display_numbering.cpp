// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "display_numbering.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "i18n_plural.h"
#include "klipper_extruder_naming.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "tool_state.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <atomic>
#include <cstdio>

namespace helix::ui {

namespace {

/**
 * @brief The translated plural for @p noun, as a range header spells it.
 *
 * One fixed nominative plural per noun per locale, never derived from how many
 * positions the range covers: Russian would need three forms for a count and
 * agrees with neither end of a range, and a header is not a count anyway.
 */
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

std::atomic<bool> g_lane_numbering_from_zero{false};
} // namespace

std::string tool_label(int gcode_tool) {
    if (gcode_tool < 0)
        return {};
    return "T" + std::to_string(gcode_tool);
}

bool is_generated_tool_name(std::string_view name) {
    if (name.size() < 2 || name[0] != 'T')
        return false;
    for (size_t i = 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9')
            return false;
    }
    return true;
}

std::string tool_name_label(LaneNoun noun, std::string_view name, int index) {
    if (index < 0)
        return {};
    if (is_generated_tool_name(name))
        return lane_label(noun, index);
    return std::string(name);
}

std::string tool_label_in_form(LaneNoun noun, std::string_view name, int index,
                               ToolLabelForm form) {
    if (index < 0)
        return {};
    const bool generated = is_generated_tool_name(name);
    if (form == ToolLabelForm::Short)
        return lane_number_text(index);
    const std::string code = generated ? std::string(name) : tool_label(index);
    if (form != ToolLabelForm::Full)
        return code;
    // Where the G-code name is the number the label shows ("Tool 2" for a T2,
    // or "Tool 0" counting from zero), the pair would only repeat it.
    if (generated && code == tool_label(lane_number(index)))
        return tool_name_label(noun, name, index);
    return fmt::format(lv_tr("{} ({})"), tool_name_label(noun, name, index), code);
}

std::string head_name_label(LaneNoun noun, const HeadIdentity& head) {
    if (head.name.empty())
        return lane_label(noun, head.index);
    return tool_name_label(noun, head.name, head.index);
}

std::string extruder_label(int index) {
    const int n = lane_number(index);
    return n < 0 ? std::string() : "E" + std::to_string(n);
}

std::string head_label_in_form(LaneNoun noun, const HeadIdentity& head, ToolLabelForm form) {
    if (!head.name.empty())
        return tool_label_in_form(noun, head.name, head.index, form);
    const std::string code = extruder_label(head.index);
    if (code.empty())
        return code;
    if (form != ToolLabelForm::Full)
        return lane_number_text(head.index);
    // Never shortened to the label alone, as a counted-from-zero "Tool 0 (T0)"
    // is: "Tool 5" there reads as T5, which on a lane rig loads some lane.
    return fmt::format(lv_tr("{} ({})"), lane_label(noun, head.index), code);
}

std::string head_number_or_name(const HeadIdentity& head) {
    if (head.name.empty())
        return lane_number_text(head.index);
    return tool_number_or_name(head.name, head.index);
}

std::string head_toolhead_badge_label(const HeadIdentity& head) {
    if (head.name.empty())
        return extruder_label(head.index);
    return head_label_in_form(LaneNoun::Tool, head, ToolLabelForm::Short);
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

std::string lane_count_label(LaneNoun noun, int count) {
    // Wide enough for the longest form: ru "Печатающие головки" is 35 bytes.
    // Each tr_plural() sits inside its snprintf so the format-specifier gate
    // sees the pair - a format held in a variable between the two is invisible
    // to it. No default: a new enumerator must fail to compile here, not pass a
    // null format to snprintf.
    char buf[64];
    const auto n = static_cast<uint64_t>(count);
    switch (noun) {
    case LaneNoun::Lane:
        snprintf(buf, sizeof(buf), tr_plural("%d lane", "%d lanes", n), count);
        return buf;
    case LaneNoun::Gate:
        snprintf(buf, sizeof(buf), tr_plural("%d gate", "%d gates", n), count);
        return buf;
    case LaneNoun::Tool:
        snprintf(buf, sizeof(buf), tr_plural("%d tool", "%d tools", n), count);
        return buf;
    case LaneNoun::Feeder:
        snprintf(buf, sizeof(buf), tr_plural("%d feeder", "%d feeders", n), count);
        return buf;
    case LaneNoun::Toolhead:
        snprintf(buf, sizeof(buf), tr_plural("%d toolhead", "%d toolheads", n), count);
        return buf;
    case LaneNoun::Slot:
        snprintf(buf, sizeof(buf), tr_plural("%d slot", "%d slots", n), count);
        return buf;
    }
    return {};
}

LaneNoun active_lane_noun() {
    auto& ams = AmsState::instance();
    const auto* backend = ams.get_backend();
    return backend ? backend->lane_noun() : LaneNoun::Slot;
}

std::string backend_lane_label(const AmsBackend& backend, int slot) {
    std::string name = backend.lane_name(slot);
    return name.empty() ? lane_label(backend.lane_noun(), slot) : name;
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

std::string tool_number_or_name(std::string_view name, int index) {
    return is_generated_tool_name(name) ? lane_number_text(index) : std::string(name);
}

std::string active_tool_name_label(std::string_view name, int index) {
    return tool_name_label(active_tool_noun(), name, index);
}

std::string active_tool_label(std::string_view name, int index, ToolLabelForm form) {
    return tool_label_in_form(active_tool_noun(), name, index, form);
}

std::string active_head_name_label(const HeadIdentity& head) {
    return head_name_label(active_tool_noun(), head);
}

std::string active_head_label(const HeadIdentity& head, ToolLabelForm form) {
    return head_label_in_form(active_tool_noun(), head, form);
}

std::string active_head_name_label_for_tool(int tool) {
    if (tool < 0)
        return {};
    const HeadIdentity head = ToolState::instance().head_identity_for_tool(tool);
    return head.index < 0 ? active_tool_name_label(tool_label(tool), tool)
                          : active_head_name_label(head);
}

std::string active_head_label_for_tool(int tool, ToolLabelForm form) {
    if (tool < 0)
        return {};
    const HeadIdentity head = ToolState::instance().head_identity_for_tool(tool);
    return head.index < 0 ? active_tool_label(tool_label(tool), tool, form)
                          : active_head_label(head, form);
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

std::string active_backend_head_name_label(const AmsBackend& backend, int head) {
    if (head < 0)
        return {};
    const HeadIdentity identity =
        head_for_extruder(backend_head_extruder(backend, backend.get_system_info(), head));
    return identity.index < 0 ? active_head_name_label_for_tool(head)
                              : active_head_name_label(identity);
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

std::string active_extruder_head_badge_label(std::string_view extruder) {
    HeadIdentity identity = head_for_extruder(std::string(extruder));
    if (identity.index < 0) {
        const auto number = helix::tool_number_for_extruder(extruder);
        if (!number)
            return {};
        identity = HeadIdentity{{}, *number, {}};
    }
    return head_toolhead_badge_label(identity);
}

std::string active_toolhead_badge_label_for_tool(int tool) {
    if (tool < 0)
        return {};
    const HeadIdentity head = ToolState::instance().head_identity_for_tool(tool);
    return head.index < 0 ? active_tool_label(tool_label(tool), tool, ToolLabelForm::Short)
                          : head_toolhead_badge_label(head);
}

std::string active_slot_head_badge_label(const AmsBackend& backend, const AmsSystemInfo& info,
                                         int slot) {
    if (slot < 0)
        return {};
    if (const auto head = backend.head_for_slot(slot)) {
        const HeadIdentity identity =
            head_for_extruder(backend_head_extruder(backend, info, *head));
        if (identity.index >= 0)
            return head_toolhead_badge_label(identity);
    }
    const SlotInfo* s = info.get_slot_global(slot);
    const int mapped = s ? s->mapped_tool : -1;
    return active_toolhead_badge_label_for_tool(mapped >= 0 ? mapped : slot);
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

} // namespace helix::ui
