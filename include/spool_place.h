// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"
#include "spool_change.h"
#include "spool_form.h"
#include "spoolman_types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace helix {
class IMoonrakerAPI;
} // namespace helix

/**
 * @file spool_place.h
 * @brief Where a spool can be put, and the one way a chosen spool gets there
 *
 * A place is a lane, the external spool or a target no lane holds. A spool chosen for one (a
 * tracked spool, or a filament from the lane history) goes through SpoolSaveQueue, which moves
 * it off the lane that held it, records the history and offers Undo. Stateless and main thread
 * only; it needs no screen.
 */

namespace helix::ui {

/// The slot index of a spool no lane holds, such as a dryer place.
inline constexpr int kSpoolTargetSlot = -3;

/// Where a spool goes: the slot it names (a lane or an external spool), what that place holds
/// now, where a save goes and what Undo puts back. A place no lane holds offers no Clear, and
/// choosing a spool another lane holds leaves that lane as it is; one with no commit holds
/// nothing, and a spool made in the editor goes to its source alone.
struct SpoolPlace {
    int slot_index = -1;
    std::string label;
    std::function<SlotInfo()> read;              ///< unset: a lane or the external spool
    std::function<bool(const SlotInfo&)> commit; ///< false: the place is gone
    /// Puts the place back as it was before the last commit, which may have held something a
    /// SlotInfo cannot say (a link to a lane).
    std::function<void()> undo;
};

/// Lane @p slot of the filament system, written through AmsState::commit_slot_edit().
[[nodiscard]] SpoolPlace lane_place(int slot);
/// The external spool, written through AmsState::commit_external_spool_edit().
[[nodiscard]] SpoolPlace external_place();

/// What @p place holds: @p known when the caller has it, else what reads now.
[[nodiscard]] SlotInfo read_spool_place(const SpoolPlace& place,
                                        const std::optional<SlotInfo>& known = std::nullopt);

/// A change for @p place with where it goes filled in, and nothing of what it does.
[[nodiscard]] SpoolChange change_for_place(const SpoolPlace& place, IMoonrakerAPI* api,
                                           std::uint64_t backend_generation);

/// A spool chosen from a list: a tracked one, or (no id) a filament from the lane history.
struct SpoolPick {
    SpoolInfo spool;
    std::string catalog_id; ///< the catalog product a history entry names, "" for none
};

/// @p where, completed to put @p pick over the spool @p drafted was read from. @p catalog
/// supplies a history entry's product temperatures; null leaves the material's own.
[[nodiscard]] SpoolChange pick_change(SpoolChange where, SpoolForm drafted, const SpoolPick& pick,
                                      const printer::FilamentCatalog* catalog);

/// Whether a running job draws from @p lane, which then keeps its spool.
[[nodiscard]] bool lane_feeds_print(int lane);

/// Where the spool @p link names sits, other than @p except: a lane, else
/// kExternalSpoolSlot; -1 when neither holds it.
[[nodiscard]] int spool_holder(const LinkedSpool& link, int except);

/// Whether a running job draws from @p holder, a lane or kExternalSpoolSlot.
[[nodiscard]] bool holder_feeds_print(int holder);

/// Why @p spool cannot go in @p place now, translated; "" when it can.
[[nodiscard]] std::string spool_place_refusal(const SpoolPlace& place, const SpoolInfo& spool);

/// Put @p pick in @p place with no editor open. False, with nothing changed, while a change
/// for the place is still saving, when the place already holds that spool (the external spool
/// then tells Moonraker again that it is the active one), or when
/// spool_place_refusal() gives a reason (told by a toast). A later refusal or failure is told
/// by the queue's toast.
bool assign_spool(const SpoolPlace& place, const SpoolPick& pick, IMoonrakerAPI* api,
                  const printer::FilamentCatalog* catalog);

} // namespace helix::ui
