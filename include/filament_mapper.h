// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "display_numbering.h"
#include "external_spool_slot.h"
#include "filament_variants.h"
#include "firmware_routing.h"
#include "tool_mapping_origin.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace helix {

/// Unique identifier for an AMS slot across backends
using SlotKey = std::pair<int, int>; ///< (slot_index, backend_index)

/// Information about a G-code tool's expected filament
struct GcodeToolInfo {
    int tool_index;       ///< G-code tool number (0-based)
    uint32_t color_rgb;   ///< Expected color (0xRRGGBB)
    std::string material; ///< Expected material type ("PLA", "PETG", etc.)

    /// False when no source could say what color this tool prints in, and
    /// color_rgb is only a neutral stand-in. Not the same as "the slicer chose
    /// grey": Moonraker omits filament_colors entirely for some slicers (every
    /// OrcaSlicer file on a K2 Plus), and the palette is then backfilled from
    /// the G-code footer or the parsed file. Until one of those lands, a tool
    /// has no known color at all.
    ///
    /// Consumers must not treat an unknown color as a claim about the file:
    /// compute_defaults() skips its color-match priority (matching a stand-in
    /// against real lane colors picks a lane for no reason), and the mapping
    /// pill draws the dot as unknown rather than painting a solid grey the user
    /// would read as the file's color. Defaulted true and kept last so existing
    /// aggregate initialisers stay valid.
    bool color_known = true;
};

/// Information about an available AMS slot.
/// This is an intentional abstraction boundary — callers convert from
/// ams_types.h SlotInfo to keep FilamentMapper free of LVGL dependency.
struct AvailableSlot {
    int slot_index;           ///< Global slot index (unique within backend, used for mapping)
    int backend_index;        ///< Which AMS backend (0 = primary)
    uint32_t color_rgb;       ///< Loaded filament color (0xRRGGBB)
    std::string material;     ///< Loaded material type
    bool is_empty;            ///< True if slot has no filament
    int current_tool_mapping; ///< What tool this slot is currently mapped to (-1 = none)
    int unit_index = 0;       ///< Unit index within the backend
    int local_slot_index = 0; ///< Slot index within its unit (for display labels)
    /// Unit name for display (empty = single-unit backend).
    /// Default-initialised: an aggregate initializer that stops short of a
    /// member with no default warns under -Wmissing-field-initializers, and
    /// there are 200-odd such call sites in the mapper tests alone. The default
    /// equals what aggregate initialisation gives the member anyway.
    std::string unit_display_name = {};
    /// Comma-separated hex codes for multi-color spools (companion to color_rgb;
    /// empty = single-color). Mirrors SlotInfo::multi_color_hexes. Kept last so
    /// existing positional aggregate initializers stay valid.
    std::string multi_color_hexes = {};

    /// Remaining filament on this lane in grams, or -1 when unknown.
    /// Mirrors SlotInfo's sentinel: -1 means NO OPINION, never zero. Only a
    /// Spoolman-linked or hand-weighed lane has a figure at all, so an unlinked
    /// bay legitimately has none and must never be warned about.
    /// Kept last for the same reason multi_color_hexes is - positional
    /// aggregate initializers in the tests stay valid.
    float remaining_weight_g = -1.0f;

    /// The loaded filament's surface finish, from its names (SlotInfo::finish()).
    /// Kept late for the same reason multi_color_hexes is.
    helix::FilamentFinish finish = helix::FilamentFinish::None;

    /// SlotInfo::translucent: a clear or see-through filament. Defaulted for
    /// the aggregate initializers.
    bool translucent = false;

    /// The word this slot's backend uses for one position. Defaulted so the
    /// ~200 aggregate initializers in the mapper tests stay valid.
    helix::ui::LaneNoun noun = helix::ui::LaneNoun::Slot;

    /// SlotInfo::material_required: the printer will not print from this slot
    /// until its material is set. Defaulted for the aggregate initializers.
    bool material_required = false;

    /// An empty slot that keeps the identity of the spool taken out of it
    /// (classify_lane() == LaneState::Ghosted, the rule the unit's drawing uses): shown as
    /// that spool, dimmed. Defaulted for the aggregate initializers.
    bool ghost = false;

