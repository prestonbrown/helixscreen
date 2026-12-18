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
#include <vector>

#include "hv/json.hpp"

namespace helix::ams {

namespace {

using json = nlohmann::json;

/// The status Spoolman answers a link to a UID something else holds with.
constexpr int kHttpConflict = 409;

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
        holder_of(uid, [weak, uid, spool_id, on_done](std::optional<int> holder, bool read) {
            const auto self = weak.lock();
            if (!self) {
                return;
            }
            if (!read) {
                on_done(PairResult::Failed, "tag holder not read");
                return;
            }
            if (holder == spool_id) {
                on_done(PairResult::Done, {});
                return;
            }
            if (!holder) {
                self->link(uid, spool_id, on_done);
                return;
            }
            self->unlink(
                *holder, uid,
                [weak, uid, spool_id, on_done](PairResult unlinked, const std::string& err) {
                    const auto again = weak.lock();
                    if (!again) {
                        return;
                    }
                    if (unlinked != PairResult::Done) {
                        on_done(unlinked, err);
                        return;
                    }
                    again->link(uid, spool_id, on_done);
                });
        });
    }

    void unpair(const std::string& uid, DoneCallback on_done) override {
        std::weak_ptr<SpoolmanTagTable> weak = weak_from_this();
        holder_of(uid, [weak, uid, on_done](std::optional<int> holder, bool read) {
            const auto self = weak.lock();
            if (!self) {
                return;
            }
            if (!read) {
                on_done(PairResult::Failed, "tag holder not read");
                return;
            }
            if (!holder) {
                on_done(PairResult::Done, {});
                return;
            }
            self->unlink(*holder, uid, on_done);
        });
    }

  private:
    /// The spool holding @p uid, archived spools included; `read` is false
    /// when Spoolman did not answer.
    void holder_of(const std::string& uid, std::function<void(std::optional<int>, bool)> then) {
        api_->spoolman().find_spoolman_spool_by_tag(
            uid, /*allow_archived=*/true, [then](std::optional<int> holder) { then(holder, true); },
            [then](const MoonrakerError&) { then(std::nullopt, false); });
    }

    void link(const std::string& uid, int spool_id, const DoneCallback& on_done) {
        api_->spoolman().link_spoolman_spool_tag(
            spool_id, uid, [on_done]() { on_done(PairResult::Done, {}); },
            [on_done, uid](const MoonrakerError& err) {
                // Held by something a pairing does not move, such as a filament.
                if (err.code == kHttpConflict) {
                    on_done(PairResult::Conflict, err.message);
                    return;
                }
                on_done(PairResult::Failed, err.message);
            });
    }

    /// Spoolman answers an unlink with 204 and no body, which Moonraker's proxy
    /// cannot decode and reports as an error although the unlink happened. So
    /// an error is checked against the table: the unlink took if @p spool_id no
    /// longer holds the tag.
    void unlink(int spool_id, const std::string& uid, DoneCallback on_done) {
        std::weak_ptr<SpoolmanTagTable> weak = weak_from_this();
        api_->spoolman().unlink_spoolman_spool_tag(
            spool_id, uid, [on_done]() { on_done(PairResult::Done, {}); },
            [weak, spool_id, uid, on_done](const MoonrakerError& err) {
                const auto self = weak.lock();
                if (!self) {
                    return;
                }
                const std::string reported = err.message;
                self->holder_of(
                    uid, [spool_id, reported, on_done](std::optional<int> holder, bool read) {
                        if (read && holder != spool_id) {
                            on_done(PairResult::Done, {});
                            return;
                        }
                        on_done(PairResult::Failed, reported);
                    });
            });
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
            [on_done]() { on_done(PairResult::Done, {}); },
            [on_done](const MoonrakerError& err) { on_done(PairResult::Failed, err.message); });
    }

    void unpair(const std::string& uid, DoneCallback on_done) override {
        api_->database_delete_item(
            kSpoolTagPairingNamespace, uid, [on_done]() { on_done(PairResult::Done, {}); },
            [on_done](const MoonrakerError& err) { on_done(PairResult::Failed, err.message); });
    }

  private:
    IMoonrakerAPI* api_;
};

