// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The copy of a printer's local spools into Spoolman (lane-status-spec SPEC.md 6.1 "Export
// to Spoolman"). It is offered while the registry's state is `spoolman` and spools remain
// that were not copied; the registry's owner does the copy and publishes its progress, this
// screen starts it, shows it, and points each lane at the Spoolman spool its local one became,
// whoever started the copy and however far it got. Main thread only.

#include "json_fwd.h"
#include "spool_source_registry.h"
#include "spool_tag_providers.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace helix {

/// What the Spoolman settings screen shows for the copy.
struct LocalSpoolExportView {
    enum class Phase {
        Hidden,  ///< nothing to offer
        Offer,   ///< spools remain; a person may start the copy
        Running, ///< the owner is copying
        Done,    ///< this screen's copy finished
        Failed,  ///< this screen's copy stopped
    };
    Phase phase = Phase::Hidden;
    /// Spools not copied yet, for the offer.
    int pending = 0;
    int done = 0;
    int total = 0;
    /// The owner's words for a failure, already cleaned.
    std::string message;

    bool operator==(const LocalSpoolExportView& o) const {
        return phase == o.phase && pending == o.pending && done == o.done && total == o.total &&
               message == o.message;
    }
};

/// What to show: nothing unless the registry's state is `spoolman`; a copy the owner is
/// running always; the end of a copy this screen started; else an offer while @p pending
/// (nullopt before the list was read) is above 0.
[[nodiscard]] LocalSpoolExportView
local_spool_export_view(spool_tags::RegistryState registry, std::optional<int> pending,
                        const std::optional<spool_tags::RegistryExport>& copy, bool started_here);

class LocalSpoolExport {
  public:
    /// @p lanes_hold_local says whether any lane is linked to a local spool; @p repoint gives
    /// lanes still linked to a local spool (the key) the Spoolman spool it became (the value).
    /// The registry is read through @p send alone: it is readable in the Spoolman state,
    /// where no spool source is selected.
    LocalSpoolExport(RegistrySpoolSource::Send send, std::function<bool()> lanes_hold_local,
                     std::function<void(const std::map<int, int>&)> repoint);
    ~LocalSpoolExport();
    LocalSpoolExport(const LocalSpoolExport&) = delete;
    LocalSpoolExport& operator=(const LocalSpoolExport&) = delete;

    /// The tag source's state changed.
    void state_changed(const spool_tags::ScanState& state);
    /// The session's timer: a read that failed goes again, and lanes the last one could not
    /// repoint (their records not loaded, or the lane refused) are tried again without one.
    void tick();
    [[nodiscard]] const LocalSpoolExportView& view() const {
        return view_;
    }
    /// Runs after the view changed.
    void set_on_change(std::function<void()> on_change);

    /// Ask the owner to copy every spool not copied. @p refused runs with the owner's words
    /// when it will not.
    void start(std::function<void(const std::string& message)> refused);

  private:
    void refresh_view();
    /// Read every record, archived ones too: the spools left to copy, and the Spoolman spool
    /// each copied one became.
    void read();
    void read_answered(const nlohmann::json& reply);
    /// Point the lanes still on a copied spool at the Spoolman spool it became.
    void repoint_lanes();

    RegistrySpoolSource::Send send_;
    std::function<bool()> lanes_hold_local_;
    std::function<void(const std::map<int, int>&)> repoint_;
    std::function<void()> on_change_;
    LocalSpoolExportView view_;
    spool_tags::RegistryState registry_ = spool_tags::RegistryState::Off;
    std::optional<spool_tags::RegistryExport> copy_;
    std::optional<int> revision_;
    std::optional<int> pending_;
    bool started_here_ = false;
    /// A read is out.
    bool reading_ = false;
    /// The registry changed since the last read that answered was sent.
    bool read_owed_ = false;
    /// The Spoolman spool each copied one became, as last read.
    std::map<int, int> became_;
    /// Ends with this object, so a reply that lands after it does nothing.
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

/// A printer's session starts; calls go through @p send.
void attach_local_spool_export(RegistrySpoolSource::Send send);
void detach_local_spool_export();
void tick_local_spool_export();
void local_spool_export_state_changed(const spool_tags::ScanState& state);
/// The view now; Hidden between sessions.
[[nodiscard]] LocalSpoolExportView current_local_spool_export();
/// A person confirmed the copy.
void start_local_spool_export(std::function<void(const std::string& message)> refused);
/// Runs after the view changed; an empty function removes it.
void set_local_spool_export_listener(std::function<void()> on_change);

} // namespace helix