    /// Why this slot's presence cannot be judged: the unit's link refusal
    /// (unit_link_refusal()'s user_msg) while it does not answer, else empty.
    /// Defaulted for the aggregate initializers.
    std::string unavailable_reason = {};

    /// Unique key for this slot across all backends
    SlotKey key() const {
        return {slot_index, backend_index};
    }

    /// The external spool, offered beside the lanes when the backend's
    /// pre-print map can reach it. Never a seed's choice: only a pick names it.
    [[nodiscard]] bool is_external_spool() const {
        return slot_index == helix::ui::kExternalSpoolSlot;
    }
};

/// Whether @p slot names where a tool prints from: a lane index, or the
/// external spool (helix::ui::kExternalSpoolSlot). Every other negative value
/// means no source resolved.
[[nodiscard]] inline bool slot_names_source(int slot) {
    return slot >= 0 || slot == helix::ui::kExternalSpoolSlot;
}

/// What is wrong with pairing one tool with one lane.
///
/// Produced by FilamentMapper::classify_mismatches() and adopted whole, so a
/// seeding path cannot pick up one warning and quietly miss the other.
/// Hand-written copies of the material rule drift apart the moment a second
/// flag is added beside it.
struct MismatchFlags {
    bool material_mismatch = false;
    bool color_mismatch = false;
};

/// Result of mapping a single tool
struct ToolMapping {
    int tool_index = -1;            ///< G-code tool number
    int mapped_slot = -1;           ///< AMS slot index (-1 = auto/unmapped)
    int mapped_backend = -1;        ///< Backend index (-1 = auto/primary)
    bool material_mismatch = false; ///< True if slot material != expected material
    bool is_auto = false;           ///< True if using "auto" (no explicit mapping)

    /// Adopt a classified pairing's warnings. Both flags or neither.
    void set_mismatches(const MismatchFlags& flags) {
        material_mismatch = flags.material_mismatch;
        color_mismatch = flags.color_mismatch;
    }

    enum class MatchReason {
        FIRMWARE_MAPPING, ///< Matched via current firmware tool-to-slot mapping
        COLOR_MATCH,      ///< Matched by closest color
        AUTO,             ///< No explicit mapping, let firmware decide
        /// No colour matched and the routed lane was empty or taken, so the
        /// seed settled on some other free loaded lane. A guess, not a match:
        /// it is carried out only where every seeded lane is
        /// (helix::printer::remap_carries_out_seed()), never written to a
        /// printer's mapping table.
        FREE_LANE_FALLBACK,
    };
    MatchReason reason = MatchReason::AUTO;

    /// True when the lane will print in a colour the file did not ask for.
    ///
    /// NOTHING READS THIS TODAY. The chip's surround derives the same answer at
    /// render time from the lane it just resolved, deliberately: a verdict stored
    /// here outlives the lane it judged, because refresh_slot_data() replaces the
    /// slot vector while a user's pick stays where it is. So this field is
    /// written for symmetry with material_mismatch and nothing else - the pair is
    /// adopted or not as a unit, which is what makes "take material, forget
    /// colour" unexpressible at a call site (see set_mismatches()).
    ///
    /// Whoever folds preflight_validator.cpp's near-twin onto classify_mismatches()
    /// will want it. Until then, do not add a consumer that reads it instead of
    /// classifying: that is the staleness above, reintroduced.
    ///
    /// Advisory either way, and deliberately NOT part of the card's warning
    /// triangle: the stacked chip already shows both colours side by side, so an
    /// alarm there would fire on most prints and devalue the triangle that flags
    /// what the user cannot see.
    ///
    /// Kept last rather than beside material_mismatch for the reason every other
    /// late field in this header is: the tests positionally aggregate-initialise
    /// this struct, and a bool inserted mid-struct silently rebinds them.
    bool color_mismatch = false;

    /// True once the user chose this tool's lane (or Auto) by hand. An entry
    /// left false is the seed's, and follows the printer when its lanes or
    /// tool table change; one set true is kept as chosen.
    bool user_picked = false;

