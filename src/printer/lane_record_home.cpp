// SPDX-License-Identifier: GPL-3.0-or-later
#include "lane_record_home.h"

#include "json_utils.h"

#include <spdlog/spdlog.h>

#include <memory>
#include <optional>
#include <utility>

namespace helix::ams {

namespace {

using Records = std::unordered_map<int, LaneDataRecord>;

/// The home key's value from the first write into the private namespace to the last.
constexpr const char* kMoving = "moving";

/// Whether @p a was saved after @p b. Every save stamps UTC in one fixed-width
/// format, so the text sorts by time, and a record without a stamp is the older.
bool saved_later(const LaneDataRecord& a, const LaneDataRecord& b) {
    return helix::json_util::safe_string(a.wire, "scan_time") >
           helix::json_util::safe_string(b.wire, "scan_time");
}

struct Job : std::enable_shared_from_this<Job> {
    Job(IMoonrakerAPI* a, LaneRecordMove m, LifetimeToken t, std::function<void(bool)> d)
        : api(a), move(std::move(m)), from(api, move.backend_id, LaneKeyStyle::Lane, move.from),
          to(api, move.backend_id, LaneKeyStyle::Lane, move.to), token(std::move(t)),
          done(std::move(d)) {
        from.set_extras_fields(move.fields);
        to.set_extras_fields(move.fields);
    }

    IMoonrakerAPI* api;
    LaneRecordMove move;
    FilamentSlotOverrideStore from;
    FilamentSlotOverrideStore to;
    LifetimeToken token;
    std::function<void(bool)> done;
    Records leaving; ///< What `from` held.
    int bypass_to = move.bypass_index;
    int writes_out = 0;
    bool failed = false;

    [[nodiscard]] std::string home_key() const {
        return move.backend_id + "_lane_records";
    }

    void start() {
        auto self = shared_from_this();
        to.load_key_async(
            home_key(),
            [self](nlohmann::json value) {
                self->token.defer("lane_record_home::home", [self, value = std::move(value)]() {
                    const std::string home = value.is_string() ? helix::json_util::as_string(value)
                                                               : std::string(kLaneDataNamespace);
                    if (home == kLaneDataNamespace && home != self->move.to && value.is_string()) {
                        self->begin_swept();
                    } else if (home != self->move.to) {
                        self->begin();
                    } else if (home == kLaneDataNamespace && value.is_string()) {
                        self->sweep_left_over();
                    } else {
                        self->done(true);
                    }
                });
            },
            fail("home not read"));
    }

    /// begin() once the private namespace holds none of the copies an earlier
    /// move back to lane_data could not delete: they are older than what
    /// lane_data says, a slot cleared there included.
    void begin_swept() {
        LaneRecordMove back = move;
        std::swap(back.from, back.to);
        std::make_shared<Job>(api, std::move(back), token, [self = shared_from_this()](bool) {
            self->begin();
        })->sweep_left_over();
    }

    void begin() {
        if (move.to == kLaneDataNamespace) {
            copy();
            return;
        }
        settle_home(kMoving, [self = shared_from_this()]() { self->copy(); });
    }

    void copy() {
        read_both([self = shared_from_this()](const Records& there) { self->write(there); },
                  fail("a namespace was not read"));
    }

    void settle_home(const char* value, std::function<void()> next) {
        to.save_key_async(home_key(), value,
                          [self = shared_from_this(), next](bool saved, const std::string&) {
                              if (!saved) {
                                  self->fail("home not written")();
                                  return;
                              }
                              self->token.defer("lane_record_home::settled", next);
                          });
    }

    /// The records are home already; private copies a cut-short delete left go now.
    void sweep_left_over() {
        read_both([self = shared_from_this()](const Records&) { self->sweep(); },
                  [self = shared_from_this()]() {
                      self->token.defer("lane_record_home::unswept",
                                        [self]() { self->done(true); });
                  });
    }

    /// Delete our records from the private namespace just left. One whose slot
    /// another writer holds in lane_data stays: it was never moved. Waited for,
    /// so no delete can cross the next move's writes; one that fails leaves the
    /// records home all the same.
    void sweep() {
        writes_out = 1;
        const auto one_done = [self = shared_from_this()]() {
            if (--self->writes_out == 0) {
                self->done(true);
            }
        };
        for (const auto& [slot, entry] : leaving) {
            if (!written_by_helixscreen(entry.wire) ||
                to.written_by_another(entry.record.external_mirror ? bypass_to : slot)) {
                continue;
            }
            ++writes_out;
            from.clear_async(slot, [self = shared_from_this(), one_done](bool, const std::string&) {
                self->token.defer("lane_record_home::swept", one_done);
            });
        }
        one_done();
    }

    [[nodiscard]] helix::SharedCallback<void()> fail(const char* why) {
        return [self = shared_from_this(), why]() {
            self->token.defer("lane_record_home::failed", [self, why]() {
                spdlog::warn("[LaneRecords:{}] records not moved to {}: {}", self->move.backend_id,
                             self->move.to, why);
                self->done(false);
            });
        };
    }

