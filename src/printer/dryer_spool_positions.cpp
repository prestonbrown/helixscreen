// SPDX-License-Identifier: GPL-3.0-or-later
#include "dryer_spool_positions.h"

#include "filament_slot_override_store.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "moonraker_error.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

#include "hv/json.hpp"

namespace helix::standalone_dryer {

namespace {

constexpr const char* kPositionsKey = "positions";
constexpr const char* kLaneKey = "lane";
constexpr const char* kSpoolKey = "spool";

SpoolPosition position_from_json(const nlohmann::json& entry) {
    SpoolPosition p;
    if (!entry.is_object()) {
        return p;
    }
    if (const auto* lane = json_util::find_member(entry, kLaneKey);
        lane && lane->is_number_integer() && lane->get<int>() >= 0) {
        p.kind = SpoolPosition::Kind::Lane;
        p.lane = lane->get<int>();
        return p;
    }
    if (const auto* spool = json_util::find_member(entry, kSpoolKey); spool) {
        if (auto parsed = helix::ams::from_lane_data_record(*spool)) {
            p.kind = SpoolPosition::Kind::Spool;
            p.spool = helix::ams::external_spool_from_record(parsed->second);
        }
    }
    return p;
}

} // namespace

bool any_assigned(const SpoolPositions& positions) {
    return std::any_of(positions.begin(), positions.end(), [](const SpoolPosition& p) {
        return p.kind != SpoolPosition::Kind::Unassigned;
    });
}

std::optional<SlotInfo> position_spool(const SpoolPosition& position, const LaneReader& read_lane) {
    switch (position.kind) {
    case SpoolPosition::Kind::Lane:
        return read_lane ? read_lane(position.lane) : std::nullopt;
    case SpoolPosition::Kind::Spool:
        return position.spool;
    case SpoolPosition::Kind::Unassigned:
        break;
    }
    return std::nullopt;
}

std::string positions_key(const std::string& dryer_id) {
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string key;
    key.reserve(dryer_id.size());
    for (const char ch : dryer_id) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-') {
            key += ch;
        } else {
            key += '_';
            key += kHex[c >> 4];
            key += kHex[c & 0xF];
        }
    }
    return key;
}

ZonePlaces zone_places(int zone_index, int zone_count, int places) {
    if (zone_count <= 0 || places <= 0 || places % zone_count != 0 || zone_index < 0 ||
        zone_index >= zone_count) {
        return {};
    }
    const int per_zone = places / zone_count;
    return {zone_index * per_zone, per_zone};
}

nlohmann::json positions_to_json(const SpoolPositions& positions) {
    nlohmann::json list = nlohmann::json::array();
    for (size_t i = 0; i < positions.size(); ++i) {
        const SpoolPosition& p = positions[i];
        switch (p.kind) {
        case SpoolPosition::Kind::Lane:
            list.push_back({{kLaneKey, p.lane}});
            break;
        case SpoolPosition::Kind::Spool: {
            helix::ams::FilamentSlotOverride record = helix::ams::external_lane_record(p.spool);
            record.external_mirror = false;
            list.push_back(
                {{kSpoolKey, helix::ams::to_lane_data_record(static_cast<int>(i), record)}});
            break;
        }
        case SpoolPosition::Kind::Unassigned:
            list.push_back(nullptr);
            break;
        }
    }
    return {{kPositionsKey, std::move(list)}};
}

SpoolPositions positions_from_json(const nlohmann::json& value, int count) {
    SpoolPositions out(static_cast<size_t>(std::max(count, 0)));
    const auto* list = json_util::find_member(value, kPositionsKey);
    if (!list || !list->is_array()) {
        return out;
    }
    for (size_t i = 0; i < out.size() && i < list->size(); ++i) {
        out[i] = position_from_json((*list)[i]);
    }
    return out;
}

void load_positions(IMoonrakerAPI& api, const std::string& dryer_id, int count,
                    std::function<void(SpoolPositions)> on_loaded) {
    api.database_get_item(
        kSpoolPositionsNamespace, positions_key(dryer_id),
        [count, on_loaded](const nlohmann::json& value) {
            if (on_loaded) {
                on_loaded(positions_from_json(value, count));
            }
        },
        [count, on_loaded, dryer_id](const MoonrakerError& err) {
            // An absent key is a dryer nobody has assigned yet, not a failure.
            if (err.is_not_found()) {
                if (on_loaded) {
                    on_loaded(SpoolPositions(static_cast<size_t>(std::max(count, 0))));
                }
                return;
            }
            spdlog::warn("[DryerSpools] Reading {}'s spool places failed: {}", dryer_id,
                         err.message);
        });
}

void save_positions(IMoonrakerAPI& api, const std::string& dryer_id,
                    const SpoolPositions& positions, std::function<void(bool ok)> done) {
    api.database_post_item(
        kSpoolPositionsNamespace, positions_key(dryer_id), positions_to_json(positions),
        [done]() {
            if (done) {
                done(true);
            }
        },
        [done, dryer_id](const MoonrakerError& err) {
            spdlog::warn("[DryerSpools] Saving {}'s spool places failed: {}", dryer_id,
                         err.message);
            if (done) {
                done(false);
            }
        });
}

} // namespace helix::standalone_dryer