    /// Names a lane: a slot index on its backend. The question for every
    /// route that writes lane numbers (a tool table, a rewritten job, start
    /// macro parameters, a lane's own record).
    [[nodiscard]] bool names_lane() const {
        return mapped_slot >= 0;
    }

    /// Names where the tool prints from: a lane, or the external spool
    /// (helix::ui::kExternalSpoolSlot). The question for every reader that
    /// resolves, shows, checks or sends the pick through a pre-print map.
    [[nodiscard]] bool names_source() const {
        return slot_names_source(mapped_slot);
    }
};

/**
 * @brief The lane a print start sends tool row @p m to, or -1 when it sends the
 *        row nothing and the tool keeps the printer's own routing.
 *
 * A lane the user picked, or auto color matching chose, is sent. Any other seed
 * follows the printer, except an untouched row still on the lane @p pending (a
 * restore not yet delivered) holds for its tool, which is sent back onto that
 * lane. @p rows_name_tools false (a palette that does not number the file's
 * tools) sends nothing. The print start's sender and its shared-lane gate both
 * ask this, so the gate judges exactly the lanes that are sent.
 */
[[nodiscard]] int print_start_lane_sent(const ToolMapping& m, const std::vector<int>& pending,
                                        bool rows_name_tools);

/// Whether a seed may put a tool with no colour match and no usable routed lane
/// on some other free loaded lane (MatchReason::FREE_LANE_FALLBACK). Refused, the
/// tool stays on the lane the firmware routes it to, empty or shared, so
/// preflight judges the lane that will actually print.
enum class FreeLaneGuess {
    Allowed,
    Refused,
};

/// Pure logic class for computing filament-to-tool mappings.
/// No LVGL dependency — takes data in, returns mappings out.
/// All methods are static and thread-safe.
class FilamentMapper {
  public:
    /// Compute default mappings for all tools.
    /// Priority: firmware mapping -> color match -> the lane @p routing sends the
    /// tool to -> any free loaded lane (only when @p guess allows it) -> auto
    static std::vector<ToolMapping> compute_defaults(const std::vector<GcodeToolInfo>& tools,
                                                     const std::vector<AvailableSlot>& slots,
                                                     const FirmwareRouting& routing = {},
                                                     FreeLaneGuess guess = FreeLaneGuess::Allowed);

    /// Replace every entry of @p current the user did not pick with @p seed's
    /// entry for the same tool. True when anything changed.
    static bool follow_seed(std::vector<ToolMapping>& current,
                            const std::vector<ToolMapping>& seed);

    /// Lay every entry of @p picks the user picked over @p current's entry for
    /// the same tool, leaving the rest of @p current as it is.
    static void apply_picks(std::vector<ToolMapping>& current,
                            const std::vector<ToolMapping>& picks);

    /// Record the user's pick for one tool: lane @p slot_index on @p backend_index, or
    /// Auto when @p is_auto. Marks it user_picked, and re-classifies the pairing against
    /// @p slots (a pick of Auto, or of a lane no longer present, leaves no warnings). The
    /// mapping modal's row picker and the FILAMENTS card's chip dropdown both record a
    /// pick through here.
    static void pick_slot(ToolMapping& mapping, const GcodeToolInfo& tool,
                          const std::vector<AvailableSlot>& slots, int slot_index,
                          int backend_index, bool is_auto);

    /// Check if two colors are within matching tolerance.
    /// Uses weighted RGB distance (luminance-weighted) with tolerance of
    /// kColorMatchTolerance (50) units.
    static bool colors_match(uint32_t color_a, uint32_t color_b);

    /// The warnings that apply to pairing @p tool with the lane it resolved to.
    ///
    /// ONE rule for every seeding path. Callers keep their own policy - which
    /// lane to assign, and whether to refuse it - and ask this only what is
    /// wrong with a pairing they have already made. A tool with no resolved
    /// lane never reaches here, which is how "no lane chosen yet" stays out of
    /// the warning set without a guard at each call site.
    ///
    /// Colour is the stricter of the two about what it will claim: it needs the
    /// file to have stated a colour (GcodeToolInfo::color_known) and the lane to
    /// hold filament, because an empty lane's reported colour is stale and its
    /// own empty marker already names the real problem. It uses colors_match(),
    /// the same predicate auto-matching uses, so a lane the matcher would have
    /// picked never draws a warning.
    static MismatchFlags classify_mismatches(const GcodeToolInfo& tool, const AvailableSlot& slot);

