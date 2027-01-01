// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_error.h"
#include "async_lifetime_guard.h"
#include "lane_source_store.h"
#include "spool_change.h"
#include "spoolman_slot_saver.h"

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/**
 * @brief The one path a confirmed spool change takes to its record and its lane.
 *
 * One queue per lane, outliving the editor. A change runs alone:
 *
 *   link still as seen -> More fields -> spool record (edit or create) -> link still as seen
 *   -> lane write -> echo -> clear the lane that held the spool -> settled
 *
 * settle() is the only way out, for a save, a refusal, a timeout, a lost connection and a
 * printer switch. It tells the editor that confirmed the change, or else the user. A change
 * that fails drops the ones waiting behind it, each with its own message.
 *
 * Main thread only; replies from other threads are deferred here.
 */
class SpoolSaveQueue {
  public:
    static SpoolSaveQueue& instance();

    /// Run @p change now, or after the ones already waiting for its lane.
    void submit(SpoolChange change);

    /// Undo of an assignment that took a spool off another lane: @p restore puts the place
    /// @p slot_index back, and once the printer answers, @p from has its spool again.
    void undo_assignment(int slot_index, const std::function<AmsError()>& restore,
                         const MovedFrom& from);

    /// A change for @p slot_index is running or waiting, or its spool is moving away.
    [[nodiscard]] bool busy(int slot_index) const;

    /// The printer is going away: settle everything as not saved. The messages wait for
    /// show_abandoned(), since the screen they would show on is going too.
    void abandon_all();
    /// Show what abandon_all() kept: in the editor still open on a change, else on the screen
    /// that is up now.
    void show_abandoned();

  private:
    struct Run;
    /// A spool this lane asked a tracker for, whose making was never confirmed.
    struct LostAdd {
        SlotInfo wanted;
        nlohmann::json details; ///< the More fields that try sent
        int filament_id = 0;    ///< Spoolman's filament for it; 0 in the registry
        int newest_before = 0;  ///< the newest spool the tracker had when it was asked
    };
    struct Lane {
        std::deque<SpoolChange> waiting;
        std::shared_ptr<Run> run; ///< the change under way
        /// Its spool is moving to another place, whose change clears this lane: its own
        /// changes wait.
        bool gives_spool = false;
        std::optional<LostAdd> lost_add;
    };

    void start_next(int slot_index);
    /// Let the two places of an Undo take changes again.
    void release(int slot_index, int from);
    /// Why the place can no longer take @p run, "" while it holds the spool the user saw.
    std::string other_spool_refusal(const std::shared_ptr<Run>& run);
    /// False, with @p run settled, when the lane no longer holds the spool the user saw.
    bool link_still_as_seen(const std::shared_ptr<Run>& run);
    void patch_details(const std::shared_ptr<Run>& run);
    void write_record(const std::shared_ptr<Run>& run);
    void save_to_spoolman(const std::shared_ptr<Run>& run, SpoolmanSlotSaver::LinkIntent intent);
    /// List the tracker's spools before adding one: an earlier try may have made it already.
    void add_to_spoolman(const std::shared_ptr<Run>& run);
    /// Asks whether the new spool should be one of @p spools that no lane holds, else adds it.
    void offer_existing_or_create(const std::shared_ptr<Run>& run,
                                  const std::vector<SpoolInfo>& spools);
    /// Takes @p spool into the lane in place of the new spool the change would have made.
    void use_existing_spool(const std::shared_ptr<Run>& run, const SpoolInfo& spool);
    /// The spool an earlier, unanswered try of @p run made, if @p spools has it. Also notes the
    /// newest spool there is, for the try that follows.
    [[nodiscard]] std::optional<SpoolInfo> lost_spool(const std::shared_ptr<Run>& run,
                                                      const std::vector<SpoolInfo>& spools);
    void note_lost_add(const Run& run, int filament_id);
    void spoolman_answered(const std::shared_ptr<Run>& run, const SaveResult& result);
    void patch_details_after_record(const std::shared_ptr<Run>& run);
#if !defined(HELIX_PLATFORM_ESP32)
    void edit_registry_record(const std::shared_ptr<Run>& run);
    void create_registry_record(const std::shared_ptr<Run>& run);
    void registry_created(const std::shared_ptr<Run>& run, const SpoolInfo& made);
#endif
    void clear_lane(const std::shared_ptr<Run>& run);
    /// The last steps: the lane still as seen, a spool another lane holds on its way over,
    /// then put_in_lane().
    void write_lane(const std::shared_ptr<Run>& run);
    void put_in_lane(const std::shared_ptr<Run>& run);
    /// A spool another lane holds moves: note that lane and hold its changes. False when the
    /// spool cannot leave it (@p run is settled), and where the firmware refuses one spool on
    /// two lanes: that lane is cleared first, and put_in_lane() follows its echo.
    bool start_move(const std::shared_ptr<Run>& run);
    /// The lane holds the spool: clear the one it came from.
    void finish_move(const std::shared_ptr<Run>& run);
    /// The lane did not take the spool: one that was cleared for it has it again, unless it
    /// holds something else by now. Then @p message.
    void undo_move(const std::shared_ptr<Run>& run, const std::string& message);
    /// A reply for @p run, run on the main thread unless the queue was abandoned meanwhile.
    template <typename F> auto reply(const char* tag, F fn);
    void fail(const std::shared_ptr<Run>& run, const std::string& message);
    void settle(const std::shared_ptr<Run>& run);
    /// What a spool that went in owes besides the lane: its label, the history entry and the
    /// toast with Undo.
    void announce(const Run& run);
    /// Hand @p report to the editor that confirmed @p change, else show it.
    void tell(const SpoolChange& change, const SpoolSaveReport& report);

    std::map<int, Lane> lanes_;
    std::vector<std::pair<SpoolChange, SpoolSaveReport>> abandoned_;
    helix::AsyncLifetimeGuard lifetime_;
};

/// What of a change is saved although its lane did not take it.
enum class SavedPart {
    None,
    Record, ///< the spool's own record was rewritten
    Spool,  ///< the spool was added to its tracker
};

/// What a lane write that did not stick tells the user: what was saved, why the rest was not,
/// and @p suggestion, or "Try again" where nothing but the answer was missing.
[[nodiscard]] std::string not_saved_message(helix::ams::PendingOutcome outcome,
                                            const std::string& reason,
                                            const std::string& suggestion = {},
                                            SavedPart saved = SavedPart::None);

/// Ask whether a linked spool whose filament changed is updated or unlinked. At most one of the
/// three runs, and none once @p owner_token expires. @p registry words it for the printer's own
/// registry. Returns the dialog, or nullptr when it did not show.
lv_obj_t* ask_different_filament(bool registry, std::function<void()> on_update,
                                 std::function<void()> on_unlink, std::function<void()> on_dismiss,
                                 std::optional<helix::LifetimeToken> owner_token);

} // namespace helix::ui
