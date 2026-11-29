// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_tag_pairings.h"

#include "i_moonraker_api.h"
#include "json_utils.h"
#include "moonraker_error.h"
#include "spoolman_tag_uid.h"

#include <spdlog/spdlog.h>

#include <mutex>
#include <utility>

#include "hv/json.hpp"

namespace helix::ams {

namespace {

using json = nlohmann::json;

/// Pairings in Spoolman's tag table: the server holds them, so every printer
/// and tool reading that Spoolman shares them.
class SpoolmanTagTable : public ISpoolTagPairings,
                         public std::enable_shared_from_this<SpoolmanTagTable> {
  public:
    explicit SpoolmanTagTable(IMoonrakerAPI* api) : api_(api) {}

    void lookup(const std::string& uid, LookupCallback on_done) override {
        api_->spoolman().find_spoolman_spool_by_tag(
            uid, /*allow_archived=*/false,
            [on_done](std::optional<int> spool) { on_done(TagPairingLookup{true, spool}); },
            [on_done, uid](const MoonrakerError& err) {
                spdlog::warn("[SpoolTagPairings] Spoolman tag lookup for {} failed: {}", uid,
                             err.message);
                on_done(TagPairingLookup{false, std::nullopt});
            });
    }

    void pair(const std::string& uid, int spool_id, DoneCallback on_done) override {
        // A UID belongs to one spool, and Spoolman refuses a second link, so a
        // tag paired elsewhere (an archived spool included) is unlinked first.
        std::weak_ptr<SpoolmanTagTable> weak = weak_from_this();
        api_->spoolman().find_spoolman_spool_by_tag(
            uid, /*allow_archived=*/true,
            [weak, uid, spool_id, on_done](std::optional<int> holder) {
                const auto self = weak.lock();
                if (!self) {
                    return;
                }
                if (holder == spool_id) {
                    on_done(true, {});
                    return;
                }
                if (!holder) {
                    self->link(uid, spool_id, on_done);
                    return;
                }
                self->api_->spoolman().unlink_spoolman_spool_tag(
                    *holder, uid,
                    [weak, uid, spool_id, on_done]() {
                        if (const auto again = weak.lock()) {
                            again->link(uid, spool_id, on_done);
                        }
                    },
                    [on_done](const MoonrakerError& err) { on_done(false, err.message); });
            },
            [on_done](const MoonrakerError& err) { on_done(false, err.message); });
    }

    void unpair(const std::string& uid, DoneCallback on_done) override {
        std::weak_ptr<SpoolmanTagTable> weak = weak_from_this();
        api_->spoolman().find_spoolman_spool_by_tag(
            uid, /*allow_archived=*/true,
            [weak, uid, on_done](std::optional<int> holder) {
                const auto self = weak.lock();
                if (!self) {
                    return;
                }
                if (!holder) {
                    on_done(true, {});
                    return;
                }
                self->api_->spoolman().unlink_spoolman_spool_tag(
                    *holder, uid, [on_done]() { on_done(true, {}); },
                    [on_done](const MoonrakerError& err) { on_done(false, err.message); });
            },
            [on_done](const MoonrakerError& err) { on_done(false, err.message); });
    }

  private:
    void link(const std::string& uid, int spool_id, const DoneCallback& on_done) {
        api_->spoolman().link_spoolman_spool_tag(
            spool_id, uid, [on_done]() { on_done(true, {}); },
            [on_done](const MoonrakerError& err) { on_done(false, err.message); });
    }

    IMoonrakerAPI* api_;
};

/// Pairings in a HelixScreen namespace of Moonraker's database, for a Spoolman
/// with no tag table. Keyed by the normalized UID, as Spoolman stores it.
class MoonrakerDbPairings : public ISpoolTagPairings {
  public:
    explicit MoonrakerDbPairings(IMoonrakerAPI* api) : api_(api) {}

    void lookup(const std::string& uid, LookupCallback on_done) override {
        api_->database_get_item(
            kSpoolTagPairingNamespace, uid,
            [on_done](const json& value) {
                const int id = value.is_object() ? json_util::safe_int(value, "spool_id", 0) : 0;
                on_done(TagPairingLookup{true, id > 0 ? std::optional<int>(id) : std::nullopt});
            },
            [on_done, uid](const MoonrakerError& err) {
                // A key never written is an answer: the UID is unpaired.
                if (err.is_not_found()) {
                    on_done(TagPairingLookup{true, std::nullopt});
                    return;
                }
                spdlog::warn("[SpoolTagPairings] Pairing of {} not read: {}", uid, err.message);
                on_done(TagPairingLookup{false, std::nullopt});
            });
    }