    /// Find the best matching slot for a given color and material.
    /// Skips non-empty slots with incompatible materials.
    /// Returns the matching slot's key, or {-1, -1} if no match within tolerance.
    static SlotKey find_closest_color_slot(uint32_t target_color,
                                           const std::string& target_material,
                                           const std::vector<AvailableSlot>& slots);

    /// Seed each tool to the head the firmware would route it to anyway, i.e.
    /// @p routing.head(tool). A tool whose head is not among @p slots, or which
    /// the routing leaves unmapped, becomes AUTO. Used when auto-color-map is OFF.
    ///
    /// Pairs on the tool's own head, NOT its position in @p tools. The two agree
    /// only for a dense tool set; a sparse one (T0 and T2, no T1) walks the slot
    /// list densely under index pairing and lands T2 on lane 1, which
    /// identity_filtered_remap() then emits as a real remap because it is not
    /// the firmware identity.
    static std::vector<ToolMapping> use_current_assignments(const std::vector<GcodeToolInfo>& tools,
                                                            const std::vector<AvailableSlot>& slots,
                                                            const FirmwareRouting& routing = {});

    /// Find tool indices that have no resolved mapping (auto with no match).
    /// These are the tools that would trigger a color mismatch warning.
    static std::vector<int> find_unresolved_tools(const std::vector<ToolMapping>& mappings);

    /// Resolve the per-tool DISPLAY color: the mapped slot's loaded color_rgb
    /// when the tool is explicitly mapped to an existing slot, else the tool's
    /// slicer color_rgb (or 0x808080 when no tool info). Pure; no LVGL/AMS.
    static std::vector<uint32_t> resolve_display_colors(const std::vector<GcodeToolInfo>& tools,
                                                        const std::vector<ToolMapping>& mappings,
                                                        const std::vector<AvailableSlot>& slots);

    /// Toggle-aware mapping: the single place that turns the auto-color-map
    /// preference into a mapping. When @p auto_color_map is true, firmware
    /// mappings are cleared so they don't pre-empt color/type matches and
    /// compute_defaults runs; otherwise use_current_assignments (each tool on the
    /// lane @p routing sends it to).
    /// This is the hoisted equivalent of FilamentMappingCard's seeding logic,
    /// so the card, the print-file swatch/preflight, and the live render all
    /// resolve the same way. Pure; no LVGL/AMS/Settings dependency (caller
    /// passes the resolved bool).
    static std::vector<ToolMapping>
    effective_mappings(const std::vector<GcodeToolInfo>& tools,
                       const std::vector<AvailableSlot>& slots, bool auto_color_map,
                       const FirmwareRouting& routing = {},
                       FreeLaneGuess guess = FreeLaneGuess::Allowed);

    /// Render convenience: effective_mappings + resolve_display_colors, scattered
    /// into a DENSE vector indexed by logical tool number (size = max
    /// tool_index + 1). Tool numbers not present in @p tools get 0x808080; used
    /// tools with no matched lane keep their slicer color. Ready to hand to
    /// helix::ui::gcode_viewer_set_tool_colors (which is logical-tool-indexed). Returns
    /// empty when @p tools is empty. Pure; no LVGL/AMS.
    static std::vector<uint32_t> effective_tool_colors(const std::vector<GcodeToolInfo>& tools,
                                                       const std::vector<AvailableSlot>& slots,
                                                       bool auto_color_map);

    /// Same DENSE tool-indexed color vector as above, but from an already-resolved
    /// @p mappings vector instead of recomputing from @p auto_color_map. This is
    /// the single color engine both the live render and the print-file preview
    /// share: the render passes auto-computed mappings, the preview passes its
    /// card-aware effective mappings (user edits win on editable backends), and a
    /// fully-default (unmapped) @p mappings yields the plain slicer palette. Pure;
    /// no LVGL/AMS. @p mappings must be parallel to @p tools (same order).
    static std::vector<uint32_t> effective_tool_colors(const std::vector<GcodeToolInfo>& tools,
                                                       const std::vector<ToolMapping>& mappings,
                                                       const std::vector<AvailableSlot>& slots);

