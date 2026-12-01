// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class AmsBackend;
struct AmsSystemInfo;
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
enum class LaneNoun {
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

/**
 * @brief Whether @p name is the generated G-code identity, not a configured one.
 *
 * A Klipper tool carries either a name its owner chose ("Left", "Right") or the
 * "T<n>" form tool_label() produces when none was configured. Only the
 * generated form may be replaced by a display number; a chosen name is what
 * the machine is physically labeled with and is shown verbatim.
 */
bool is_generated_tool_name(std::string_view name);

/**
 * @brief What the tool at @p index is called on the machine.
 *
 * A configured name ("Left") is the machine's physical label and is returned
 * verbatim; a generated "T<n>" name gets the physical position ("Tool 1").
 * Neither carries the G-code name: tool_label_in_form() adds that.
 *
 * @param noun what the printer calls a tool (active_tool_noun()): "Toolhead 1" on a U1
 * @return empty when @p index is negative
 */
std::string tool_name_label(LaneNoun noun, std::string_view name, int index);

/// tool_name_label() in the active backend's noun: what a tool chooser shows
/// for a toolhead ("Tool 1", or "Tool 0" when lanes count from 0, or its
/// configured name). The G-code name is tool_label().
std::string active_tool_name_label(std::string_view name, int index);

/// A toolhead's number as the screen counts it ("1", or "0" when lanes count
/// from 0), or the name its owner gave it: the short form beside a nozzle.
std::string tool_number_or_name(std::string_view name, int index);

/**
 * @brief How much of a tool's identity a label spells.
 *
 * Klipper and every slicer count tools from T0, while the machine is labeled
 * from 1 unless the user numbers positions from zero. A generated name gets
 * both when there is room, so neither number reads as the other's mistake; a
 * narrow box gets the number alone as the screen counts it, so a head never
 * reads "T0" in one place and "Tool 1" in another.
 */
enum class ToolLabelForm {
    Full,  ///< "Tool 1 (T0)": the physical label with the G-code name it answers to
    Short, ///< "1": the number alone, as the screen counts it
    Code,  ///< "T0": the G-code name alone, the second half of a two-part label
};

/// The forms a caller fitting one label tries, most informative first. Code is
/// not among them: alone it counts a head differently from every other label.
inline constexpr ToolLabelForm kToolLabelForms[] = {ToolLabelForm::Full, ToolLabelForm::Short};

/**
 * @brief The label for the tool at @p index in @p form.
 *
 * Full is tool_name_label() beside the G-code name: "Tool 1 (T0)" for a
 * generated name, "Left (T0)" for a configured one. When positions count from
 * zero a generated name's two numbers agree, so Full is "Tool 0" alone. Short
 * is the number ("1"), configured name or not: a narrow row of cells counts
 * every head one way, and a configured name belongs to the wide label. Code is
 * the G-code name alone ("T0"), configured name or not.
 *
 * @param noun what the printer calls a tool (active_tool_noun()): "Toolhead 1 (T0)" on a U1
 * @return empty when @p index is negative
 */
std::string tool_label_in_form(LaneNoun noun, std::string_view name, int index, ToolLabelForm form);

/**
 * @brief A head by its extruder: "E5", in the display numbering
 *        (lane_number()), as the filament path names it.
 * @return empty when @p index is negative
 */
std::string extruder_label(int index);

/**
 * @brief tool_name_label(), tool_label_in_form() and tool_number_or_name() for
 *        a head (helix::head_identity()): the one place a head's label is
 *        spelled.
 *
 * A head with a name is labeled as the tool of that name would be. A head
 * without one (tool numbers name lanes) has no G-code name, so it goes by its
 * extruder and never a T number: Short, Code, the name label and the number are
 * its number ("6", "Tool 6"), and Full is "Tool 6 (E6)" as "Tool 1 (T0)" reads.
 *
 * @return empty when the head's index is negative
 */
std::string head_name_label(LaneNoun noun, const HeadIdentity& head);
std::string head_label_in_form(LaneNoun noun, const HeadIdentity& head, ToolLabelForm form);

/**
 * @brief The badge on a toolhead glyph in the AMS tray and the overview.
 *
 * ToolLabelForm::Short, except a head with no G-code name (a lane rig's, known
 * by its extruder): that one is its extruder_label() ("E2"). The same tray
 * numbers its lanes 1..N, so a bare number under a lane rig's toolhead would
 * read as a lane.
 *
 * @return empty when the head's index is negative
 */
std::string head_toolhead_badge_label(const HeadIdentity& head);
std::string head_number_or_name(const HeadIdentity& head);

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
 * @brief How many positions a unit has: "4 slots", "8 lanes".
 *
 * One fixed translated form per noun, never a count spliced into a plural
 * word. Russian numerals take three forms (1 слот / 2-4 слота / 5+ слотов) and
 * a card header is not the place to decide between them, so each locale writes
 * the one form it wants to read there.
 *
 * @param count number of positions, shown verbatim
 */
std::string lane_count_label(LaneNoun noun, int count);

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
 * @brief tool_label_in_form() under active_tool_noun(): what every surface
 *        naming a tool of the connected printer shows ("Toolhead 3 (T2)" on a U1).
 */
std::string active_tool_label(std::string_view name, int index, ToolLabelForm form);

/// head_name_label() and head_label_in_form() under active_tool_noun(): what
/// every surface naming a head of the connected printer shows.
std::string active_head_name_label(const HeadIdentity& head);
std::string active_head_label(const HeadIdentity& head, ToolLabelForm form);

/**
 * @brief active_head_name_label() and active_head_label() of the head tool
 *        @p tool prints through (ToolState::head_identity_for_tool()).
 *
 * For a surface that knows a head by its G-code tool. A tool the tool list
 * does not hold yet is named as a tool (active_tool_name_label(),
 * active_tool_label()).
 *
 * @return empty when @p tool is negative
 */
std::string active_head_name_label_for_tool(int tool);
std::string active_head_label_for_tool(int tool, ToolLabelForm form);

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
 * @brief The badge on the toolhead @p slot feeds: its ToolLabelForm::Short,
 *        found as active_backend_head_name_label() finds the head ("1" on a
 *        Creator 5, "E2" on a lane rig).
 *
 * A slot whose head cannot be told is badged as its mapped tool's head, else
 * as tool @p slot's (active_toolhead_badge_label_for_tool()). Reads the slots from
 * @p info, the snapshot the caller already holds, never the backend again.
 *
 * @return empty when @p slot is negative
 */
std::string active_slot_head_badge_label(const AmsBackend& backend, const AmsSystemInfo& info,
                                         int slot);

/**
 * @brief The badge on the toolhead that prints through @p extruder: its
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
