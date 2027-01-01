// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"
#include "linked_spool.h"
#include "spoolman_types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: SpoolChange holds the More fields' patch by value

namespace helix {
class IMoonrakerAPI;
struct MissingFilamentFields;
} // namespace helix

namespace helix::ui {

/// What a confirmed change does to the lane and to its spool link. Always stated by the
/// screen that confirmed it, never worked out from two spool ids being equal or zero.
enum class SpoolOp {
    Edit,           ///< the same spool, described differently
    Unlink,         ///< the same filament, no longer tied to its spool
    Take,           ///< a tracked spool goes in: `wanted` names it
    Untracked,      ///< a spool no tracker knows goes in
    CreateSpoolman, ///< `wanted` becomes a new Spoolman spool, which goes in
    CreateRegistry, ///< `wanted` becomes a new registry spool, which goes in
    Clear,          ///< the spool comes out
};

struct SpoolSaveReport;

/// The place a move took a spool from, a lane or the external spool, and what it held then.
struct MovedFrom {
    int slot = -1;
    SlotInfo held;
    std::string name; ///< the place's name on screen
};

/**
 * @brief One change the user confirmed in the spool editor, whole.
 *
 * Filled when the user confirms and never after from the screen: SpoolSaveQueue carries it to
 * the trackers and the lane, whether or not the editor is still open.
 */
struct SpoolChange {
    // Where
    int slot_index = -1;    ///< a lane, kExternalSpoolSlot, or a target no lane holds
    std::string lane_label; ///< names the lane in a message
    /// AmsState::backend_generation() at the confirm: another one means another printer.
    std::uint64_t backend_generation = 0;
    IMoonrakerAPI* api = nullptr;
    /// What a target holds now; unset for a lane and the external spool, which are read directly.
    std::function<SlotInfo()> read_target;
    /// Writes the result where it belongs (the editor's opener supplied it). False when that
    /// place is gone and nothing was written. Unset for a target that holds nothing.
    std::function<bool(const SlotInfo&)> commit;
    /// Puts a target back as it was before the last commit.
    std::function<void()> undo_target;

    // What the user saw and what they want
    SlotInfo seen;   ///< the lane as it read when the form was filled; its link is the one compared
    SlotInfo base;   ///< what the form showed: `wanted` minus `base` is what the user changed
    SlotInfo wanted; ///< the form as confirmed
    SpoolOp op = SpoolOp::Edit;
    /// A Clear's spool, archived in its tracker once the lane has let go of it.
    LinkedSpool archive;
    /// The spool's own record, on a lane whose firmware identity contradicts it: the record is
    /// then edited from its own values, so the lane's never reach it.
    std::optional<SpoolInfo> contradicting_record;
    /// The user answered "Different filament?" with "update the spool".
    bool update_record = false;

    /// For an add: the spool an earlier try added for this same draft without the lane taking
    /// it. It goes in, corrected, in place of another new one.
    LinkedSpool already_added;

    // The spool record's own fields (price, location, lot, notes)
    nlohmann::json details_patch;
    /// The fields changed but Spoolman is away: they are not written, and the report says so.
    bool details_held_back = false;

    /// A spool going in from My Spools: once it is in, the lane's history takes it and a
    /// toast names it and offers Undo, whether or not the editor is still open.
    bool announce = false;
    std::optional<SpoolInfo> listed; ///< the picked spool's record, for its label
    /// The user asked for a label: it prints once the change is saved.
    bool print_label = false;

