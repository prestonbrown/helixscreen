// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The screen side of a spool tag source (helix::spool_tags): folds its status, holds the
// prompt lease while this instance is the one that should draw the picker, and carries a
// person's pick to whoever applies it. Main thread only; RPC answers come back through
// the update queue.

#include "spool_source.h"
#include "spool_tag_providers.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace helix::spool_tags {

/// Kept from a session to the next: the lease lasts kLeaseS and is renewed every kRenewS,
/// so a screen that dies lets the source's own prompt back within kLeaseS.
inline constexpr int kLeaseS = 300;
inline constexpr int kRenewS = 240;
/// The soonest a lease the source dropped (a Klipper restart) is claimed again.
inline constexpr int kReclaimS = 5;
/// How long "Scan tag for this slot" waits for a tag.
inline constexpr int kArmS = 60;

/// One tag read, told apart from the next: a new read, or the same read gaining a spool.
[[nodiscard]] std::string scan_key(const ScanState& state);

class SpoolTagController {
  public:
    /// Sends one JSON-RPC call; exactly one of @p ok and @p fail runs, on the main thread.
    using Rpc = std::function<void(const std::string& method, const nlohmann::json& params,
                                   std::function<void(const nlohmann::json&)> ok,
                                   std::function<void(const std::string& message)> fail)>;
    /// Applies @p scan to backend slot @p slot_index on this screen, then calls @p done
    /// with the spool it linked (nullopt for none), or does not call it when it failed.
    using Applier =
        std::function<void(int slot_index, const Scan& scan,
                           std::function<void(std::optional<lane_tags::SpoolRef>)> done)>;
    /// The name the source's spool registry knows backend slot @p slot_index by.
    using LaneNamer = std::function<std::string(int slot_index)>;
    /// Seconds on a monotonic clock.
    using Clock = std::function<double()>;

    explicit SpoolTagController(Clock clock);

    /// A printer's session starts. With @p registry_lane this screen can link a lane to a
    /// spool of the source's own registry: while that registry is active, a pick for a tag
    /// with no spool makes one first, and the applier gets the scan with its spool's ref.
    /// Without it such refs are ignored.
    void attach(Rpc rpc, Applier apply, LaneNamer registry_lane = nullptr);
    /// Whether this instance draws the picker unprompted (the Sender role); off until told.
    void set_may_lease(bool may_lease);
    /// The session ends: the lease is given back, and nothing is sent after.
    void detach();

    /// Fold one status frame. Returns true when it named the source.
    bool update_from_status(const nlohmann::json& status);
    /// Renew the lease when it is due; the app calls it on a timer.
    void tick();
    /// The person's "pick the lane on this screen" setting.
    void set_lease_wanted(bool wanted);

    [[nodiscard]] const ScanState& state() const {
        return state_;
    }
    /// A source this build talks to is on the printer.
    [[nodiscard]] bool available() const {
        return attached_ && active(state_);
    }
    /// The source sets pressure advance for the spools it reads (its PA override is on).
    [[nodiscard]] bool owns_pressure_advance() const {
        return available() && state_.pa_override;
    }
    /// This screen does the job of the source whose Klipper object is @p object.
    [[nodiscard]] bool handled_natively(std::string_view object) const {
        return attached_ && handles_object(state_, object);
    }
    /// A scan waits and this screen holds the prompt: it draws the picker.
    [[nodiscard]] bool draws_picker() const;

    /// The person picked backend slot @p slot_index, whose lane the tag reader calls
    /// @p lane. Returns false when no scan is waiting.
    bool pick(int slot_index, const std::string& lane);
    /// The source applies the waiting scan to its slot @p source_slot (a printer with no
    /// filament system here, where the source's own slots are the rows).
    bool assign_source_slot(int source_slot);
    /// The next tag read within kArmS goes to backend slot @p slot_index without a picker.
    void arm(int slot_index, const std::string& lane);
    void disarm();
    [[nodiscard]] bool armed() const;
    /// A pick went out for the scan waiting now: nothing should offer it again.
    [[nodiscard]] bool picked() const;
    /// The scan last assigned to backend slot @p slot_index this session, on this screen
    /// or by the source; nullopt for a slot no scan went to.
    [[nodiscard]] std::optional<Scan> assigned_scan(int slot_index) const;
    void cancel();
    void create_spool();
    void rescan(std::optional<int> source_slot = std::nullopt);

    /// Send @p call with @p params to the source. Exactly one of @p ok and @p fail runs, on
    /// the main thread, and neither once the session has ended; @p fail runs at once when
    /// there is no source to send to.
    void request(Call call, nlohmann::json params, std::function<void(const nlohmann::json&)> ok,
                 std::function<void(const std::string& message)> fail);

    /// Runs after every change a surface shows (state, lease, availability).
    void set_on_change(std::function<void()> on_change) {
        on_change_ = std::move(on_change);
    }

  private:
    bool wants_lease() const;
    /// This screen puts the source's own registry spools on lanes now.
    bool links_registry_spools() const;
    /// Put @p scan, its registry spool settled, where the pick goes.
    void place(int slot_index, const std::string& lane, Scan scan);
    /// The applier's answer for @p slot_index: the lane holds @p scan, linked to @p spool.
    void placed(int slot_index, Scan scan, const std::optional<lane_tags::SpoolRef>& spool);
    void take_armed_scan();
    void sync_lease();
    void send_lease(int seconds);
    void send(Call call, nlohmann::json params,
              std::function<void(const nlohmann::json&)> ok = nullptr,
              std::function<void(const std::string&)> fail = nullptr);
    void changed();

    Clock clock_;
    Rpc rpc_;
    Applier apply_;
    LaneNamer registry_lane_;
    ScanState state_;
    bool attached_ = false;
    bool may_lease_ = false;
    bool lease_wanted_ = true;
    /// The lease this screen last claimed is live as far as it knows.
    bool holding_ = false;
    double claimed_at_ = 0.0;
    /// Ends with the session, so an answer from an earlier one does nothing.
    std::shared_ptr<int> session_;
    struct Armed {
        int slot_index;
        std::string lane;
        double until;
        /// The scan waiting when it was armed, which it never takes.
        std::string stale_key;
    };
    std::optional<Armed> armed_;
    std::string picked_key_;
    std::unordered_map<int, Scan> assigned_;
    std::function<void()> on_change_;
};

/// The app's one controller, on a steady clock.
[[nodiscard]] SpoolTagController& controller();

/// Where this printer's spools live now: Spoolman, the local registry or nowhere.
[[nodiscard]] SpoolSourceKind spool_source_kind();

} // namespace helix::spool_tags