    /// Per-tool display colors from the APPLIED ROUTING: color(tool N) is the
    /// color of whatever lane actually prints N.
    ///
    /// The one rule, valid for any tool count. There is deliberately no tool
    /// count in the signature and no palette: a single-tool file and an N-tool
    /// file take the identical path, which is what stops a "just for N=1"
    /// special case growing back. The slicer palette answers a different
    /// question ("what SHOULD this print use") that belongs pre-print, in the
    /// detail view's color/type match, not to a print already underway.
    ///
    /// @param tool_to_head Applied routing, index = logical tool, value =
    ///        physical slot/head, -1 = unknown. Comes from the backend
    ///        (AmsBackend::get_tool_mapping()), which owns where that answer
    ///        lives; an EMPTY vector means the backend has no opinion and this
    ///        returns empty rather than assuming identity.
    /// @param slots Current lane state.
    /// @param origin What stands behind @p tool_to_head. A routing that sends
    ///        every routed tool to one head is read two ways and the numbers
    ///        cannot tell them apart: Unvouched makes it a table nobody chose
    ///        and the slicer palette stands, Deliberate makes it somebody's
    ///        answer and the uniform lane colour is published. Required, so a
    ///        new caller has to state what it knows instead of inheriting a
    ///        default that silently suppresses a real answer.
    /// @return Dense tool-indexed colors, or EMPTY when nothing is knowable —
    ///         including when every resolved color is the neutral default, since
    ///         pushing an all-grey vector would only overwrite the slicer palette
    ///         the renderer already has. Pure; no LVGL/AMS.
    static std::vector<uint32_t> routed_tool_colors(const std::vector<int>& tool_to_head,
                                                    const std::vector<AvailableSlot>& slots,
                                                    helix::printer::ToolMappingOrigin origin);

    /// Which routing to colour by, given what a backend published and what its
    /// physical map says. Named and pure because getting it wrong is silent: an
    /// empty @p published means "no opinion", and substituting the attachment
    /// map there turns that into a confident identity answer that paints every
    /// tool in head-index order.
    ///
    /// @param published Routing the backend published (may be empty).
    /// @param attachment_map AmsSystemInfo::tool_to_slot_map — which slot each
    ///        head physically owns.
    /// @param attachment_is_routing True only for backends whose physical map IS
    ///        the print routing (AFC, Happy Hare, ACE — one path, many lanes).
    ///        False for a tool changer, where each head owns its own filament,
    ///        so attachment says nothing about which head prints a given tool.
    /// @return @p published when non-empty; @p attachment_map when that is the
    ///         routing; otherwise EMPTY, so callers leave the slicer's colours
    ///         alone instead of overwriting them with a guess. Pure; no AMS.
    static std::vector<int> effective_routing(const std::vector<int>& published,
                                              const std::vector<int>& attachment_map,
                                              bool attachment_is_routing);

    /// The remap a REPRINT must send, from the routing the printer last ran a
    /// configured task with.
    ///
    /// A reprint has no detail view, no swatch card and no picker, so nothing on
    /// that path can recompute a colour match — the only thing that knows how the
    /// job was routed is the printer, and only while the task was still
    /// configured (IPrintRouting::last_print_tool_mapping() is that snapshot).
    ///
    /// Named and pure for the same reason effective_routing() is: getting it
    /// wrong is silent. An empty remap flows into build_preprint_gcode(), which
    /// resolves a tool it is not told about to that tool's firmware-default head,
    /// so "we do not know how this job was routed" would be emitted as
    /// SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=n MAP_EXTRUDER=n — actively erasing
    /// the crossover the original print installed.
    ///
    /// @param last_routing Index = logical tool, value = physical head, -1 = the
    ///        parser could not read that entry. EMPTY means the backend never
    ///        observed a configured task, i.e. not known.
    /// @param tools_used   Logical tools the file uses.
    /// @return An explicit head for EVERY used tool — including the ones landing
    ///         on their default head, so the firmware table says exactly what
    ///         this print means. std::nullopt when the routing cannot answer for
    ///         all of them (no table, a -1 entry, a tool past the end): that means
    ///         DO NOT SEND, never identity. An empty @p tools_used answers with an
    ///         empty map, which build_preprint_gcode() turns into no gcode anyway.
    ///         Pure; no AMS.
    static std::optional<std::map<int, int>> reprint_remap(const std::vector<int>& last_routing,
                                                           const std::set<int>& tools_used);