    /// Read `from` into `leaving`, then `to`, which @p next gets.
    void read_both(std::function<void(const Records& there)> next,
                   helix::SharedCallback<void()> on_failure) {
        read(from, on_failure, [self = shared_from_this(), next, on_failure](Records mine) {
            self->leaving = std::move(mine);
            self->read(self->to, on_failure, [self, next](Records there) {
                self->to.adopt_read(there);
                next(there);
            });
        });
    }

    void read(FilamentSlotOverrideStore& store, helix::SharedCallback<void()> on_failure,
              std::function<void(Records)> next) {
        store.reload_async(
            [self = shared_from_this(), next](Records records) {
                self->token.defer(
                    "lane_record_home::read",
                    [next, records = std::move(records)]() mutable { next(std::move(records)); });
            },
            [on_failure = std::move(on_failure)]() { on_failure(); });
    }

    /// The records to write, by the slot each goes to.
    [[nodiscard]] std::unordered_map<int, FilamentSlotOverride> outgoing(const Records& there) {
        Records ours = move.remembered;
        for (const auto& [slot, entry] : leaving) {
            const auto held = ours.find(slot);
            if (written_by_helixscreen(entry.wire) &&
                (held == ours.end() || !saved_later(held->second, entry))) {
                ours.insert_or_assign(slot, entry);
            }
        }
        std::unordered_map<int, FilamentSlotOverride> out;
        std::optional<FilamentSlotOverride> bypass;
        for (const auto& [slot, entry] : ours) {
            // A build that knows no private records may have saved a newer one.
            if (newer_stands(slot, entry, there)) {
                continue;
            }
            if (entry.record.external_mirror) {
                bypass = entry.record;
            } else {
                out.insert_or_assign(slot, entry.record);
            }
        }
        if (move.to == kLaneDataNamespace) {
            // A private record leaves type and color to the driver; the last
            // ones it published stand in lane_data, and go with the record.
            for (auto& [slot, record] : out) {
                const auto last = there.find(slot);
                if (last != there.end() && !last->second.record.external_mirror) {
                    keep_type_and_color(record, last->second.record);
                }
            }
        }
        if (bypass) {
            int index = move.bypass_index;
            while (out.count(index) != 0) {
                ++index;
            }
            out.insert_or_assign(index, *bypass);
            bypass_to = index;
        }
        return out;
    }

    static bool newer_stands(int slot, const LaneDataRecord& ours, const Records& there) {
        for (const auto& [at, standing] : there) {
            const bool same_spool_holder = ours.record.external_mirror
                                               ? standing.record.external_mirror
                                               : at == slot && !standing.record.external_mirror;
            if (same_spool_holder && written_by_helixscreen(standing.wire) &&
                saved_later(standing, ours)) {
                return true;
            }
        }
        return false;
    }

    static void keep_type_and_color(FilamentSlotOverride& record,
                                    const FilamentSlotOverride& last) {
        if (record.material.empty()) {
            record.material = last.material;
            record.nozzle_temp = last.nozzle_temp;
            record.bed_temp = last.bed_temp;
        }
        if (!record.color_set) {
            record.color_set = last.color_set;
            record.color_rgb = last.color_rgb;
        }
    }

    void write(const Records& there) {
        const auto out = outgoing(there);
        // Held until every write below is sent, for a reply that comes at once.
        ++writes_out;
        for (const auto& [slot, record] : out) {
            if (to.written_by_another(slot)) {
                spdlog::warn("[LaneRecords:{}] slot {} of {} is another writer's; ours stays in {}",
                             move.backend_id, slot, move.to, move.from);
                continue;
            }
            ++writes_out;
            to.save_async(slot, record,
                          [self = shared_from_this()](bool ok, const std::string& /*error*/) {
                              self->token.defer("lane_record_home::written",
                                                [self, ok]() { self->wrote(ok); });
                          });
        }
        if (!out.empty()) {
            spdlog::info("[LaneRecords:{}] moving {} record(s) from {} to {}", move.backend_id,
                         out.size(), move.from, move.to);
        }
        wrote(true);
    }

    void wrote(bool ok) {
        failed = failed || !ok;
        if (--writes_out > 0) {
            return;
        }
        if (failed) {
            fail("a write failed")();
            return;
        }
        settle_home(move.to.c_str(), [self = shared_from_this()]() {
            if (self->move.to == kLaneDataNamespace) {
                self->sweep();
            } else {
                self->done(true);
            }
        });
    }
};

} // namespace

void bring_lane_records(IMoonrakerAPI* api, LaneRecordMove move, LifetimeToken token,
                        std::function<void(bool)> done) {
    std::make_shared<Job>(api, std::move(move), std::move(token), std::move(done))->start();
}

} // namespace helix::ams
