// SPDX-License-Identifier: GPL-3.0-or-later
#include "mock/lanetag_mock_producer.h"

#include "json_utils.h"

#include <algorithm>
#include <cctype>

namespace helix::mock {
namespace {

nlohmann::json default_slots() {
    nlohmann::json slots = nlohmann::json::array();
    const char* const kMaterials[] = {"PLA", "PETG", "", "ABS"};
    const char* const kColors[] = {"E63A2E", "2E7BE6", "000000", "F2C230"};
    for (int i = 0; i < 4; ++i) {
        slots.push_back({{"slot", i + 1},
                         {"lane", "lane" + std::to_string(i + 1)},
                         {"label", "Slot " + std::to_string(i + 1)},
                         {"material", kMaterials[i]},
                         {"color", kColors[i]},
                         {"loaded", kMaterials[i][0] != '\0'}});
    }
    return slots;
}

LanetagMockProducer::Reply refuse(std::string message) {
    LanetagMockProducer::Reply r;
    r.ok = false;
    r.error = "NFC: " + std::move(message);
    return r;
}

} // namespace

LanetagMockProducer::LanetagMockProducer() : slots_(default_slots()) {}

void LanetagMockProducer::seed(const nlohmann::json& object) {
    leases_.clear();
    lane_data_written_ = false;
    pending_ = json_util::safe_bool(object, "pending", false);
    pa_override_ = json_util::safe_bool(object, "pa_override", false);
    slot_reader_ = json_util::safe_bool(object, "slot_reader", false);
    slot_write_ = json_util::safe_bool(object, "slot_write", false);
    write_ = nullptr;
    const std::string registry = json_util::safe_string(object, "registry", "off");
    registry_mode_ = registry == "active"        ? RegistryMode::Active
                     : registry == "spoolman"    ? RegistryMode::Spoolman
                     : registry == "other_owner" ? RegistryMode::OtherOwner
                     : registry == "unavailable" ? RegistryMode::Unavailable
                                                 : RegistryMode::Off;
    if (const auto* last = json_util::find_member(object, "last")) {
        last_ = *last;
    }
    if (const auto* choices = json_util::find_object(object, "choices")) {
        if (const auto* slots = json_util::find_member(*choices, "slots");
            slots && slots->is_array()) {
            slots_ = *slots;
        }
    }
    const std::string holder = json_util::safe_string(object, "screen", "");
    if (!holder.empty()) {
        leases_[holder] = {now_ + kSeedLeaseS, ++lease_count_};
    }
}

LanetagMockProducer::Reply LanetagMockProducer::call(std::string_view endpoint,
                                                     const nlohmann::json& params) {
    drop_lapsed();
    Reply reply;
    if (endpoint == "screen") {
        const auto* lease = json_util::find_member(params, "lease");
        const double seconds = lease && lease->is_number() ? lease->get<double>() : 90.0;
        if (!(seconds >= 0.0 && seconds <= kMaxLeaseS)) {
            return refuse("lease must be 0 to 3600 seconds");
        }
        std::string client = json_util::safe_string(params, "client", "");
        if (client.empty()) {
            client = "screen";
        }
        if (seconds <= 0.0) {
            leases_.erase(client);
        } else {
            leases_[client] = {now_ + seconds, ++lease_count_};
        }
        reply.result = {{"screen", screen()}};
    } else if (endpoint == "assign") {
        if (!pending_) {
            return refuse("no scanned tag is waiting for a slot");
        }
        const int slot = json_util::safe_int(params, "slot", 0);
        const auto it = std::find_if(slots_.begin(), slots_.end(), [slot](const auto& s) {
            return json_util::safe_int(s, "slot", 0) == slot;
        });
        if (it == slots_.end()) {
            return refuse("no slot " + std::to_string(slot));
        }
        if (last_.is_object()) {
            (*it)["material"] = json_util::safe_string(last_, "material", "");
            (*it)["color"] = json_util::safe_string(last_, "color", "000000");
        }
        // With lane_data: auto, a live native lease means the screen writes the lane.
        lane_data_written_ = lane_data_written_ || screen() != kNativeClient;
        const std::string lane = json_util::safe_string(*it, "lane", "");
        close_pending();
        if (registry_mode_ == RegistryMode::Active) {
            return assign_registry(lane, std::move(reply));
        }
    } else if (endpoint == "consumed") {
        if (!pending_) {
            return refuse("no scanned tag is waiting for a slot");
        }
        const std::string waiting =
            last_.is_object() ? json_util::safe_string(last_, "uid", "") : "";
        const std::string uid = json_util::safe_string(params, "uid", "");
        if (!uid.empty() && !waiting.empty() && uid != waiting) {
            return refuse("tag " + uid + " is no longer the one waiting");
        }
        const auto* spool = json_util::find_member(params, "spool");
        const std::string tracker = spool != nullptr && spool->is_object()
                                        ? json_util::safe_string(*spool, "tracker", "")
                                        : "spoolman";
        if (spool != nullptr && !spool->is_null() && tracker != "spoolman" &&
            !(tracker == "local" && registry_mode_ == RegistryMode::Active)) {
            return refuse("no tracker " + tracker + " here");
        }
        if (registry_mode_ == RegistryMode::Active) {
            return consumed_registry(params, waiting.empty() ? uid : waiting);
        }
        const bool bind = spool != nullptr && !spool->is_null();
        close_pending();
        reply.result = {{"uid", waiting.empty() ? uid : waiting}, {"bind", bind}};
    } else if (endpoint == "cancel") {
        close_pending();
    } else if (endpoint == "rescan" || endpoint == "prompt") {
        if (!last_.is_object()) {
            return refuse("no tag has been read");
        }
        pending_ = true;
        reply.result = {{"pending", last_}};
    } else if (endpoint == "create_spool") {
        if (!pending_ || !last_.is_object()) {
            return refuse("no scanned tag is waiting for a slot");
        }
        const std::string wanted = json_util::safe_string(params, "uid", "");
        if (!wanted.empty() && wanted != json_util::safe_string(last_, "uid", "")) {
            return refuse("tag " + wanted + " is no longer the one waiting");
        }
        if (registry_mode_ == RegistryMode::Active) {
            return create_registry_spool();
        }
        last_["spool_id"] = next_spool_id_++;
        reply.result = {{"spool", last_["spool_id"]}, {"scan", last_}};
    } else if (endpoint == "write") {
        return write(params);
    } else if (endpoint == "write_cancel") {
        write_ = nullptr;
    } else if (is_registry_endpoint(endpoint)) {
        return registry_call(endpoint, params);
    } else {
        return refuse("unknown endpoint");
    }
    return reply;
}

void LanetagMockProducer::advance(double seconds) {
    now_ += std::max(0.0, seconds);
    drop_lapsed();
    step_export(std::max(0.0, seconds));
}

void LanetagMockProducer::scan(const nlohmann::json& last) {
    last_ = last;
    pending_ = true;
}

nlohmann::json LanetagMockProducer::status() const {
    const bool offer = pending_;
    const bool unnamed = !last_.is_object() || !last_.contains("spool_id");
    const bool registry = registry_mode_ != RegistryMode::Off;
    nlohmann::json last = last_;
    if (registry_mode_ == RegistryMode::Active && last.is_object()) {
        const std::string held = spool_with_tag(json_util::safe_string(last, "uid", ""));
        last["spool_ref"] = held.empty() ? nlohmann::json(nullptr)
                                         : nlohmann::json{{"tracker", "local"}, {"id", held}};
    }
    nlohmann::json status = {
        {"contract", registry ? "1.1" : "1.0"},
        {"enabled", true},
        {"reader", "pn532"},
        {"state", "connected"},
        {"error", ""},
        {"pending", pending_},
        {"last", last},
        {"screen", screen()},
        {"choices", offer
                        ? nlohmann::json{{"hint", ""}, {"create_spool", unnamed}, {"slots", slots_}}
                        : nlohmann::json(nullptr)},
        {"write", write_},
        {"slot_reader", slot_reader_},
        {"slot_write", slot_write_},
        {"pa_override", pa_override_},
    };
    if (registry) {
        const char* const kModes[] = {"off", "active", "spoolman", "other_owner", "unavailable"};
        status["registry"] = kModes[static_cast<int>(registry_mode_)];
        const bool readable = registry_mode_ != RegistryMode::Unavailable;
        status["registry_revision"] =
            readable && registry_.contains("meta") ? nlohmann::json(revision()) : nlohmann::json();
        status["registry_export"] = export_;
    }
    return status;
}

LanetagMockProducer::Reply LanetagMockProducer::write(const nlohmann::json& params) {
    const auto* spool = json_util::find_member(params, "spool");
    const std::string material = json_util::safe_string(params, "material", "");
    if ((spool == nullptr || spool->is_null()) && material.empty()) {
        return refuse("write needs a spool or a material");
    }
    if (const auto* color = json_util::find_member(params, "color")) {
        std::string hex = color->is_string() ? color->get<std::string>() : "";
        const bool hashed = !hex.empty() && hex[0] == '#';
        if (hashed) {
            hex.erase(0, 1);
        }
        const bool sized = hex.size() == 6 || hex.size() == 8 || (hashed && hex.size() == 3);
        const bool digits = std::all_of(hex.begin(), hex.end(),
                                        [](unsigned char c) { return std::isxdigit(c) != 0; });
        if (!sized || !digits) {
            return refuse("color must be RRGGBB");
        }
    }
    bool force = false;
    if (const auto* f = json_util::find_member(params, "force")) {
        if (f->is_boolean()) {
            force = f->get<bool>();
        } else if (const auto n = json_util::read_integer(*f); n && (*n == 0 || *n == 1)) {
            force = *n == 1;
        } else {
            return refuse("force must be a bool");
        }
    }
    for (const char* key : {"nozzle_temp", "bed_temp", "weight"}) {
        if (const auto* v = json_util::find_member(params, key);
            v != nullptr && !json_util::read_integer(*v)) {
            return refuse(std::string(key) + " must be a whole number");
        }
    }
    const std::string format = json_util::safe_string(params, "format", "auto");
    if (format != "auto" && format != "openspool" && format != "openprinttag") {
        return refuse("unknown format " + format);
    }
    nlohmann::json slot = nullptr;
    const auto* named = json_util::find_member(params, "slot");
    if (named != nullptr && !named->is_null()) {
        const auto n = json_util::read_integer(*named);
        if (!slot_write_) {
            return refuse("this reader is shared by every slot");
        }
        if (!n || *n < 1 || *n > static_cast<int>(slots_.size())) {
            return refuse("no slot " + named->dump());
        }
        slot = *n;
    } else if (slot_write_) {
        return refuse("a slot is required");
    }
    const std::string title = material.empty() ? "Spool" : material;
    write_ = {{"state", "waiting"}, {"title", title}, {"format", format}, {"timeout", 60},
              {"message", ""},      {"force", force}, {"slot", slot}};
    if (spool != nullptr && !spool->is_null()) {
        write_["spool"] = *spool;
    }
    Reply reply;
    reply.result = {{"write", write_}};
    return reply;
}

std::string LanetagMockProducer::screen() const {
    const Lease* best = nullptr;
    std::string holder;
    for (const auto& [client, lease] : leases_) {
        if (now_ >= lease.expires) {
            continue;
        }
        if (client == kNativeClient) {
            return client;
        }
        if (best == nullptr || lease.order > best->order) {
            best = &lease;
            holder = client;
        }
    }
    return holder;
}

void LanetagMockProducer::drop_lapsed() {
    for (auto it = leases_.begin(); it != leases_.end();) {
        it = now_ >= it->second.expires ? leases_.erase(it) : std::next(it);
    }
}

void LanetagMockProducer::close_pending() {
    pending_ = false;
}

} // namespace helix::mock
