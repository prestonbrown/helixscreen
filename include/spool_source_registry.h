// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The spool source for a printer without Spoolman: the local spool registry its tag source
// owns (SPEC.md 6.2), read and edited through the source's endpoints. One list is held for
// the printer's session and kept up to date with `since` fetches; every record in it passed
// spool_registry::parse_record().

#include "json_fwd.h"
#include "spool_registry.h"
#include "spool_source.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace helix {

/// The `set` of a spool_set call that turns @p original into @p edited: only the fields that
/// differ (the weights, notes, and the filament's material, vendor, name and color), nested as
/// in the record. An edited remaining weight is sent as `remaining_weight`
/// for the registry's owner to turn into `used_weight`. Empty when nothing differs.
[[nodiscard]] nlohmann::json registry_edit_fields(const SpoolInfo& original,
                                                  const SpoolInfo& edited);

/// The `set` of a spool_set call that makes @p draft a new record: its filament (material,
/// color, vendor, name, weight), the density the material database states and a diameter of
/// 1.75 mm, the weights, and `remaining_weight` when the spool is partly used.
[[nodiscard]] nlohmann::json registry_create_fields(const SpoolInfo& draft);

class RegistrySpoolSource final : public ISpoolSource {
  public:
    using Reply = std::function<void(const nlohmann::json& result)>;
    /// Sends one registry call; exactly one of the callbacks runs, on the main thread.
    using Send = std::function<void(spool_tags::Call call, nlohmann::json params, Reply ok,
                                    std::function<void(const std::string& message)> fail)>;

    explicit RegistrySpoolSource(Send send);
    ~RegistrySpoolSource() override;

    [[nodiscard]] const SpoolSourceCaps& caps() const override;
    void list(ListDone ok, Fail fail) override;
    void edit(const SpoolInfo& original, const SpoolInfo& edited, Done ok, Fail fail) override;
    void create(const SpoolInfo& draft, CreateDone ok, Fail fail) override;
    void archive(int spool_id, Done ok, Fail fail) override;
    void remove(int spool_id, Done ok, Fail fail) override;
    void set_on_change(std::function<void()> on_change) override;

    /// Runs after every list read that succeeded, changed or not, whoever asked for it.
    /// While one is set the list is read as soon as the registry is active and kept current:
    /// it is the session's own listener, beside the view's set_on_change().
    void set_on_read(std::function<void()> on_read);

    /// The registry's `meta.revision` as the tag source last published it. A change while a
    /// listener is set fetches what changed. A published revision only rises while the
    /// registry is the same one, so a lower one means a restored or replaced registry, and
    /// the next read asks for all of it.
    void revision_changed(std::optional<int> revision);

    /// Read what changed. A read already out may predate the change the caller knows of, so
    /// another follows it. Returns the number reads_done() reaches once a read sent from now
    /// on has answered.
    std::uint64_t refresh();
    [[nodiscard]] std::uint64_t reads_done() const {
        return reads_done_;
    }
    /// The number of the last read sent: one sent from now on has a higher number.
    [[nodiscard]] std::uint64_t reads_sent() const {
        return reads_sent_;
    }

    [[nodiscard]] const spool_registry::SpoolList& held() const {
        return list_;
    }

  private:
    struct Waiter {
        ListDone ok;
        Fail fail;
    };

    void fetch();
    void fetched(const nlohmann::json& reply);
    void fetch_failed(const std::string& message);
    /// A call that changed a record answered: the list is out of date.
    void changed_by_call(Done ok);
    [[nodiscard]] SpoolListing snapshot() const;

    Send send_;
    spool_registry::SpoolList list_;
    std::vector<Waiter> waiters_;
    std::function<void()> on_change_;
    std::function<void()> on_read_;
    bool fetching_ = false;
    /// A read is owed once the one out has answered or failed.
    bool fetch_again_ = false;
    std::uint64_t reads_sent_ = 0;
    /// The number of the last read that succeeded.
    std::uint64_t reads_done_ = 0;
    std::optional<int> published_revision_;
    /// The last revision published, kept while the registry is unavailable.
    std::optional<int> last_published_;
    /// The list held is of a registry since replaced: the next read starts over.
    bool start_over_ = false;
    /// Ends with this object, so a reply that lands after it does nothing.
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

/// A printer's session starts: the registry source talks through @p send.
void attach_registry_source(RegistrySpoolSource::Send send);
/// The session ends or the printer switches: the held list is dropped.
void detach_registry_source();
/// The tag source's state changed.
void registry_state_changed(const spool_tags::ScanState& state);
/// Called, while set, each time a session's source first has an active registry to read.
/// One listener, the open spool panel; pass {} to stop.
void set_registry_session_listener(std::function<void()> listener);
/// The session's registry source, nullptr between sessions.
[[nodiscard]] std::shared_ptr<RegistrySpoolSource> registry_spool_source();
/// Spool @p id as the session's source holds it, archived or not; nullopt when it holds none.
[[nodiscard]] std::optional<SpoolInfo> held_registry_spool(int id);

} // namespace helix
