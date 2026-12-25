// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/tool_number_style.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class AmsBackend;
struct AmsSystemInfo;
struct AmsUnit;
struct HeadIdentity;
} // namespace helix

namespace helix::ui {

/// U+00B7 MIDDLE DOT, the separator between a unit name and a position inside
/// it. Shared so every "Unit · N" label spells it the same way.
inline constexpr const char* kUnitSeparator = "\xc2\xb7";

/**
 * @brief The word a backend uses for one physical filament position.
 *
 * An enum rather than a string so a caller cannot compare the wrong spelling
 * and silently fall through to the default.
 */
enum class LaneNoun : uint8_t {
    Slot,     ///< Bambu-style AMS, K2 CFS, ACE, QIDI Box, AD5X IFS
    Lane,     ///< AFC
    Gate,     ///< Happy Hare
    Tool,     ///< Tool changer: each position carries its own toolhead
    Feeder,   ///< Snapmaker U1: where filament enters the AMS ("Feeder 1".."Feeder 4")
    Toolhead, ///< Snapmaker U1: the printing end ("Toolhead 1".."Toolhead 4") - a
              ///< distinct physical thing from Feeder, 1:1 but not the same word
};

/**
 * @brief Spell a G-code tool.
 *
 * 0-based and T-prefixed, because this is the number a user types into a
 * console and the number the slicer emitted. Never renumbered.
 *
 * @param gcode_tool 0-based tool index; negative yields an empty string
 */
std::string tool_label(int gcode_tool);

/// The tools a lane carries with the one in use first, then the rest in the firmware's order.
std::vector<int> lane_tools_active_first(int active, const std::vector<int>& lane_tools);

/// A multi-tool lane's tools as text, the one in use first: "T2, T0, T20". Empty when the
/// lane carries fewer than two.
std::string lane_tools_text(int active, const std::vector<int>& lane_tools);

/// What a lane's tool badge says: tool_label() for one tool; for several, the tool in use and a
/// count of the rest ("T2 +2"), or with @p compact just the tool in use and a "+" ("T2 +"), for a
/// lane too tight for the count. The lane's menu lists them all (lane_tools_text()).
std::string lane_tool_badge_text(int active, const std::vector<int>& lane_tools,
                                 bool compact = false);

/**
 * @brief The number of the tool at @p index in @p style: "1", or "T0".
 *
 * Physical is the 1-based position. Gcode is the tool's G-code identity: its
 * name when that has the generated shape (a `[tool T5]` at slot 2 is "T5"),
 * else tool_label(index).
 *
 * @return empty when @p index is negative
 */
std::string tool_number_text(ToolNumberStyle style, std::string_view name, int index);

/**
 * @brief A tool's badge: its configured name ("Left") verbatim, else tool_number_text().
 * @return empty when @p index is negative
 */
std::string tool_badge_label(ToolNumberStyle style, std::string_view name, int index);

/**
 * @brief What the tool at @p index is called on the machine.
 *
 * A configured name ("Left") is the machine's physical label and is returned
 * verbatim. A generated "T<n>" name gets the physical position ("Tool 1") in
 * Physical style and the G-code name ("T0") in Gcode style.
 *
 * @param noun what the printer calls a tool (active_tool_noun()): "Toolhead 1" on a U1
 * @return empty when @p index is negative
 */
std::string tool_name_label(LaneNoun noun, ToolNumberStyle style, std::string_view name, int index);

/// tool_name_label() in the active backend's noun: what a tool chooser shows
/// for a toolhead ("Tool 1", or "Tool 0" when lanes count from 0, or its
/// configured name). The G-code name is tool_label().
std::string active_tool_name_label(std::string_view name, int index);

/**
 * @brief How much of a tool's identity a label spells.
 *
 * Klipper and every slicer count tools from T0, while the machine is labeled
 * from 1 unless the user numbers positions from zero. A generated name gets
 * both when there is room, so neither number reads as the other's mistake; a
 * narrow box gets the number alone in the printer's own numbering, so a
 * machine labeled from 1 never shows a lone "T0" beside "Tool 1" elsewhere.
 */
enum class ToolLabelForm {
    Full,  ///< "Tool 1 (T0)": the physical label with the G-code name it answers to
    Short, ///< "1", or "T0" in Gcode style: the number alone in the printer's numbering
    Code,  ///< "T0": the G-code name alone, the second half of a two-part label
};

/// The forms a caller fitting one label tries, most informative first. Code is
/// not among them: alone it is Short in Gcode style and the other numbering in Physical.
inline constexpr ToolLabelForm kToolLabelForms[] = {ToolLabelForm::Full, ToolLabelForm::Short};

/**
 * @brief The label for the tool at @p index in @p form.
 *
 * Full is tool_name_label() beside the G-code name: "Tool 1 (T0)" for a
 * generated name, "Left (T0)" for a configured one. Where the two halves are
 * the same text (a generated name in Gcode style) Full is the G-code name once,
 * "T0", and when positions count from zero a generated name's two numbers
 * agree, so Full is "Tool 0" alone. Short is tool_number_text() ("1", or "T0"
 * in Gcode style), configured name or not: a narrow row of cells counts every
 * head one way, and a configured name belongs to the wide label. Code is the
 * G-code name alone ("T0"), configured name or not.
 *
 * @param noun what the printer calls a tool (active_tool_noun()): "Toolhead 1 (T0)" on a U1
 * @return empty when @p index is negative
 */
std::string tool_label_in_form(LaneNoun noun, ToolNumberStyle style, std::string_view name,
                               int index, ToolLabelForm form);

/**
 * @brief A head by its extruder: "E5", in the display numbering
 *        (lane_number()), as the filament path names it.
 * @return empty when @p index is negative
 */
std::string extruder_label(int index);

/**
 * @brief The tool_*_label() family for a head (helix::head_identity()): the
 *        one place a head's label is spelled.
 *
 * A head with a name is labeled as the tool of that name would be. A head
 * without one (tool numbers name lanes) has no G-code name, so it goes by its
 * extruder and never a T number: in Gcode style every form is extruder_label()
 * ("E5"); in Physical style the badge, number, Short and Code are its number
 * ("6"), the name label "Tool 6", and Full "Tool 6 (E6)" as "Tool 1 (T0)" reads.
 *
 * @return empty when the head's index is negative
 */
std::string head_number_text(ToolNumberStyle style, const HeadIdentity& head);
std::string head_badge_label(ToolNumberStyle style, const HeadIdentity& head);
std::string head_name_label(LaneNoun noun, ToolNumberStyle style, const HeadIdentity& head);
std::string head_label_in_form(LaneNoun noun, ToolNumberStyle style, const HeadIdentity& head,
                               ToolLabelForm form);

/**
 * @brief The badge on a toolhead glyph in the AMS tray and the overview.
 *
 * ToolLabelForm::Short, except a head with no G-code name (a lane rig's, known
 * by its extruder): that one is its extruder_label() ("E2") in either style.
 * The same tray numbers its lanes 1..N, so a bare number under a lane rig's
 * toolhead would read as a lane.
 *
 * @return empty when the head's index is negative
 */
std::string head_toolhead_badge_label(ToolNumberStyle style, const HeadIdentity& head);

/**
 * @brief A tool that draws from a lane into the one head every tool shares.
 *
 * Behind a hub (a CFS, an ACE, a Box Turtle feeding one extruder) a tool is
 * not a thing on the machine; it is the slicer's name for a lane. Full names
 * the lane beside the G-code name, "Slot 1 (T0)" or "1A (T0)", so a remapped
 * tool reads "Slot 3 (T0)". Short and Code are the G-code name alone: the
 * slicer's name is the only number such a tool has.
 *
 * @param lane what the lane is called (active_lane_label())
 * @param tool 0-based G-code tool
 * @return empty when @p lane is empty or @p tool is negative
 */
std::string fed_lane_tool_label(std::string_view lane, int tool, ToolLabelForm form);

/**
 * @brief The most informative form @p fits accepts.
 *
 * Callers measure differently (a pill grid, a list row), so each supplies its
 * own fit test and this owns the preference order. Every caller labels all its
 * tools in one form, so a row of pills never mixes "Tool 1 (T0)" with "T1".
 *
 * @return the first form in kToolLabelForms that @p fits accepts, else Short:
 *         a label has to say something, and Short is the shortest
 */
ToolLabelForm pick_tool_label_form(const std::function<bool(ToolLabelForm)>& fits);

/**
 * @brief Choose the number the first position shows.
 *
 * Off by default: positions count from 1. On, they count from 0, matching
 * Happy Hare gates and the T0 a tool is called in G-code. Atomic because
 * backend threads format lane labels too. SettingsManager is the only caller
 * in the app.
 */
void set_lane_numbering_from_zero(bool from_zero);

/// @brief Whether positions currently count from 0.
bool lane_numbering_from_zero();

/**
 * @brief Convert a filament or tool position's storage index to the number a user sees.
 *
 * The one place the numbering base is decided. Every display path routes
 * through this so a missing conversion is a call that is not here, rather than
 * one correct expression among many hand-written ones.
 *
 * Never send this to firmware or compare it with firmware text: it follows a
 * user preference. A number greater than 0 does not mean "valid" either, since
 * 0 is a real position when counting from zero; test for negative.
 *
 * @param index 0-based storage index
 * @return the display number, or -1 when @p index is negative
 */
int lane_number(int index);

/**
 * @brief The 1-based ordinal of something that is not a position: a unit, a
 *        toolchange in a sequence, a printed object.
 *
 * Unaffected by set_lane_numbering_from_zero(): "Unit 1" and "toolchange 3 / 12"
 * are counts, and firmware unit names are spelled from 1.
 *
 * @param index 0-based index
 * @return 1-based ordinal, or -1 when @p index is negative
 */
int display_ordinal(int index);

/// @brief lane_number() as text, or empty when @p index is negative.
std::string lane_number_text(int index);

/**
 * @brief Whether per-lane tool badges tell the user anything the lane numbers do not.
 *
 * When every tool feeds the lane of its own index (T0 into lane 1, T1 into
 * lane 2, ...) a tool badge only repeats the lane number beside it. Badges
 * earn their place once a tool feeds a different lane, or names no lane this
 * system has.
 *
 * @param tool_to_slot tool_to_slot[tool] = global slot index, negative = unmapped
 * @param slot_count   number of slots in the system
 * @return false only for a non-empty identity map; an empty map proves nothing
 */
bool tool_badges_add_information(const std::vector<int>& tool_to_slot, int slot_count);

/// @brief The translated word for @p noun ("Slot", "Lane", "Gate", "Tool").
std::string noun_text(LaneNoun noun);

/**
 * @brief The translated plural for @p noun ("Slots", "Toolheads"), as a header
 *        or a group of positions is named.
 *
 * One fixed nominative plural per noun per locale, never derived from a count.
 */
std::string noun_text_plural(LaneNoun noun);

/**
 * @brief The Endless Spool field's name for @p noun: "Backup Slot", "Backup Gate".
 *
 * A whole translated phrase per noun, not "Backup " + noun_text(): the
 * qualifier goes after the noun in most locales and is often compounded into it.
 */
std::string backup_lane_text(LaneNoun noun);

/**
 * @brief A physical position: "Slot 1", "Lane 2", "Tool 4".
 * @return empty when @p index is negative
 */
std::string lane_label(LaneNoun noun, int index);

/**
 * @brief lane_label() for a lane that may be a tool.
 *
 * A position named Tool or Toolhead is the tool itself, so in Gcode style it is
 * the tool's G-code name ("T0"), as the nozzle badge spells it: T<@p tool_number>,
 * the number the tool owns (IOwnToolNumbers), or T<@p index>
 * where it owns none. Every other lane, and every lane in Physical style, is
 * lane_label().
 *
 * @return empty when @p index is negative
 */
std::string tool_lane_label(LaneNoun noun, ToolNumberStyle style, int index, int tool_number = -1);

/**
 * @brief tool_lane_label() scoped to its unit when @p unit_display_name names one.
 *
 * lane_label(noun, unit_display_name, index) for a lane that may be a tool.
 */
std::string tool_lane_label(LaneNoun noun, ToolNumberStyle style,
                            std::string_view unit_display_name, int index, int tool_number = -1);

/**
 * @brief tool_lane_label()'s number alone, for a chip: "T0" for a tool in Gcode
 *        style, else lane_number_text().
 *
 * @return empty when @p index is negative
 */
std::string tool_lane_number_text(LaneNoun noun, ToolNumberStyle style, int index,
                                  int tool_number = -1);

/**
 * @brief The refusal a Clear Spool shows when the lane feeds the active print.
 *
 * One sentence for both surfaces that can raise it (the context menu's
 * disabled-button hint and the dispatch's toast), so the wording cannot fork
 * between the affordance and the refusal. Names the position in the backend's
 * own word, like every other sentence that points a user at a lane.
 */
std::string clear_spool_blocked_hint(LaneNoun noun, int index);

/**
 * @brief A position label scoped inside its named unit: "<unit> · <body>".
 *
 * The one composition behind every unit-qualified position ("Turtle 1 ·
 * Slot 2", a fed lane's upstream caption "ACE 2 · 3"), so the separator and
 * spacing cannot drift between them. An empty unit degrades to the body
 * alone, the single-unit form.
 */
/// A unit's name as the screens show it: display_name over name, underscores
/// as spaces, and "Unit N" when it has neither.
std::string unit_display_name(const helix::AmsUnit& unit, int unit_index);

std::string unit_scoped_label(std::string_view unit_display_name, std::string_view body);

/**
 * @brief A physical position inside a named unit: "Turtle 1 · Slot 2".
 *
 * @p unit_display_name is user-configured (an AFC unit name) and is not
 * translated. An empty unit degrades to the single-unit form.
 * @return empty when @p index is negative
 */
std::string lane_label(LaneNoun noun, std::string_view unit_display_name, int index);

/**
 * @brief A span of physical positions: "Slots 1-4", "Lanes 1-8".
 *
 * The plural noun with an inclusive range, ordered low to high. Every
 * locale spells the plural as one fixed word, so the header never agrees with
 * either number.
 *
 * A one-position span is spelled as one position ("Slot 3"), not as a range
 * against itself.
 *
 * @return empty when either index is negative or when @p last_index precedes
 *         @p first_index, since neither describes a span
 */
std::string lane_range_label(LaneNoun noun, int first_index, int last_index);

/**
 * @brief The noun for the printer currently connected.
 *
 * Resolved in one place so no widget derives it for itself. The nozzle badge
 * exists on machines with no AMS backend at all, which is why this falls back
 * rather than requiring a backend.
 *
 * @return the active AMS backend's lane_noun(), else LaneNoun::Slot
 */
LaneNoun active_lane_noun();

/**
 * @brief What the connected printer calls the lane at @p slot.
 *
 * The active backend's own lane name when its hardware prints one ("1A" on a
 * CFS), else lane_label() under active_lane_noun() ("Slot 3").
 *
 * @param slot global index of the lane
 * @return empty when @p slot is negative and the backend has no name for it
 */
std::string active_lane_label(int slot);

/**
 * @brief What @p backend calls the lane at @p slot.
 *
 * Its lane_name() when it has one ("1A" on a CFS), else lane_label() under
 * helix::lane_noun_for() @p slot. For a surface shown for one backend rather than
 * the active one.
 */
std::string backend_lane_label(const AmsBackend& backend, int slot);

/// How upstream_lane_caption() spells the lane it names.
enum class UpstreamLaneForm {
    Caption, ///< Unit and 1-based position, "ACE 2 · 3": a fed lane's column caption
    Label,   ///< Unit and the position's own label, "MMU 2 Slot 3": a header naming the source
};

/**
 * @brief The lane whose spool feeds @p slot, named by its unit and position.
 *
 * Built from helix::upstream_slot(): empty when the lane's spool is its own,
 * when it has no backend answer, or when the upstream lane is not one @p info
 * shows. The position counts from 1 inside its unit.
 */
[[nodiscard]] std::string upstream_lane_caption(const helix::AmsSystemInfo& info,
                                                const AmsBackend& backend, int slot,
                                                UpstreamLaneForm form = UpstreamLaneForm::Caption);

/**
 * @brief The noun for the printing end of the currently connected printer.
 *
 * Distinct from active_lane_noun(): most backends use the same noun for where
 * filament enters and where it prints, but a backend whose hardware uses two
 * different words (Snapmaker U1: "Feeder" vs "Toolhead") needs both answered
 * separately. Anything labeling a tool/nozzle/toolhead position - not a
 * filament lane - calls this one.
 *
 * @return the active AMS backend's tool_noun(), else LaneNoun::Tool
 */
LaneNoun active_tool_noun();

/**
 * @brief The style a setting and a backend's answer settle on.
 *
 * Auto takes the backend's @p backend_hint; Physical and Gcode force themselves.
 */
ToolNumberStyle resolve_tool_number_style(ToolNumberStyleSetting setting,
                                          ToolNumberStyle backend_hint);

/**
 * @brief The tool number style of the currently connected printer.
 *
 * The per-printer setting resolved against the active AMS backend's
 * tool_number_style(); Physical with no backend.
 */
ToolNumberStyle active_tool_number_style();

/**
 * @brief The per-printer setting resolved against @p backend_hint.
 *
 * What a backend's own messages spell a tool in (AmsBackend::display_tool_number_style()),
 * so a forced setting reaches them as it reaches the screens. Reads the setting's
 * atomic copy, so any thread may call it.
 */
ToolNumberStyle tool_number_style_with_setting(ToolNumberStyle backend_hint);

/// @brief tool_lane_label() under active_tool_number_style(), with the number the
/// active backend's lane owns: a lane label on a screen.
std::string active_tool_lane_label(LaneNoun noun, int index);

/// @brief What a message calls the place a spool sits: "External Spool" for the
/// external holder (kExternalSpoolSlot), else the lane as active_tool_lane_label()
/// names it under the active backend's noun for @p slot. Never a bare number.
std::string active_place_label(int slot);

/// @brief active_tool_lane_label() with a unit name.
std::string active_tool_lane_label(LaneNoun noun, std::string_view unit_display_name, int index);

/// @brief tool_lane_number_text() as active_tool_lane_label() spells it: a chip's number.
std::string active_tool_lane_number_text(LaneNoun noun, int index);

/// @brief tool_badge_label() under active_tool_number_style(): the nozzle badge text.
std::string active_tool_badge_label(std::string_view name, int index);

/**
 * @brief tool_label_in_form() under active_tool_noun() and active_tool_number_style():
 *        what every surface naming a tool of the connected printer shows
 *        ("Toolhead 3 (T2)" on a U1).
 */
std::string active_tool_label(std::string_view name, int index, ToolLabelForm form);

/// head_name_label(), head_label_in_form() and head_badge_label() under
/// active_tool_noun() and active_tool_number_style(): what every surface
/// naming a head of the connected printer shows.
std::string active_head_name_label(const HeadIdentity& head);
std::string active_head_label(const HeadIdentity& head, ToolLabelForm form);
std::string active_head_badge_label(const HeadIdentity& head);

/**
 * @brief active_head_label() and active_head_name_label() of the head tool
 *        @p tool prints through (ToolState::head_identity_for_tool()).
 *
 * For a surface that knows a head by its G-code tool. A tool the tool list
 * does not hold yet is named as a tool (active_tool_label()).
 *
 * @return empty when @p tool is negative
 */
std::string active_head_label_for_tool(int tool, ToolLabelForm form);
std::string active_head_name_label_for_tool(int tool);

/**
 * @brief active_head_name_label() of the head @p backend calls @p head, found
 *        by that head's extruder (ToolState::head_identity_for_extruder()).
 *
 * A backend numbers heads its own way: a tool changer's head N is its
 * physical tool N, which ASSIGN_TOOL can give another tool's number. The
 * extruder is what the backend and the tool list agree on: a slot that feeds
 * @p head and names its extruder (SlotInfo::extruder_name), else the extruder
 * whose slot (AmsBackend::slot_for_extruder()) feeds it. A head with neither,
 * or whose extruder several docked heads share, is named as tool @p head
 * (active_head_name_label_for_tool()): those backends' heads are their tools.
 *
 * @return empty when @p head is negative
 */
std::string active_backend_head_name_label(const AmsBackend& backend, int head);

/// active_backend_head_name_label() of the head @p slot feeds
/// (AmsBackend::head_for_slot()); empty when it feeds none.
std::string active_slot_head_name_label(const AmsBackend& backend, int slot);

/**
 * @brief active_head_label() in @p form of the head @p slot feeds, found as
 *        active_slot_head_badge_label() finds it, from the @p info snapshot.
 *
 * In Full a head reads "Tool 2 (T1)", or "Tool 2" alone where its G-code name
 * is the number it shows (tool_label_in_form()). A slot whose head cannot be
 * told is labeled as its mapped tool's head, else as tool @p slot's.
 *
 * @return empty when @p slot is negative
 */
std::string active_slot_head_label(const AmsBackend& backend, const AmsSystemInfo& info, int slot,
                                   ToolLabelForm form);

/**
 * @brief The badge on the toolhead @p slot feeds (head_toolhead_badge_label()),
 *        found as active_backend_head_name_label() finds the head ("1" on a
 *        Creator 5, "T0" in Gcode style, "E2" on a lane rig).
 *
 * A slot whose head cannot be told is badged as its mapped tool's head, else
 * as tool @p slot's (active_toolhead_badge_label_for_tool()). Reads the slots from
 * @p info, the snapshot the caller already holds, never the backend again.
 *
 * @return empty when @p slot is negative
 */
std::string active_slot_head_badge_label(const AmsBackend& backend, const AmsSystemInfo& info,
                                         int slot);

/// The Klipper extruder of the head @p slot feeds, found as active_slot_head_badge_label()
/// finds that head: the backend's head where its extruder tells it apart, else the extruder of
/// the slot's mapped tool (or tool @p slot's). Empty when none is known or @p slot is negative.
std::string active_slot_head_extruder(const AmsBackend& backend, const AmsSystemInfo& info,
                                      int slot);

/// The badge on @p backend's head @p head, as active_slot_head_badge_label()
/// badges the slots that feed it: what the load and unload pickers name a head
/// by. A head whose extruder cannot tell it apart is badged as tool @p head.
/// @return empty when @p head is negative
std::string active_backend_head_badge_label(const AmsBackend& backend, const AmsSystemInfo& info,
                                            int head);

/**
 * @brief The badge on the toolhead that prints through @p extruder
 *        (head_toolhead_badge_label()): as the tool list names that head, else
 *        as a head known only by its extruder ("E2").
 *
 * @return empty when @p extruder is not a Klipper extruder name
 */
std::string active_extruder_head_badge_label(std::string_view extruder);

/// head_toolhead_badge_label() of the head tool @p tool prints through; a tool
/// the tool list does not hold yet is badged as a tool (active_tool_label(), Short).
std::string active_toolhead_badge_label_for_tool(int tool);

} // namespace helix::ui