    void pair(const std::string& uid, int spool_id, DoneCallback on_done) override {
        api_->database_post_item(
            kSpoolTagPairingNamespace, uid, json{{"spool_id", spool_id}},
            [on_done]() { on_done(true, {}); },
            [on_done](const MoonrakerError& err) { on_done(false, err.message); });
    }

    void unpair(const std::string& uid, DoneCallback on_done) override {
        api_->database_delete_item(
            kSpoolTagPairingNamespace, uid, [on_done]() { on_done(true, {}); },
            [on_done](const MoonrakerError& err) { on_done(false, err.message); });
    }

  private:
    IMoonrakerAPI* api_;
};

/// The store a call goes to, picked once from the Spoolman version.
class SpoolTagPairingsRouter : public ISpoolTagPairings,
                               public std::enable_shared_from_this<SpoolTagPairingsRouter> {
  public:
    explicit SpoolTagPairingsRouter(IMoonrakerAPI* api)
        : api_(api), tag_table_(std::make_shared<SpoolmanTagTable>(api)),
          database_(std::make_shared<MoonrakerDbPairings>(api)) {}

    void lookup(const std::string& uid, LookupCallback on_done) override {
        with_store([uid, on_done](ISpoolTagPairings* store) {
            if (!store) {
                on_done(TagPairingLookup{false, std::nullopt});
                return;
            }
            store->lookup(uid, on_done);
        });
    }

    void pair(const std::string& uid, int spool_id, DoneCallback on_done) override {
        with_store([uid, spool_id, on_done](ISpoolTagPairings* store) {
            if (!store) {
                on_done(false, "Spoolman version unknown");
                return;
            }
            store->pair(uid, spool_id, on_done);
        });
    }

    void unpair(const std::string& uid, DoneCallback on_done) override {
        with_store([uid, on_done](ISpoolTagPairings* store) {
            if (!store) {
                on_done(false, "Spoolman version unknown");
                return;
            }
            store->unpair(uid, on_done);
        });
    }

  private:
    enum class Mode { Unknown, TagTable, Database };

    ISpoolTagPairings* store_for(Mode mode) const {
        switch (mode) {
        case Mode::TagTable:
            return tag_table_.get();
        case Mode::Database:
            return database_.get();
        case Mode::Unknown:
            break;
        }
        return nullptr;
    }

    /// Run @p then with the store the Spoolman version picks, reading the
    /// version first when none is known; nullptr when it cannot be read.
    void with_store(std::function<void(ISpoolTagPairings*)> then) {
        Mode mode;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            mode = mode_;
        }
        if (mode != Mode::Unknown) {
            then(store_for(mode));
            return;
        }
        std::weak_ptr<SpoolTagPairingsRouter> weak = weak_from_this();
        api_->spoolman().get_spoolman_version(
            [weak, then](const std::string& version) {
                const auto self = weak.lock();
                if (!self) {
                    return;
                }
                const Mode picked =
                    spoolman_tags::has_tag_links(version) ? Mode::TagTable : Mode::Database;
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    self->mode_ = picked;
                }
                spdlog::info("[SpoolTagPairings] Spoolman {} keeps tag pairings in {}",
                             version.empty() ? "(no version)" : version,
                             picked == Mode::TagTable ? "its tag table" : "Moonraker's database");
                then(self->store_for(picked));
            },
            [then](const MoonrakerError& err) {
                spdlog::warn("[SpoolTagPairings] Spoolman version not read: {}", err.message);
                then(nullptr);
            });
    }

    IMoonrakerAPI* api_;
    std::shared_ptr<SpoolmanTagTable> tag_table_;
    std::shared_ptr<MoonrakerDbPairings> database_;
    std::mutex mutex_;
    Mode mode_ = Mode::Unknown;
};

} // namespace

std::shared_ptr<ISpoolTagPairings> make_spool_tag_pairings(IMoonrakerAPI* api) {
    if (!api) {
        return nullptr;
    }
    return std::make_shared<SpoolTagPairingsRouter>(api);
}

} // namespace helix::ams