/// The tag table, with the database pairings an older Spoolman left behind:
/// a lookup the table misses reads the database, and a pairing found there is
/// written to the table and then dropped from the database. A pair or unpair
/// in the table drops the UID's database entry too, so it cannot come back.
class MigratingTagTable : public ISpoolTagPairings,
                          public std::enable_shared_from_this<MigratingTagTable> {
  public:
    MigratingTagTable(std::shared_ptr<SpoolmanTagTable> table,
                      std::shared_ptr<MoonrakerDbPairings> database)
        : table_(std::move(table)), database_(std::move(database)) {}

    void lookup(const std::string& uid, LookupCallback on_done) override {
        std::weak_ptr<MigratingTagTable> weak = weak_from_this();
        table_->lookup(uid, [weak, uid, on_done](const TagPairingLookup& found) {
            const auto self = weak.lock();
            if (!self) {
                return;
            }
            if (!found.answered || found.spool_id) {
                on_done(found);
                return;
            }
            self->database_->lookup(uid, [weak, uid, on_done](const TagPairingLookup& old) {
                // The table answered; a database that cannot be read leaves
                // that answer standing.
                if (!old.answered || !old.spool_id) {
                    on_done(TagPairingLookup{true, std::nullopt});
                    return;
                }
                const int spool_id = *old.spool_id;
                on_done(TagPairingLookup{true, spool_id});
                if (const auto self2 = weak.lock()) {
                    self2->migrate(uid, spool_id);
                }
            });
        });
    }

    void pair(const std::string& uid, int spool_id, DoneCallback on_done) override {
        const auto database = database_;
        table_->pair(uid, spool_id,
                     [database, uid, on_done](PairResult result, const std::string& err) {
                         if (result == PairResult::Done) {
                             database->unpair(uid, [](PairResult, const std::string&) {});
                         }
                         on_done(result, err);
                     });
    }

    void unpair(const std::string& uid, DoneCallback on_done) override {
        const auto database = database_;
        table_->unpair(uid, [database, uid, on_done](PairResult result, const std::string& err) {
            if (result == PairResult::Done) {
                database->unpair(uid, [](PairResult, const std::string&) {});
            }
            on_done(result, err);
        });
    }

  private:
    void migrate(const std::string& uid, int spool_id) {
        spdlog::info("[SpoolTagPairings] Moving the pairing of tag {} (spool {}) into Spoolman's "
                     "tag table",
                     uid, spool_id);
        pair(uid, spool_id, [uid](PairResult result, const std::string& err) {
            if (result != PairResult::Done) {
                spdlog::warn("[SpoolTagPairings] Pairing of tag {} stays in Moonraker's database: "
                             "{}",
                             uid, err);
            }
        });
    }

    std::shared_ptr<SpoolmanTagTable> table_;
    std::shared_ptr<MoonrakerDbPairings> database_;
};

/// The store a call goes to, picked from the Spoolman version. A version read
/// is kept for the router's life, so a Spoolman upgraded to 0.27.0 while the
/// app runs keeps the database until set_moonraker_api() builds a new router;
/// the tag table then picks up the database pairings on lookup.
class SpoolTagPairingsRouter : public ISpoolTagPairings,
                               public std::enable_shared_from_this<SpoolTagPairingsRouter> {
  public:
    explicit SpoolTagPairingsRouter(IMoonrakerAPI* api)
        : api_(api), database_(std::make_shared<MoonrakerDbPairings>(api)),
          tag_table_(std::make_shared<MigratingTagTable>(std::make_shared<SpoolmanTagTable>(api),
                                                         database_)) {}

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
                on_done(PairResult::Failed, "Spoolman version not read");
                return;
            }
            store->pair(uid, spool_id, on_done);
        });
    }

    void unpair(const std::string& uid, DoneCallback on_done) override {
        with_store([uid, on_done](ISpoolTagPairings* store) {
            if (!store) {
                on_done(PairResult::Failed, "Spoolman version not read");
                return;
            }
            store->unpair(uid, on_done);
        });
    }

  private:
    using StoreCallback = std::function<void(ISpoolTagPairings*)>;

    /// Run @p then with the store the Spoolman version picks. With none known
    /// the version is read first, one read for every call waiting on it;
    /// nullptr when it cannot be read.
    void with_store(StoreCallback then) {
        ISpoolTagPairings* known = nullptr;
        bool start_read = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            known = store_;
            if (!known) {
                waiting_.push_back(std::move(then));
                start_read = !reading_;
                reading_ = true;
            }
        }
        if (known) {
            then(known);
            return;
        }
        if (!start_read) {
            return;
        }
        std::weak_ptr<SpoolTagPairingsRouter> weak = weak_from_this();
        api_->spoolman().get_spoolman_version(
            [weak](const std::string& version) {
                if (const auto self = weak.lock()) {
                    self->version_read(version);
                }
            },
            [weak](const MoonrakerError& err) {
                spdlog::warn("[SpoolTagPairings] Spoolman version not read: {}", err.message);
                if (const auto self = weak.lock()) {
                    self->release_waiting(nullptr);
                }
            });
    }

    void version_read(const std::string& version) {
        const spoolman_tags::TagTable table = spoolman_tags::tag_table_in(version);
        ISpoolTagPairings* store = table == spoolman_tags::TagTable::Present
                                       ? static_cast<ISpoolTagPairings*>(tag_table_.get())
                                       : database_.get();
        if (table == spoolman_tags::TagTable::Unknown) {
            // Not kept: the next call reads the version again.
            spdlog::warn("[SpoolTagPairings] Spoolman version '{}' is not a version number; "
                         "pairings use Moonraker's database until it reads as one",
                         version);
        } else {
            spdlog::info("[SpoolTagPairings] Spoolman {} keeps tag pairings in {}", version,
                         table == spoolman_tags::TagTable::Present ? "its tag table"
                                                                   : "Moonraker's database");
            std::lock_guard<std::mutex> lock(mutex_);
            store_ = store;
        }
        release_waiting(store);
    }

    void release_waiting(ISpoolTagPairings* store) {
        std::vector<StoreCallback> waiting;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            waiting.swap(waiting_);
            reading_ = false;
        }
        for (auto& then : waiting) {
            then(store);
        }
    }

    IMoonrakerAPI* api_;
    std::shared_ptr<MoonrakerDbPairings> database_;
    std::shared_ptr<MigratingTagTable> tag_table_;
    std::mutex mutex_;
    /// The store the version picked; null until one is kept.
    ISpoolTagPairings* store_ = nullptr;
    bool reading_ = false;
    std::vector<StoreCallback> waiting_;
};

} // namespace

std::shared_ptr<ISpoolTagPairings> make_spool_tag_pairings(IMoonrakerAPI* api) {
    if (!api) {
        return nullptr;
    }
    return std::make_shared<SpoolTagPairingsRouter>(api);
}

} // namespace helix::ams
