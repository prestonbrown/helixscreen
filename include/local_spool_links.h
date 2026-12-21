// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Keeps the lanes and the printer's own spool registry agreeing about which spool is where:
// a lane linked to a registry spool shows that spool's record, the registry's owner hears of
// each link a person makes or drops, and a lane whose firmware cannot hold the link gets it
// back from the registry's lane map. Main thread only.

#include "ams_state.h"
#include "linked_spool.h"
#include "spool_source_registry.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace helix {

class LocalSpoolLinks {
  public:
    /// What the next session with the same printer starts from.
    struct Unsettled {
        /// Links and unlinks the owner has yet to hear of, by lane; nullopt for no spool.
        std::map<std::string, std::optional<int>> tells;
        /// The lane map as last acted on.
        std::map<std::string, int> map_seen;
    };

    /// @p send reaches the registry; @p source holds its list; @p active says whether the
    /// registry is this printer's spool tracker now. While it is not, links stay as they are
    /// and nothing is sent.
    /// @p unsettled is what the session before it with this printer left.
    LocalSpoolLinks(RegistrySpoolSource::Send send, std::shared_ptr<RegistrySpoolSource> source,
                    std::function<bool()> active, Unsettled unsettled = {});
    ~LocalSpoolLinks();
    LocalSpoolLinks(const LocalSpoolLinks&) = delete;
    LocalSpoolLinks& operator=(const LocalSpoolLinks&) = delete;

    /// Bring every lane in line with the list held. Runs after each list read and on tick().
    void sync();
    /// The session's timer: lanes whose records arrived after the list, and a list whose
    /// first read failed.
    void tick();

    /// Registry spool @p id as a lane is linked to it, read fresh; the held copy when the
    /// read fails, nullopt when neither has a spool that is not archived.
    void read_spool(int id, std::function<void(std::optional<SpoolInfo>)> done);

    /// Whether any lane (the external spool too) is linked to a registry spool.
    [[nodiscard]] bool holds_local_spool() const;
    /// Link each lane still linked to a registry spool (the key) to the Spoolman spool it
    /// became (the value). A lane a person has since linked to a Spoolman spool, or cleared,
    /// holds no registry spool and stays as it is.
    void repoint(const std::map<int, int>& to_spoolman);

    [[nodiscard]] Unsettled unsettled() const;

  private:
    /// What the owner has yet to hear about one lane.
    struct Tell {
        std::optional<int> spool; ///< the registry spool in it, nullopt for none
        bool in_flight = false;
        /// The list revision it was last refused at; it is sent again once that moves.
        std::optional<std::optional<int>> refused_at;
        /// Heard: the list read (RegistrySpoolSource::reads_done()) that shows it.
        std::optional<std::uint64_t> settles_at;
    };

    /// A lane's link and how much of the registry had been asked for when it was first seen.
    struct Seen {
        int spool = 0;
        /// RegistrySpoolSource::reads_sent() then: a read with a higher number was sent
        /// with the link in place, and only such a read can say its spool is gone.
        std::uint64_t reads_sent = 0;
        /// The list held lacks the spool and was asked for too early to say so.
        bool doubted = false;
    };

    void on_lane_edit(int slot_index, const SlotInfo& before, const SlotInfo& after,
                      SlotEditOrigin origin);
    void tell(int slot_index, std::optional<int> spool);
    void send_tell(const std::string& lane);
    void send_tells();
    /// Write @p weight_g, typed on a lane, to the record of the spool in it.
    /// A weight the registry does not take is said on screen when a person set it.
    void write_weight(int spool, float weight_g, bool by_user);
    /// Take links from the registry's lane map, on a backend whose firmware holds the lanes'
    /// records and has no field for a registry spool.
    void adopt_lane_map();
    /// Show the record of the spool @p slot_index is linked to, or drop a link to a spool
    /// the registry no longer has.
    void follow(int slot_index);
    /// Leave @p spool in no lane but @p kept.
    void keep_in_one_lane(int spool, int kept);
    /// Slot @p slot_index holds @p spool, nullptr for no registry spool.
    Seen* see(int slot_index, int spool);
    /// Commit @p after to @p slot_index as the registry's doing. A link change the backend
    /// refuses for good is asked of it once.
    bool commit(int slot_index, const SlotInfo& before, const SlotInfo& after);
    /// What @p slot_index (kBypassSlotIndex: the external spool) holds; nullopt for nothing.
    [[nodiscard]] std::optional<SlotInfo> lane(int slot_index) const;
    /// The slot the owner calls @p name; nullopt when no lane has that name.
    [[nodiscard]] std::optional<int> slot_named(const std::string& name) const;

    RegistrySpoolSource::Send send_;
    std::shared_ptr<RegistrySpoolSource> source_;
    std::function<bool()> active_;
    std::map<std::string, Tell> tells_;
    /// The spool the registry's lane map gave each lane when it was last acted on, 0 for
    /// none. Only a change from it moves a link, so a lane another screen just edited is not
    /// put back.
    std::map<std::string, int> map_seen_;
    std::map<int, Seen> seen_;
    /// The link change (from, to) each slot's backend last refused for good.
    std::map<int, std::pair<LinkedSpool, LinkedSpool>> refused_;
    bool syncing_ = false;
    /// A list was read during a pass, which may have judged by the one before it.
    bool sync_again_ = false;
    /// Ends with this object, so an answer that lands after it does nothing.
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

/// The name the registry's owner knows @p slot_index by: the tag reader's name for the lane,
/// else the `lane_name` its record carries.
[[nodiscard]] std::string registry_lane_name(int slot_index);

/// A printer's session starts, after attach_registry_source(); calls go through @p send. It
/// takes up what the session before it left unsettled.
void attach_local_spool_links(RegistrySpoolSource::Send send);
/// The session ends. What the owner had yet to hear waits for the next session.
void detach_local_spool_links();
/// The next session is another printer's: nothing of the last one carries over.
void forget_local_spool_links();
void tick_local_spool_links();
/// Whether this build and session can link a lane to a registry spool.
[[nodiscard]] bool links_registry_spools();
/// LocalSpoolLinks::holds_local_spool() on the session's links; false with none.
[[nodiscard]] bool lanes_hold_local_spools();
/// LocalSpoolLinks::repoint() on the session's links.
void repoint_exported_lanes(const std::map<int, int>& to_spoolman);
/// LocalSpoolLinks::read_spool() on the session's links; @p done gets nullopt with none.
void read_registry_spool(int id, std::function<void(std::optional<SpoolInfo>)> done);

} // namespace helix
