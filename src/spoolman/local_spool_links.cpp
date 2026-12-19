// SPDX-License-Identifier: GPL-3.0-or-later
#include "local_spool_links.h"

#include "ams_backend.h"
#include "core/error_reporting.h"
#include "filament_slot_override_store.h"
#include "json_utils.h"
#include "lane_status_parse.h"
#include "spool_tag_controller.h"
#include "spoolman_manager.h"

#include <spdlog/spdlog.h>

#include <cmath>
#include <utility>

#include "hv/json.hpp"

namespace helix {
namespace {

using ams::kBypassSlotIndex;

/// A weight edit finer than this is float noise, as in the lane editor.
constexpr float kWeightEpsilonG = 0.1f;

constexpr const char* kWeightOnLaneOnly =
    TR_NOOP("The weight was saved on the lane, but not in the spool registry.");

std::unique_ptr<LocalSpoolLinks> s_links;
LocalSpoolLinks::Unsettled s_unsettled;

int slot_count() {
    AmsBackend* backend = AmsState::instance().get_backend();
    return backend != nullptr ? backend->get_system_info().total_slots : 0;
}

/// Whether a backend refused an edit for what is going on now, and takes the same edit later.
/// WRONG_STATE is how one says a print holds the printer, or that it is not ready.
bool refused_only_for_now(const AmsError& err) {
    switch (err.result) {
    case AmsResult::NOT_CONNECTED:
    case AmsResult::TIMEOUT:
    case AmsResult::CONNECTION_LOST:
    case AmsResult::NOT_INITIALIZED:
    case AmsResult::WRONG_STATE:
    case AmsResult::BUSY:
        return true;
    default:
        return false;
    }
}

int local_spool_in(const std::optional<SlotInfo>& lane) {
    return lane ? spool_link_of(*lane).local_spool_id : 0;
}

} // namespace

std::string registry_lane_name(int slot_index) {
    if (slot_index == kBypassSlotIndex) {
        return ams::kBypassLaneName;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (backend == nullptr) {
        return {};
    }
    const std::string named = backend->tag_lane_name(slot_index);
    return lane_status::is_lane_name(named)
               ? named
               : ams::record_lane_name(slot_index, ams::lane_key_style_for(backend->get_type()));
}

LocalSpoolLinks::LocalSpoolLinks(RegistrySpoolSource::Send send,
                                 std::shared_ptr<RegistrySpoolSource> source,
                                 std::function<bool()> active, Unsettled unsettled)
    : send_(std::move(send)), source_(std::move(source)), active_(std::move(active)),
      map_seen_(std::move(unsettled.map_seen)) {
    for (const auto& [lane, spool] : unsettled.tells) {
        tells_[lane].spool = spool;
    }
    source_->set_on_read([this] { sync(); });
    AmsState::instance().set_lane_edit_listener(
        [this](int slot_index, const SlotInfo& before, const SlotInfo& after,
               SlotEditOrigin origin) { on_lane_edit(slot_index, before, after, origin); });
}

LocalSpoolLinks::~LocalSpoolLinks() {
    source_->set_on_read(nullptr);
    AmsState::instance().set_lane_edit_listener(nullptr);
}

LocalSpoolLinks::Unsettled LocalSpoolLinks::unsettled() const {
    Unsettled out;
    out.map_seen = map_seen_;
    for (const auto& [lane, t] : tells_) {
        // One the owner has heard shows in the next session's first read.
        if (!t.settles_at) {
            out.tells[lane] = t.spool;
        }
    }
    return out;
}

std::optional<SlotInfo> LocalSpoolLinks::lane(int slot_index) const {
    AmsState& ams = AmsState::instance();
    if (slot_index == kBypassSlotIndex) {
        return ams.raw_external_spool_info();
    }
    AmsBackend* backend = ams.get_backend();
    if (backend == nullptr) {
        return std::nullopt;
    }
    return backend->get_slot_info(slot_index);
}

std::optional<int> LocalSpoolLinks::slot_named(const std::string& name) const {
    if (name == ams::kBypassLaneName) {
        return kBypassSlotIndex;
    }
    for (int i = 0, n = slot_count(); i < n; ++i) {
        if (registry_lane_name(i) == name) {
            return i;
        }
    }
    return std::nullopt;
}

bool LocalSpoolLinks::commit(int slot_index, const SlotInfo& before, const SlotInfo& after) {
    AmsState& ams = AmsState::instance();
    if (slot_index == kBypassSlotIndex) {
        ams.commit_external_spool_edit(after, SlotEditOrigin::Registry);
        return true;
    }
    const std::pair change{spool_link_of(before), spool_link_of(after)};
    if (const auto refused = refused_.find(slot_index);
        refused != refused_.end() && refused->second == change) {
        return false;
    }
    const AmsError err = ams.commit_slot_edit(slot_index, before, after, SlotEditOrigin::Registry);
    if (!err.success() && !err.partially_applied) {
        if (refused_only_for_now(err)) {
            spdlog::debug("[LocalSpools] Slot {} not changed yet: {}", slot_index,
                          err.technical_msg);
        } else {
            spdlog::info("[LocalSpools] Slot {} not changed: {}", slot_index, err.technical_msg);
            refused_[slot_index] = change;
        }
        return false;
    }
    refused_.erase(slot_index);
    return true;
}

LocalSpoolLinks::Seen* LocalSpoolLinks::see(int slot_index, int spool) {
    if (spool == 0) {
        seen_.erase(slot_index);
        return nullptr;
    }
    Seen& seen = seen_[slot_index];
    if (seen.spool != spool) {
        seen = {spool, source_->reads_sent(), false};
    }
    return &seen;
}

void LocalSpoolLinks::keep_in_one_lane(int spool, int kept) {
    const auto clear = [&](int slot_index) {
        const std::optional<SlotInfo> held = lane(slot_index);
        if (slot_index == kept || local_spool_in(held) != spool) {
            return;
        }
        SlotInfo without = *held;
        without.clear_spoolman_link();
        if (commit(slot_index, *held, without)) {
            spdlog::info("[LocalSpools] Spool {} moved from slot {} to slot {}", spool, slot_index,
                         kept);
            // The owner takes a spool out of its old lane when it hears of the new one.
            tells_.erase(registry_lane_name(slot_index));
        }
    };
    for (int i = 0, n = slot_count(); i < n; ++i) {
        clear(i);
    }
    clear(kBypassSlotIndex);
}

void LocalSpoolLinks::on_lane_edit(int slot_index, const SlotInfo& before, const SlotInfo& after,
                                   SlotEditOrigin origin) {
    if (origin == SlotEditOrigin::Registry) {
        return;
    }
    const int was = spool_link_of(before).local_spool_id;
    // The lane's own answer: a commit may keep less than it was asked for.
    const int now = local_spool_in(lane(slot_index));
    if (was != now) {
        seen_.erase(slot_index);
        see(slot_index, now);
        if (now > 0) {
            keep_in_one_lane(now, slot_index);
        }
        tell(slot_index, now > 0 ? std::optional<int>(now) : std::nullopt);
        return;
    }
    if (now > 0 && after.remaining_weight_g >= 0.0f &&
        std::fabs(after.remaining_weight_g - before.remaining_weight_g) > kWeightEpsilonG) {
        write_weight(now, after.remaining_weight_g, origin == SlotEditOrigin::User);
    }
}

void LocalSpoolLinks::write_weight(int spool, float weight_g, bool by_user) {
    const spool_registry::Record* held = source_->held().find(spool);
    if (held == nullptr || !active_()) {
        spdlog::warn("[LocalSpools] Spool {}'s weight stays with the lane: no registry to write "
                     "it to",
                     spool);
        if (by_user) {
            NOTIFY_WARNING("{}", lv_tr(kWeightOnLaneOnly));
        }
        return;
    }
    SpoolInfo edited = held->info;
    edited.remaining_weight_g = weight_g;
    source_->edit(
        held->info, edited, [] {},
        [spool, by_user](const std::string& message) {
            spdlog::warn("[LocalSpools] Spool {}'s weight was not written: {}", spool, message);
            if (by_user) {
                NOTIFY_WARNING("{}", lv_tr(kWeightOnLaneOnly));
            }
        });
}

void LocalSpoolLinks::tell(int slot_index, std::optional<int> spool) {
    const std::string lane = registry_lane_name(slot_index);
    if (!lane_status::is_lane_name(lane)) {
        return;
    }
    Tell next;
    next.spool = spool;
    tells_[lane] = next;
    send_tell(lane);
}

void LocalSpoolLinks::send_tell(const std::string& lane) {
    const auto it = tells_.find(lane);
    if (it == tells_.end() || it->second.in_flight || it->second.settles_at || !active_()) {
        return;
    }
    it->second.in_flight = true;
    const std::optional<int> spool = it->second.spool;
    const std::weak_ptr<int> alive = alive_;
    // The tell this answer is for; a newer one for the lane is sent in its place.
    const auto answered = [this, alive, lane, spool]() -> Tell* {
        if (alive.expired()) {
            return nullptr;
        }
        const auto found = tells_.find(lane);
        if (found == tells_.end()) {
            return nullptr;
        }
        return found->second.spool == spool ? &found->second : nullptr;
    };
    spdlog::info("[LocalSpools] Telling the registry lane {} holds {}", lane,
                 spool ? "spool " + std::to_string(*spool) : std::string("none"));
    send_(
        spool_tags::Call::SpoolLane,
        spool_tags::spool_lane_params(
            lane, spool ? std::optional<std::string>(std::to_string(*spool)) : std::nullopt),
        [this, answered](const nlohmann::json&) {
            if (Tell* told = answered()) {
                told->in_flight = false;
                // Set before the read goes out: its answer may land at once.
                told->settles_at = source_->reads_done() + 1;
                const std::uint64_t shown_by = source_->refresh();
                if (Tell* still = answered()) {
                    still->settles_at = shown_by;
                }
            }
        },
        [this, answered, lane](const std::string& message) {
            if (Tell* refused = answered()) {
                refused->in_flight = false;
                refused->refused_at = source_->held().since();
                spdlog::warn("[LocalSpools] The registry did not take lane {}'s spool: {}", lane,
                             message);
            }
        });
}

void LocalSpoolLinks::send_tells() {
    std::vector<std::string> due;
    for (auto it = tells_.begin(); it != tells_.end();) {
        const Tell& t = it->second;
        if (t.settles_at && source_->reads_done() >= *t.settles_at) {
            it = tells_.erase(it);
            continue;
        }
        if (!t.in_flight && !t.settles_at &&
            (!t.refused_at || *t.refused_at != source_->held().since())) {
            const auto slot = slot_named(it->first);
            // Someone has changed the lane since: what was to be told is no longer so.
            if (!slot || local_spool_in(lane(*slot)) != t.spool.value_or(0)) {
                it = tells_.erase(it);
                continue;
            }
            due.push_back(it->first);
        }
        ++it;
    }
    for (const std::string& lane : due) {
        send_tell(lane);
    }
}

void LocalSpoolLinks::adopt_lane_map() {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (backend == nullptr || !backend->lane_records_private()) {
        return;
    }
    const std::map<std::string, int> in_lanes = source_->held().lanes();
    for (int i = 0, n = slot_count(); i < n; ++i) {
        const std::string name = registry_lane_name(i);
        // What this screen told the owner stands until a read shows it.
        if (tells_.count(name) != 0) {
            continue;
        }
        const auto mapped = in_lanes.find(name);
        const int now = mapped != in_lanes.end() ? mapped->second : 0;
        const auto seen = map_seen_.find(name);
        const bool first = seen == map_seen_.end();
        if (!first && seen->second == now) {
            continue;
        }
        const std::optional<SlotInfo> held = lane(i);
        if (!held) {
            continue;
        }
        const LinkedSpool link = spool_link_of(*held);
        if (link.spoolman_id > 0 || link.local_spool_id == now) {
            map_seen_[name] = now;
            continue;
        }
        SlotInfo after = *held;
        if (now > 0) {
            const spool_registry::Record* record = source_->held().find(now);
            if (record == nullptr || record->archived) {
                continue;
            }
            apply_spool_to_slot(after, record->info);
            if (commit(i, *held, after)) {
                spdlog::info("[LocalSpools] Slot {} holds spool {}, by the registry's lane map", i,
                             now);
                map_seen_[name] = now;
                keep_in_one_lane(now, i);
            }
            continue;
        }
        const int linked = link.local_spool_id;
        if (first) {
            map_seen_[name] = now;
            bool elsewhere = false;
            for (const auto& [other, spool] : in_lanes) {
                elsewhere = elsewhere || spool == linked;
            }
            // The lane's record names a spool the owner was never told of.
            if (!elsewhere) {
                tell(i, linked);
            }
            continue;
        }
        if (seen->second != linked) {
            map_seen_[name] = now;
            continue;
        }
        after.clear_spoolman_link();
        if (commit(i, *held, after)) {
            spdlog::info("[LocalSpools] Slot {} no longer holds spool {}, by the registry's lane "
                         "map",
                         i, linked);
            map_seen_[name] = now;
        }
    }
}

void LocalSpoolLinks::follow(int slot_index) {
    const std::optional<SlotInfo> held = lane(slot_index);
    const int spool = local_spool_in(held);
    Seen* seen = see(slot_index, spool);
    if (seen == nullptr) {
        return;
    }
    const spool_registry::SpoolList& list = source_->held();
    if (const spool_registry::Record* record = list.find(spool); record && !record->archived) {
        SpoolmanManager::show_spool_on_slot(slot_index, record->info);
        return;
    }
    if (!list.proves_gone(spool)) {
        return;
    }
    if (source_->reads_done() <= seen->reads_sent) {
        // The spool may be newer than the list. A read that answers comes back here; one
        // that fails is asked for again on the tick.
        seen->doubted = true;
        if (source_->reads_sent() <= seen->reads_sent) {
            source_->refresh();
        }
        return;
    }
    SlotInfo after = *held;
    after.clear_spoolman_link();
    if (commit(slot_index, *held, after)) {
        spdlog::info("[LocalSpools] The registry no longer has spool {}: slot {} keeps its "
                     "description and loses the link",
                     spool, slot_index);
    }
}

void LocalSpoolLinks::sync() {
    // A commit or a read below can reach back here through a read that answers at once.
    if (syncing_) {
        sync_again_ = true;
        return;
    }
    if (!active_() || !source_->held().since()) {
        return;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    syncing_ = true;
    for (auto& [slot, seen] : seen_) {
        seen.doubted = false;
    }
    if (backend == nullptr || backend->lane_records_ready()) {
        adopt_lane_map();
        for (int i = 0, n = slot_count(); i < n; ++i) {
            follow(i);
        }
        send_tells();
    }
    follow(kBypassSlotIndex);
    syncing_ = false;
    if (std::exchange(sync_again_, false)) {
        sync();
    }
}

void LocalSpoolLinks::tick() {
    if (!active_()) {
        return;
    }
    bool awaiting_read = !source_->held().since();
    for (const auto& [lane, t] : tells_) {
        awaiting_read = awaiting_read || t.settles_at.has_value();
    }
    for (const auto& [slot, seen] : seen_) {
        awaiting_read = awaiting_read || seen.doubted;
    }
    if (awaiting_read) {
        source_->refresh();
    }
    sync();
}

void LocalSpoolLinks::read_spool(int id, std::function<void(std::optional<SpoolInfo>)> done) {
    const std::weak_ptr<int> alive = alive_;
    const auto usable = [id](const std::optional<spool_registry::Record>& record) {
        return record && record->info.id == id && !record->archived;
    };
    send_(
        spool_tags::Call::Spool, spool_tags::spool_params(std::to_string(id)),
        [alive, id, done, usable](const nlohmann::json& reply) {
            if (alive.expired()) {
                return;
            }
            const nlohmann::json* spool = json_util::find_object(reply, "spool");
            const auto record =
                spool != nullptr ? spool_registry::parse_record(*spool) : std::nullopt;
            if (!usable(record)) {
                spdlog::warn("[LocalSpools] Spool {}'s record is not one this screen can use", id);
                done(std::nullopt);
                return;
            }
            done(record->info);
        },
        [this, alive, id, done, usable](const std::string& message) {
            if (alive.expired()) {
                return;
            }
            spdlog::warn("[LocalSpools] Reading spool {} failed: {}", id, message);
            const spool_registry::Record* held = source_->held().find(id);
            done(held != nullptr && usable(*held) ? std::optional<SpoolInfo>(held->info)
                                                  : std::nullopt);
        });
}

bool LocalSpoolLinks::holds_local_spool() const {
    for (int i = 0, n = slot_count(); i < n; ++i) {
        if (local_spool_in(lane(i)) > 0) {
            return true;
        }
    }
    return local_spool_in(lane(kBypassSlotIndex)) > 0;
}

void LocalSpoolLinks::repoint(const std::map<int, int>& to_spoolman) {
    const auto repoint_slot = [&](int slot_index) {
        const std::optional<SlotInfo> held = lane(slot_index);
        const int local = local_spool_in(held);
        const auto became = to_spoolman.find(local);
        if (local == 0 || became == to_spoolman.end()) {
            return;
        }
        SlotInfo after = *held;
        set_spool_link(after, LinkedSpool::spoolman(became->second));
        if (commit(slot_index, *held, after)) {
            spdlog::info("[LocalSpools] Slot {} holds Spoolman spool {}: its local spool {} was "
                         "copied there",
                         slot_index, became->second, local);
        }
    };
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (backend == nullptr || backend->lane_records_ready()) {
        for (int i = 0, n = slot_count(); i < n; ++i) {
            repoint_slot(i);
        }
    }
    repoint_slot(kBypassSlotIndex);
}

void attach_local_spool_links(RegistrySpoolSource::Send send) {
    detach_local_spool_links();
    if (auto source = registry_spool_source()) {
        s_links = std::make_unique<LocalSpoolLinks>(
            std::move(send), std::move(source),
            [] { return spool_tags::spool_source_kind() == SpoolSourceKind::Registry; },
            std::exchange(s_unsettled, {}));
    }
}

void detach_local_spool_links() {
    if (s_links) {
        s_unsettled = s_links->unsettled();
    }
    s_links.reset();
}

void forget_local_spool_links() {
    s_unsettled = {};
}

void tick_local_spool_links() {
    if (s_links) {
        s_links->tick();
    }
}

bool links_registry_spools() {
    return s_links != nullptr;
}

void read_registry_spool(int id, std::function<void(std::optional<SpoolInfo>)> done) {
    if (!s_links) {
        done(std::nullopt);
        return;
    }
    s_links->read_spool(id, std::move(done));
}

bool lanes_hold_local_spools() {
    return s_links && s_links->holds_local_spool();
}

void repoint_exported_lanes(const std::map<int, int>& to_spoolman) {
    if (s_links) {
        s_links->repoint(to_spoolman);
    }
}

} // namespace helix