    std::vector<uint32_t> picked_colors; ///< join the recents once the change is saved
    /// The Spoolman filament record whose color chip the user picked, 0 for none.
    int chosen_filament_id = 0;
    /// The name and density a new Spoolman filament takes from a picked database entry,
    /// empty and 0 for the ones derived from the slot.
    std::string record_name;
    float record_density = 0;
    /// Shows the outcome in the editor that confirmed the change. False when that editor is
    /// gone or has nothing left to show it on; the queue then tells the user itself.
    std::function<bool(const SpoolSaveReport&)> on_settled;
};

/// How one change ended.
struct SpoolSaveReport {
    bool saved = false;
    /// The change never started: one ahead of it on the same lane failed.
    bool dropped = false;
    /// Another change for this lane is still waiting to run.
    bool more_waiting = false;
    bool other_spool = false;       ///< the lane holds another spool than the user saw
    bool declined = false;          ///< the user turned the save down at a question it asked
    bool details_held_back = false; ///< saved, but the More fields were not written
    bool details_saved = false;     ///< the record took the More fields
    bool record_edited = false;     ///< the linked spool's record was rewritten
    LinkedSpool created;            ///< a spool this change added to a tracker
    /// What to tell the user: why it was not saved, or what a save left out.
    std::string message;
    SlotInfo base;   ///< what the change was made over, as it ran
    SlotInfo wanted; ///< the change as written, with any id it was given
    SlotInfo lane;   ///< the lane as it reads now
};

namespace spool_change {

/// What the place a change names holds now: the target's own read, the external spool's store
/// or the backend's lane. nullopt when there is nothing to read.
[[nodiscard]] std::optional<SlotInfo> read_place(int slot_index,
                                                 const std::function<SlotInfo()>& read_target);

/// Whether two reads of one lane hold different contents: another spool, or filament used
/// since (weights within a tenth of a gram are one reading).
[[nodiscard]] bool contents_differ(const SlotInfo& a, const SlotInfo& b);

/// Whether @p a and @p b are one spool with, at most, a different amount left on it.
[[nodiscard]] bool only_weight_differs(const SlotInfo& a, const SlotInfo& b);

/// Whether two adds describe one spool. Its weight does not count: filament is used, and the
/// size corrected, between two tries.
[[nodiscard]] bool adds_same_spool(const SlotInfo& a, const SlotInfo& b);

/// Whether @p a and @p b describe the same filament: material, brand and color agree.
[[nodiscard]] bool same_description(const SlotInfo& a, const SlotInfo& b);

/// Whether @p a and @p b are the same filament in the same place, whatever is left of it: both
/// hold something or neither does, and material, brand and color agree.
[[nodiscard]] bool same_filament(const SlotInfo& a, const SlotInfo& b);

/// Whether the place @p change was made for, which now reads @p now, still holds the spool the
/// user saw. A link says so by itself. Without one the filament has to match (for an Edit,
/// loaded or not), except for a spool going in, which replaces whatever is there.
[[nodiscard]] bool still_holds(const SpoolChange& change, const SlotInfo& now);

/// @p onto with every field the user edits (identity, color, temperatures, weights, K) that
/// @p edited changed from @p base. Never the link.
[[nodiscard]] SlotInfo rebase_edits(const SlotInfo& base, const SlotInfo& edited, SlotInfo onto);

/// Move a change that waited onto the lane the change before it settled on.
void follow(SpoolChange& change, const SlotInfo& settled);

/// What @p change writes to a lane that now reads @p now: the whole form while the lane is as
/// the user saw it or another spool goes in, else only the edited fields.
[[nodiscard]] SlotInfo lane_write(const SpoolChange& change, const SlotInfo& now);

/// The two sides of an edit as the spool's record sees them.
struct RecordEdit {
    SlotInfo from;
    SlotInfo to;
};
[[nodiscard]] RecordEdit record_edit(const SpoolChange& change);

/// Whether saving @p to over @p from would put another filament's identity on a linked spool.
[[nodiscard]] bool needs_identity_confirmation(const SlotInfo& from, const SlotInfo& to);

/// Whether @p change must ask "Different filament?" before anything is written.
[[nodiscard]] bool must_ask_identity(const SpoolChange& change, bool spoolman_available);

/// Whether @p change moves the brand or material of a Spoolman spool while Spoolman is away.
[[nodiscard]] bool identity_locked(const SpoolChange& change, bool spoolman_available);

/// The lane other than @p except holding the spool @p link names, or -1.
[[nodiscard]] int lane_holding_spool(const LinkedSpool& link, int except);

/// The first field a Spoolman filament needs and the form does not carry, as a sentence.
[[nodiscard]] std::string missing_filament_message(const helix::MissingFilamentFields& missing);

} // namespace spool_change
} // namespace helix::ui
