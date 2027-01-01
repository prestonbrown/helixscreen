// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Where a printer's spools live, as the spool panel sees it: a Spoolman server, or the local
// spool registry of a printer that has none (lane-status-spec SPEC.md 6.2). The panel, its
// menu and its edit modal ask a source what it can do and call it; none of them knows which
// kind they hold.

#include "spool_tag_providers.h"
#include "spoolman_types.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace helix {

/// What a source can do. A screen shows an item its source cannot do no more than it shows
/// one for a printer without the hardware.
struct SpoolSourceCaps {
    /// Vendors and filaments can be created: the add wizard and Spoolman's catalog search.
    bool catalog = false;
    /// A spool can be made the printer's active spool, or the one the next lane loads.
    bool active_spool = false;
    /// A spool can be copied.
    bool duplicate = false;
    /// A spool carries a price.
    bool price = false;
    /// A label can be printed for a spool.
    bool labels = false;
    /// The source has a server with settings of its own and a web UI that restores archived
    /// spools.
    bool server = false;
    /// A spool can be made from its fields alone: material, color, brand, weights.
    bool create = false;
};

/// The capabilities of a source that does everything.
[[nodiscard]] constexpr SpoolSourceCaps full_spool_source_caps() {
    SpoolSourceCaps caps;
    caps.catalog = true;
    caps.active_spool = true;
    caps.duplicate = true;
    caps.price = true;
    caps.labels = true;
    caps.server = true;
    return caps;
}

/// Every spool of a source, with the active one.
struct SpoolListing {
    std::vector<SpoolInfo> spools;
    /// The active spool's id, -1 for none.
    int active_id = -1;
    /// The catalog product each spool names, by its place in spools; only the lane history
    /// fills it.
    std::vector<std::string> catalog_ids;
};

class ISpoolSource {
  public:
    using Done = std::function<void()>;
    /// @p message is the reason, for the log; the screen shows its own wording.
    using Fail = std::function<void(const std::string& message)>;
    using ListDone = std::function<void(SpoolListing)>;
    /// The spool as the source now holds it, with its id.
    using CreateDone = std::function<void(const SpoolInfo& created)>;

    virtual ~ISpoolSource() = default;

    [[nodiscard]] virtual const SpoolSourceCaps& caps() const = 0;

    /// Read every spool that is not archived. Callbacks may run on any thread.
    virtual void list(ListDone ok, Fail fail) = 0;
    /// The currency prices are in, "" for none.
    virtual void currency(std::function<void(const std::string&)> ok) {
        ok("");
    }
    /// Save what differs between @p original and @p edited. Callbacks may run on any thread.
    virtual void edit(const SpoolInfo& original, const SpoolInfo& edited, Done ok, Fail fail) = 0;
    /// Make a spool from @p draft: material, color, vendor, filament name, the full weight
    /// (`initial_weight_g`), the empty spool's weight and what is left. Only a source whose
    /// caps().create is set takes this; any other fails.
    virtual void create(const SpoolInfo& draft, CreateDone ok, Fail fail) {
        (void)draft;
        (void)ok;
        fail("This source cannot add spools by hand");
    }
    virtual void archive(int spool_id, Done ok, Fail fail) = 0;
    virtual void remove(int spool_id, Done ok, Fail fail) = 0;

    /// Run @p on_change on the main thread when the source learns the spools changed
    /// elsewhere (a lane tap, another screen). One listener; an empty function removes it.
    virtual void set_on_change(std::function<void()> on_change) {
        (void)on_change;
    }
};

enum class SpoolSourceKind { None, Spoolman, Registry };

/// The source a printer's spools come from: Spoolman when the printer has it, else the
/// registry once its owner lets this screen edit it, else none.
[[nodiscard]] constexpr SpoolSourceKind select_spool_source(bool printer_has_spoolman,
                                                            spool_tags::RegistryState registry) {
    if (printer_has_spoolman) {
        return SpoolSourceKind::Spoolman;
    }
    return registry == spool_tags::RegistryState::Active ? SpoolSourceKind::Registry
                                                         : SpoolSourceKind::None;
}

/// The source selected now (spool_tags::spool_source_kind()), nullptr for none.
[[nodiscard]] std::shared_ptr<ISpoolSource> current_spool_source();

} // namespace helix