    /// Weighted RGB distance between two colors (luminance-weighted).
    /// Uses standard luminance coefficients: R=0.30, G=0.59, B=0.11.
    static int color_distance(uint32_t a, uint32_t b);

    /// Case-insensitive material comparison
    static bool materials_match(const std::string& a, const std::string& b);

    /// The genuine remaps in @p mappings, keyed tool -> physical head.
    ///
    /// Identity mappings are omitted: the firmware already routes a tool to
    /// @p routing.head(tool), so emitting them would be noise. Entries with no
    /// source (ToolMapping::names_source() false) are skipped; a pick of the
    /// external spool is kept, as helix::ui::kExternalSpoolSlot. Entries on a
    /// backend other than the primary (mapped_backend > 0) are skipped too:
    /// @p routing and the slot numbers sent are the primary backend's.
    ///
    /// @p routing MUST be the same map the seed used, or a lane-per-tool
    /// identity reads as a genuine remap and gets emitted.
    ///
    /// Single source of truth for PrintSelectDetailView::get_effective_remap()
    /// and the preprint-gcode builders.
    static std::map<int, int> identity_filtered_remap(const std::vector<ToolMapping>& mappings,
                                                      const FirmwareRouting& routing = {});

    /// Format a slot label: "Turtle 1 · Slot 2: PLA" or "Slot 2: PLA"
    static std::string format_slot_label(const AvailableSlot& slot);

    /// The name of @p slot alone: "Turtle 1 · Slot 2", "Slot 2", or
    /// "External Spool".
    static std::string slot_name(const AvailableSlot& slot);

    /// The external spool's name, for a pick of helix::ui::kExternalSpoolSlot
    /// whose AvailableSlot is gone.
    static std::string external_spool_name();

    /// The lane number to print on a mapped chip, 1-based, or -1 when the tool
    /// is unmapped or points at a lane that is no longer present.
    ///
    /// Colour alone does not identify a lane: two bays loaded with the same
    /// filament render the same swatch, and the chip then says which colour
    /// will be used without saying which spool it comes from. The number is
    /// what disambiguates them.
    ///
    /// Reports the display number for `local_slot_index` - the lane's position
    /// within its own unit - to agree with format_slot_label() and the AMS slot
    /// badges. On a multi-unit setup the global index would name a lane the
    /// hardware does not, calling the second unit's first bay "Slot 5".
    static int mapped_lane_display_number(const ToolMapping& mapping,
                                          const std::vector<AvailableSlot>& slots);

    /// Resolve a mapping to the AvailableSlot it points at, or nullptr.
    /// nullptr covers all three "no lane to name" cases: an explicit "auto"
    /// (the firmware picks at print time), an unmapped tool, and a mapping that
    /// outlived its lane (unit unplugged between the mapping and the render).
    /// The returned pointer aliases `slots` and is invalidated by any mutation
    /// of that vector.
    [[nodiscard]] static const AvailableSlot*
    resolve_mapped_slot(const ToolMapping& mapping, const std::vector<AvailableSlot>& slots);

    /// The lane @p mapping prints from: resolve_mapped_slot() for a pick, and for
    /// Auto the lane @p routing sends the tool to on the primary backend, whose
    /// routing it is. nullptr when that lane is not among @p slots. Aliases
    /// @p slots like resolve_mapped_slot().
    [[nodiscard]] static const AvailableSlot*
    resolve_printing_slot(const ToolMapping& mapping, const std::vector<AvailableSlot>& slots,
                          const FirmwareRouting& routing);

    static constexpr int kColorMatchTolerance = 50;
};

} // namespace helix
