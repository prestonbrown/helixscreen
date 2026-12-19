// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The spool source for a printer without Spoolman: the local spool registry its tag source
// owns (SPEC.md 6.2), read and edited through the source's endpoints. One list is held for
// the printer's session and kept up to date with `since` fetches; every record in it passed
// spool_registry::parse_record().

#include "spool_registry.h"
#include "spool_source.h"

#include <memory>
#include <optional>
#include <vector>

#include "hv/json.hpp"

namespace helix {

/// The `set` of a spool_set call that turns @p original into @p edited: only the fields that
/// differ, nested as in the record. An edited remaining weight is sent as `remaining_weight`
/// for the registry's owner to turn into `used_weight`. Empty when nothing differs.
[[nodiscard]] nlohmann::json registry_edit_fields(const SpoolInfo& original,
                                                  const SpoolInfo& edited);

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
    void archive(int spool_id, Done ok, Fail fail) override;
    void remove(int spool_id, Done ok, Fail fail) override;
    void set_on_change(std::function<void()> on_change) override;

    /// The registry's `meta.revision` as the tag source last published it. A change while a
    /// listener is set fetches what changed.
    void revision_changed(std::optional<int> revision);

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
    bool fetching_ = false;
    std::optional<int> published_revision_;
    /// Ends with this object, so a reply that lands after it does nothing.
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

/// A printer's session starts: the registry source talks through @p send.
void attach_registry_source(RegistrySpoolSource::Send send);
/// The session ends or the printer switches: the held list is dropped.
void detach_registry_source();
/// The tag source's state changed.
void registry_state_changed(const spool_tags::ScanState& state);
/// The session's registry source, nullptr between sessions.
[[nodiscard]] std::shared_ptr<RegistrySpoolSource> registry_spool_source();

} // namespace helix
