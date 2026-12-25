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

struct Job : std::enable_shared_from_this<Job> {
    Job(IMoonrakerAPI* api, LaneRecordMove m, LifetimeToken t, std::function<void(bool)> d)
        : move(std::move(m)), from(api, move.backend_id, LaneKeyStyle::Lane, move.from),
          to(api, move.backend_id, LaneKeyStyle::Lane, move.to), token(std::move(t)),
          done(std::move(d)) {
        from.set_extras_fields(move.fields);
        to.set_extras_fields(move.fields);
    }

    LaneRecordMove move;
    FilamentSlotOverrideStore from;
    FilamentSlotOverrideStore to;
    LifetimeToken token;
    std::function<void(bool)> done;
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
                    if (home == self->move.to) {
                        self->done(true);
                        return;
                    }
                    self->read(self->from, [self](Records mine) {
                        self->read(self->to, [self, mine = std::move(mine)](Records there) mutable {
                            self->write(std::move(mine), there);
                        });
                    });
                });
            },
            fail("home not read"));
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

    void read(FilamentSlotOverrideStore& store, std::function<void(Records)> next) {
        store.reload_async(
            [self = shared_from_this(), next](Records records, const FirmwareCopies& /*copies*/) {
                self->token.defer(
                    "lane_record_home::read",
                    [next, records = std::move(records)]() mutable { next(std::move(records)); });
            },
            fail("a namespace was not read"));
    }

    /// The records to write, by the slot each goes to.
    [[nodiscard]] std::unordered_map<int, FilamentSlotOverride> outgoing(Records mine,
                                                                         const Records& there) {
        std::unordered_map<int, FilamentSlotOverride> out;
        std::optional<FilamentSlotOverride> bypass;
        const auto take = [&](int slot, const FilamentSlotOverride& record) {
            if (record.external_mirror) {
                bypass = record;
            } else {
                out.insert_or_assign(slot, record);
            }
        };
        if (move.from == kLaneDataNamespace) {
            for (const auto& [slot, record] : move.remembered) {
                take(slot, record);
            }
        }
        for (const auto& [slot, entry] : mine) {
            if (written_by_helixscreen(entry.wire)) {
                take(slot, entry.record);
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
        }
        return out;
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

    void write(Records mine, const Records& there) {
        to.adopt_read(there);
        const auto out = outgoing(std::move(mine), there);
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
        to.save_key_async(home_key(), move.to,
                          [self = shared_from_this()](bool saved, const std::string& /*error*/) {
                              if (!saved) {
                                  self->fail("home not written")();
                                  return;
                              }
                              self->token.defer("lane_record_home::settled",
                                                [self]() { self->done(true); });
                          });
    }
};

} // namespace

void bring_lane_records(IMoonrakerAPI* api, LaneRecordMove move, LifetimeToken token,
                        std::function<void(bool)> done) {
    std::make_shared<Job>(api, std::move(move), std::move(token), std::move(done))->start();
}

} // namespace helix::ams
