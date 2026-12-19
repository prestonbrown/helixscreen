// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "lane_source_store.h"
#include "spool_change.h"
#include "spoolman_slot_saver.h"

#include <deque>
#include <functional>
#include <map>
#include <memory>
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

    /// A change for @p slot_index is running or waiting, or its spool is moving away.
    [[nodiscard]] bool busy(int slot_index) const;

    /// The printer is going away: settle everything as not saved. The messages wait for
    /// show_abandoned(), since the screen they would show on is going too.
    void abandon_all();
    /// Show what abandon_all() kept, on the screen that is up now.
    void show_abandoned();

  private:
    struct Run;
    struct Lane {
        std::deque<SpoolChange> waiting;
        std::shared_ptr<Run> run; ///< the change under way
        /// Its spool is moving to another place, whose change clears this lane: its own
        /// changes wait.
        bool gives_spool = false;
    };

    void start_next(int slot_index);
    /// False, with @p run settled, when the lane no longer holds the spool the user saw.
    bool link_still_as_seen(const std::shared_ptr<Run>& run);
    void patch_details(const std::shared_ptr<Run>& run);
    void write_record(const std::shared_ptr<Run>& run);
    void save_to_spoolman(const std::shared_ptr<Run>& run, SpoolmanSlotSaver::LinkIntent intent);
    void spoolman_answered(const std::shared_ptr<Run>& run, const SaveResult& result);
    void patch_details_after_record(const std::shared_ptr<Run>& run);
#if !defined(HELIX_PLATFORM_ESP32)
    void edit_registry_record(const std::shared_ptr<Run>& run);
    void create_registry_record(const std::shared_ptr<Run>& run);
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
    /// Hand @p report to the editor that confirmed @p change, else show it.
    void tell(const SpoolChange& change, const SpoolSaveReport& report);

    std::map<int, Lane> lanes_;
    std::vector<std::string> abandoned_;
    helix::AsyncLifetimeGuard lifetime_;
};

/// What a lane write that did not stick tells the user.
[[nodiscard]] std::string not_saved_message(helix::ams::PendingOutcome outcome,
                                            const std::string& reason);

/// Ask whether a linked spool whose filament changed is updated or unlinked. Exactly one of
/// the three runs, editor open or not. @p registry words it for the printer's own registry.
bool ask_different_filament(bool registry, std::function<void()> on_update,
                            std::function<void()> on_unlink, std::function<void()> on_dismiss);

} // namespace helix::ui
