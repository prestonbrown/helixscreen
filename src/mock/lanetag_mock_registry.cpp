// SPDX-License-Identifier: GPL-3.0-or-later
//
// The local spool registry of LanetagMockProducer: lanetag-klipper's contract 1.1 endpoints
// over the `local_spools` keys (SPEC.md §6.1 and §6.2, REFERENCE.md Part D §1.5).

#include "json_utils.h"
#include "lane_status_parse.h"
#include "mock/lanetag_mock_producer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <set>

namespace helix::mock {
namespace {

using nlohmann::json;
using Reply = LanetagMockProducer::Reply;

/// 2026-12-18T20:00:00Z, the instant the mock's clock starts at.
constexpr long kEpochStart = 1797624000;
constexpr std::size_t kMaxText = 256;
constexpr std::size_t kMaxComment = 1024;
constexpr std::size_t kMaxUidHex = 32;
constexpr const char* kOwner = "lanetag-klipper";

Reply refuse(std::string message) {
    Reply r;
    r.ok = false;
    r.error = "NFC: " + std::move(message);
    return r;
}

json ref_of(const std::string& id) {
    return {{"tracker", "local"}, {"id", id}};
}

bool is_id(const json* v) {
    if (v == nullptr || !v->is_string()) {
        return false;
    }
    const std::string& s = v->get_ref<const std::string&>();
    return !s.empty() && s.size() <= 9 &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

bool is_text(const json& v, std::size_t limit = kMaxText) {
    if (!v.is_string()) {
        return false;
    }
    const std::string& s = v.get_ref<const std::string&>();
    return s.size() <= limit &&
           std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 0x20 || c == 0x7F; });
}

bool is_weight(const json& v) {
    return v.is_number() && std::isfinite(v.get<double>()) && v.get<double>() >= 0.0;
}

bool is_hex(const std::string& s, std::size_t a, std::size_t b) {
    return (s.size() == a || s.size() == b) &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
}

/// RRGGBB or RRGGBBAA, no '#'.
bool is_color_hex(const std::string& s) {
    return is_hex(s, 6, 8);
}

/// Colors joined by commas, each as is_color_hex.
bool is_color_list(const std::string& s) {
    std::size_t from = 0;
    while (true) {
        const std::size_t comma = s.find(',', from);
        if (!is_color_hex(s.substr(from, comma == std::string::npos ? comma : comma - from))) {
            return false;
        }
        if (comma == std::string::npos) {
            return true;
        }
        from = comma + 1;
    }
}

bool is_uid(const json& v) {
    if (!v.is_string()) {
        return false;
    }
    const std::string& s = v.get_ref<const std::string&>();
    if (s.empty() || s.size() % 2 != 0 || s.size() > kMaxUidHex) {
        return false;
    }
    // A 4-byte UID that starts with 08 is random on every read and never stored.
    if (s.size() == 8 && s.compare(0, 2, "08") == 0) {
        return false;
    }
    return std::all_of(s.begin(), s.end(),
                       [](unsigned char c) { return std::isdigit(c) || (c >= 'A' && c <= 'F'); });
}

double density_of(const std::string& material) {
    static const std::pair<const char*, double> kDensities[] = {
        {"PLA", 1.24}, {"PETG", 1.27}, {"ABS", 1.04}, {"ASA", 1.07},
        {"TPU", 1.21}, {"PC", 1.20},   {"PA", 1.14},
    };
    for (const auto& [name, density] : kDensities) {
        if (material == name) {
            return density;
        }
    }
    return 1.24;
}

/// The number in @p digits, 0 when it holds none.
long id_number(const std::string& digits) {
    return std::strtol(digits.c_str(), nullptr, 10);
}

std::string ascii_upper(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string ascii_lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

json blank_record(const std::string& id, const std::string& now) {
    return {{"id", id},
            {"registered", now},
            {"first_used", nullptr},
            {"last_used", nullptr},
            {"initial_weight", nullptr},
            {"spool_weight", nullptr},
            {"used_weight", 0},
            {"location", nullptr},
            {"lot_nr", nullptr},
            {"comment", nullptr},
            {"archived", false},
            {"tags", json::array()},
            {"last_lane", nullptr},
            {"exported", nullptr},
            {"updated", now},
            {"filament",
             {{"name", nullptr},
              {"material", nullptr},
              {"density", 1.24},
              {"diameter", 1.75},
              {"weight", nullptr},
              {"spool_weight", nullptr},
              {"color_hex", nullptr},
              {"multi_color_hexes", nullptr},
              {"multi_color_direction", nullptr},
              {"settings_extruder_temp", nullptr},
              {"settings_bed_temp", nullptr},
              {"orca_filament_id", nullptr},
              {"vendor", nullptr}}}};
}

json demo_spool(int id, const char* vendor, const char* name, const char* material,
                const char* color, double weight, double used, double empty, double density) {
    json r = blank_record(std::to_string(id), "2026-12-18T20:00:00Z");
    r["initial_weight"] = weight;
    r["used_weight"] = used;
    r["filament"]["name"] = name;
    r["filament"]["material"] = material;
    r["filament"]["color_hex"] = color;
    r["filament"]["weight"] = weight;
    r["filament"]["density"] = density;
    r["filament"]["vendor"] = {{"name", vendor}, {"empty_spool_weight", empty}};
    return r;
}

/// The null in @p record at @p key means "none"; a field a record does not state reads
/// as null.
const json& field(const json& record, const char* key) {
    static const json kNull;
    const auto it = record.find(key);
    return it == record.end() ? kNull : *it;
}

/// The grams a spool weighs empty: the first set of the spool's, its filament's and its
/// vendor's.
std::optional<double> empty_weight(const json& record) {
    const json& filament = field(record, "filament");
    const json& vendor = field(filament, "vendor");
    for (const json* v : {&field(record, "spool_weight"), &field(filament, "spool_weight"),
                          &field(vendor, "empty_spool_weight")}) {
        if (v->is_number()) {
            return v->get<double>();
        }
    }
    return std::nullopt;
}

/// Apply `remaining_weight` @p grams (SPEC.md §6.2 "Correcting the weight").
void apply_remaining(json& record, double grams) {
    const json& initial = field(record, "initial_weight");
    const json& filament_weight = field(field(record, "filament"), "weight");
    const json& full = initial.is_number() ? initial : filament_weight;
    if (!full.is_number() || grams > full.get<double>()) {
        record["initial_weight"] = grams;
        record["used_weight"] = 0;
    } else {
        record["used_weight"] = full.get<double>() - grams;
    }
}

/// Checks one `filament` or `filament.vendor` edit key; "" when it is fine.
std::string check_filament_field(const std::string& key, const json& v) {
    if (key == "name" || key == "material" || key == "orca_filament_id") {
        return v.is_null() || is_text(v) ? "" : key + " is not text";
    }
    if (key == "density" || key == "diameter") {
        return is_weight(v) && v.get<double>() > 0.0 ? "" : key + " must be above 0";
    }
    if (key == "weight" || key == "spool_weight") {
        return v.is_null() || is_weight(v) ? "" : key + " is not a weight";
    }
    if (key == "color_hex") {
        return v.is_null() || (is_text(v) && is_color_hex(v.get<std::string>()))
                   ? ""
                   : "color_hex is not a color";
    }
    if (key == "multi_color_hexes") {
        return v.is_null() || (is_text(v) && is_color_list(v.get<std::string>()))
                   ? ""
                   : "multi_color_hexes is not a color list";
    }
    if (key == "multi_color_direction") {
        return v.is_null() || (v.is_string() && (v == "coaxial" || v == "longitudinal"))
                   ? ""
                   : "multi_color_direction is not coaxial or longitudinal";
    }
    if (key == "settings_extruder_temp" || key == "settings_bed_temp") {
        const auto n = json_util::read_integer(v);
        return v.is_null() || (n && *n >= 0 && *n <= 1000) ? "" : key + " is not a temperature";
    }
    return "unknown filament field " + key;
}

/// Merge @p set into @p record (validated first); the error text, "" on success. The
/// weights apply after the other fields.
std::string merge_edit(json& record, const json& set, std::set<std::string>& new_uids) {
    static const std::set<std::string> kReadOnly = {"id",        "registered", "first_used",
                                                    "last_used", "last_lane",  "archived",
                                                    "exported",  "updated"};
    if (!set.is_object()) {
        return "set must be an object";
    }
    std::optional<double> remaining;
    std::optional<double> gross;
    int weights = 0;
    json draft = record;
    for (auto kv = set.begin(); kv != set.end(); ++kv) {
        const std::string& key = kv.key();
        const json& v = kv.value();
        if (kReadOnly.count(key) != 0 && key != "used_weight") {
            return key + " cannot be set";
        }
        if (key == "remaining_weight" || key == "gross_weight") {
            if (!is_weight(v)) {
                return key + " is not a weight";
            }
            (key == "gross_weight" ? gross : remaining) = v.get<double>();
            ++weights;
        } else if (key == "used_weight") {
            if (!is_weight(v)) {
                return key + " is not a weight";
            }
            ++weights;
            draft[key] = v;
        } else if (key == "initial_weight" || key == "spool_weight") {
            if (!v.is_null() && !is_weight(v)) {
                return key + " is not a weight";
            }
            draft[key] = v;
        } else if (key == "location" || key == "lot_nr" || key == "comment") {
            if (!v.is_null() && !is_text(v, key == "comment" ? kMaxComment : kMaxText)) {
                return key + " is not text";
            }
            draft[key] = v;
        } else if (key == "tags") {
            if (!v.is_array()) {
                return "tags is not a list";
            }
            std::set<std::string> seen;
            for (const json& tag : v) {
                const json* uid = json_util::find_member(tag, "uid");
                const json* format = json_util::find_member(tag, "format");
                if (!tag.is_object() || uid == nullptr || !is_uid(*uid) || format == nullptr ||
                    !is_text(*format) || !seen.insert(uid->get<std::string>()).second) {
                    return "tags holds a bad tag";
                }
            }
            new_uids = seen;
            draft["tags"] = v;
        } else if (key == "filament") {
            if (!v.is_object()) {
                return "filament is not an object";
            }
            for (auto f = v.begin(); f != v.end(); ++f) {
                if (f.key() == "vendor") {
                    if (f.value().is_null()) {
                        draft["filament"]["vendor"] = nullptr;
                        continue;
                    }
                    if (!f.value().is_object()) {
                        return "vendor is not an object";
                    }
                    json vendor = field(draft["filament"], "vendor").is_object()
                                      ? draft["filament"]["vendor"]
                                      : json::object();
                    for (auto w = f.value().begin(); w != f.value().end(); ++w) {
                        if (w.key() == "name" ? !is_text(w.value())
                                              : (w.key() != "empty_spool_weight" ||
                                                 (!w.value().is_null() && !is_weight(w.value())))) {
                            return "vendor." + w.key() + " is not allowed";
                        }
                        vendor[w.key()] = w.value();
                    }
                    if (!vendor.contains("name")) {
                        return "vendor needs a name";
                    }
                    vendor.emplace("empty_spool_weight", nullptr);
                    draft["filament"]["vendor"] = vendor;
                    continue;
                }
                if (const std::string bad = check_filament_field(f.key(), f.value());
                    !bad.empty()) {
                    return bad;
                }
                draft["filament"][f.key()] = f.value();
            }
        } else {
            return "unknown field " + key;
        }
    }
    if (weights > 1) {
        return "give one of remaining_weight, gross_weight and used_weight";
    }
    const json& fil = draft["filament"];
    if (!field(fil, "multi_color_direction").is_null() &&
        field(fil, "multi_color_hexes").is_null()) {
        return "multi_color_direction needs multi_color_hexes";
    }
    if (remaining) {
        apply_remaining(draft, *remaining);
    } else if (gross) {
        const auto empty = empty_weight(draft);
        if (!empty) {
            return "no empty spool weight is known";
        }
        apply_remaining(draft, std::max(0.0, *gross - *empty));
    }
    record = std::move(draft);
    return "";
}

} // namespace

json LanetagMockProducer::demo_registry() {
    json db = {{"meta", {{"format", "1.0"}, {"owner", kOwner}, {"next_id", 7}, {"revision", 9}}},
               {"lanes", {{"lane1", "1"}, {"lane2", "2"}}}};
    json s1 =
        demo_spool(1, "Polymaker", "PolyTerra Lava Red", "PLA", "E63A2E", 1000, 340, 140, 1.24);
    s1["last_lane"] = "lane1";
    s1["first_used"] = "2026-12-10T09:30:00Z";
    s1["last_used"] = "2026-12-17T21:10:00Z";
    json s2 = demo_spool(2, "Prusament", "Azure Blue", "PETG", "2E7BE6", 1000, 120, 201, 1.27);
    s2["last_lane"] = "lane2";
    s2["location"] = "Printer shelf";
    json s3 = demo_spool(3, "eSun", "PLA+ Black", "PLA", "000000", 1000, 612, 220, 1.24);
    s3["tags"] = json::array({{{"uid", "04112233445566"}, {"format", "openspool"}}});
    s3["comment"] = "Tag on the side flange";
    json s4 = demo_spool(4, "Sunlu", "Silk Rainbow", "PLA", "E63A2E", 1000, 180, 150, 1.24);
    s4["filament"]["multi_color_hexes"] = "E63A2E,F2C230,2E7BE6";
    s4["filament"]["multi_color_direction"] = "longitudinal";
    json s5 = demo_spool(5, "Overture", "TPU 95A Grey", "TPU", "8E8E93", 500, 478, 130, 1.21);
    s5["last_lane"] = "lane3";
    json s6 =
        demo_spool(6, "Bambu Lab", "PLA Basic Jade White", "PLA", "F5F7F4", 1000, 1000, 250, 1.24);
    s6["archived"] = true;
    s6["last_lane"] = "lane4";
    for (json* s : {&s1, &s2, &s3, &s4, &s5, &s6}) {
        db["spool_" + (*s)["id"].get<std::string>()] = *s;
    }
    return db;
}

void LanetagMockProducer::seed_registry(const json& db) {
    registry_ = db.is_object() ? db : json::object();
    changes_.clear();
    log_base_ = registry_.contains("meta") ? revision() : 0;
    export_ = nullptr;
    export_queue_.clear();
    export_clock_ = 0.0;
}

bool LanetagMockProducer::is_registry_endpoint(std::string_view endpoint) {
    for (const char* name : {"spools", "spool", "spool_set", "spool_lane", "spool_archive",
                             "spool_delete", "export_spoolman"}) {
        if (endpoint == name) {
            return true;
        }
    }
    return false;
}

long LanetagMockProducer::revision() const {
    const auto it = registry_.find("meta");
    return it == registry_.end() ? 0 : json_util::safe_int(*it, "revision", 0);
}

std::string LanetagMockProducer::iso_now() const {
    const std::time_t t = kEpochStart + static_cast<std::time_t>(now_);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[24];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string LanetagMockProducer::spool_with_tag(const std::string& uid) const {
    if (uid.empty()) {
        return "";
    }
    for (auto it = registry_.begin(); it != registry_.end(); ++it) {
        if (it.key().rfind("spool_", 0) != 0 ||
            json_util::safe_bool(it.value(), "archived", false)) {
            continue;
        }
        for (const json& tag : field(it.value(), "tags")) {
            if (json_util::safe_string(tag, "uid", "") == uid) {
                return it.key().substr(6);
            }
        }
    }
    return "";
}

int LanetagMockProducer::count_spools(bool archived) const {
    int n = 0;
    for (auto it = registry_.begin(); it != registry_.end(); ++it) {
        n += it.key().rfind("spool_", 0) == 0 &&
             json_util::safe_bool(it.value(), "archived", false) == archived;
    }
    return n;
}

void LanetagMockProducer::bump(const std::string& id) {
    const long next = revision() + 1;
    registry_["meta"]["revision"] = next;
    changes_.emplace_back(next, id);
    if (const auto it = registry_.find("spool_" + id); !id.empty() && it != registry_.end()) {
        (*it)["updated"] = iso_now();
    }
}

void LanetagMockProducer::drop_lane_entries(const std::string& id) {
    json& lanes = registry_["lanes"];
    for (auto it = lanes.begin(); it != lanes.end();) {
        it = it.value() == id ? lanes.erase(it) : std::next(it);
    }
}

void LanetagMockProducer::set_lane(const std::string& lane, const std::string& id) {
    json& lanes = registry_["lanes"];
    if (!id.empty()) {
        drop_lane_entries(id);
    }
    lanes.erase(lane);
    if (!id.empty()) {
        lanes[lane] = id;
        registry_["spool_" + id]["last_lane"] = lane;
    }
    bump(id);
}

void LanetagMockProducer::link_tag(const std::string& uid, const std::string& format,
                                   const std::string& id) {
    std::vector<std::string> others;
    for (auto it = registry_.begin(); it != registry_.end(); ++it) {
        if (it.key().rfind("spool_", 0) != 0 || it.key() == "spool_" + id) {
            continue;
        }
        json& tags = it.value()["tags"];
        const auto before = tags.size();
        tags.erase(std::remove_if(tags.begin(), tags.end(),
                                  [&uid](const json& t) {
                                      return json_util::safe_string(t, "uid", "") == uid;
                                  }),
                   tags.end());
        if (tags.size() != before) {
            others.push_back(it.key().substr(6));
        }
    }
    for (const std::string& other : others) {
        bump(other);
    }
    json& tags = registry_["spool_" + id]["tags"];
    const bool held = std::any_of(tags.begin(), tags.end(), [&uid](const json& t) {
        return json_util::safe_string(t, "uid", "") == uid;
    });
    if (!held) {
        tags.push_back({{"uid", uid}, {"format", ascii_lower(format)}});
        bump(id);
    }
}

void LanetagMockProducer::prune_archived(const std::string& keep) {
    while (count_spools(true) > kMaxArchivedSpools) {
        std::string oldest;
        std::string oldest_stamp;
        for (auto it = registry_.begin(); it != registry_.end(); ++it) {
            const std::string id = it.key().substr(std::min<std::size_t>(6, it.key().size()));
            if (it.key().rfind("spool_", 0) != 0 || id == keep ||
                !json_util::safe_bool(it.value(), "archived", false)) {
                continue;
            }
            const std::string stamp = json_util::safe_string(it.value(), "updated", "");
            if (oldest.empty() || stamp < oldest_stamp ||
                (stamp == oldest_stamp && id_number(id) < id_number(oldest))) {
                oldest = id;
                oldest_stamp = stamp;
            }
        }
        if (oldest.empty()) {
            return;
        }
        registry_.erase("spool_" + oldest);
        drop_lane_entries(oldest);
        bump(oldest);
    }
}

json LanetagMockProducer::spools_reply(const json& params) const {
    const bool archived = json_util::safe_bool(params, "archived", false);
    const long now_revision = revision();
    const auto* since_param = json_util::find_member(params, "since");
    const auto since =
        since_param != nullptr ? json_util::read_integer(*since_param) : std::optional<int>();
    const bool full = !since || *since < log_base_ || *since > now_revision;
    const auto visible = [&](const std::string& id) {
        const auto it = registry_.find("spool_" + id);
        return it != registry_.end() && (archived || !json_util::safe_bool(*it, "archived", false));
    };
    std::set<long> ids;
    if (full) {
        for (auto it = registry_.begin(); it != registry_.end(); ++it) {
            if (it.key().rfind("spool_", 0) == 0) {
                ids.insert(id_number(it.key().substr(6)));
            }
        }
    } else {
        for (const auto& [rev, id] : changes_) {
            if (rev > *since && !id.empty()) {
                ids.insert(id_number(id));
            }
        }
    }
    json spools = json::array();
    json removed = json::array();
    for (const long id : ids) {
        const std::string key = std::to_string(id);
        if (visible(key)) {
            spools.push_back(registry_["spool_" + key]);
        } else if (!full) {
            removed.push_back(key);
        }
    }
    return {{"revision", now_revision},
            {"full", full},
            {"spools", spools},
            {"removed", removed},
            {"lanes", registry_["lanes"]}};
}

Reply LanetagMockProducer::registry_call(std::string_view endpoint, const json& params) {
    Reply reply;
    const bool readable = registry_mode_ == RegistryMode::Active ||
                          registry_mode_ == RegistryMode::Spoolman ||
                          registry_mode_ == RegistryMode::OtherOwner;
    const bool read_only = endpoint == "spools" || endpoint == "spool";
    if (endpoint == "export_spoolman") {
        if (registry_mode_ != RegistryMode::Spoolman) {
            return refuse("export needs Spoolman to be configured");
        }
        return export_spoolman(params);
    }
    if (read_only ? !readable : registry_mode_ != RegistryMode::Active) {
        return refuse("the registry is not active");
    }
    if (endpoint == "spools") {
        reply.result = spools_reply(params);
        return reply;
    }
    if (endpoint == "spool_set") {
        return spool_set(params);
    }
    const json* id_param = json_util::find_member(params, "id");
    const std::string id = is_id(id_param) ? id_param->get<std::string>() : "";
    const bool exists = !id.empty() && registry_.contains("spool_" + id);
    if (endpoint == "spool_lane") {
        const std::string lane = json_util::safe_string(params, "lane", "");
        if (!lane_status::is_lane_name(lane)) {
            return refuse("no lane " + lane);
        }
        if (id_param != nullptr && !id_param->is_null() && !exists) {
            return refuse("no spool " + (id_param->is_string() ? id : id_param->dump()));
        }
        set_lane(lane, exists ? id : "");
        return reply;
    }
    if (!exists) {
        return refuse("no spool " + (id_param != nullptr ? id_param->dump() : std::string("")));
    }
    if (endpoint == "spool") {
        reply.result = {{"spool", registry_["spool_" + id]}};
    } else if (endpoint == "spool_archive") {
        const json* flag = json_util::find_member(params, "archived");
        if (flag == nullptr || !flag->is_boolean()) {
            return refuse("archived must be a bool");
        }
        if (flag->get<bool>() && count_spools(true) >= kMaxArchivedSpools) {
            prune_archived(id);
        }
        if (!flag->get<bool>() && count_spools(false) >= kMaxActiveSpools) {
            return refuse("the registry holds " + std::to_string(kMaxActiveSpools) + " spools");
        }
        registry_["spool_" + id]["archived"] = flag->get<bool>();
        if (flag->get<bool>()) {
            drop_lane_entries(id);
        }
        bump(id);
    } else {
        registry_.erase("spool_" + id);
        drop_lane_entries(id);
        bump(id);
    }
    return reply;
}

Reply LanetagMockProducer::spool_set(const json& params) {
    const json* id_param = json_util::find_member(params, "id");
    const json* set = json_util::find_member(params, "set");
    if (set == nullptr) {
        return refuse("set is missing");
    }
    const bool creating = id_param == nullptr || id_param->is_null();
    if (!creating && !is_id(id_param)) {
        return refuse("bad spool id");
    }
    std::string id = creating ? "" : id_param->get<std::string>();
    if (!creating && !registry_.contains("spool_" + id)) {
        return refuse("no spool " + id);
    }
    if (creating && count_spools(false) >= kMaxActiveSpools) {
        return refuse("the registry holds " + std::to_string(kMaxActiveSpools) + " spools");
    }
    json record = creating ? blank_record("0", iso_now()) : registry_["spool_" + id];
    std::set<std::string> new_uids;
    if (const std::string bad = merge_edit(record, *set, new_uids); !bad.empty()) {
        return refuse(bad);
    }
    if (creating) {
        id = std::to_string(json_util::safe_int(registry_["meta"], "next_id", 1));
        registry_["meta"]["next_id"] = static_cast<int>(id_number(id)) + 1;
        record["id"] = id;
    }
    registry_["spool_" + id] = record;
    for (const std::string& uid : new_uids) {
        std::vector<std::string> others;
        for (auto it = registry_.begin(); it != registry_.end(); ++it) {
            if (it.key().rfind("spool_", 0) != 0 || it.key() == "spool_" + id) {
                continue;
            }
            json& tags = it.value()["tags"];
            const auto before = tags.size();
            tags.erase(std::remove_if(tags.begin(), tags.end(),
                                      [&uid](const json& t) {
                                          return json_util::safe_string(t, "uid", "") == uid;
                                      }),
                       tags.end());
            if (tags.size() != before) {
                others.push_back(it.key().substr(6));
            }
        }
        for (const std::string& other : others) {
            bump(other);
        }
    }
    bump(id);
    Reply reply;
    reply.result = {
        {"spool", registry_["spool_" + id]}, {"spool_ref", ref_of(id)}, {"revision", revision()}};
    return reply;
}

Reply LanetagMockProducer::create_registry_spool() {
    const std::string uid = json_util::safe_string(last_, "uid", "");
    if (!spool_with_tag(uid).empty()) {
        return refuse("tag " + uid + " already has a spool");
    }
    if (count_spools(false) >= kMaxActiveSpools) {
        return refuse("the registry holds " + std::to_string(kMaxActiveSpools) + " spools");
    }
    const json* scan = json_util::find_object(last_, "filament");
    const json none = json::object();
    const json& f = scan != nullptr ? *scan : none;
    const std::string id = std::to_string(json_util::safe_int(registry_["meta"], "next_id", 1));
    registry_["meta"]["next_id"] = static_cast<int>(id_number(id)) + 1;

    json record = blank_record(id, iso_now());
    const std::string material = json_util::safe_string(f, "material", "") != ""
                                     ? json_util::safe_string(f, "material", "")
                                     : json_util::safe_string(last_, "material", "");
    json& fil = record["filament"];
    if (!material.empty()) {
        fil["material"] = material;
    }
    fil["density"] = density_of(material);
    const double diameter = json_util::safe_double(f, "diameter", 1.75);
    fil["diameter"] = diameter > 0.0 ? diameter : 1.75;
    const std::string title = json_util::safe_string(last_, "title", "");
    if (!title.empty()) {
        fil["name"] = title;
    }
    const std::string color =
        ascii_upper(json_util::safe_string(f, "color", json_util::safe_string(last_, "color", "")));
    if (is_color_hex(color)) {
        fil["color_hex"] = color;
    }
    if (const auto* extra = json_util::find_array(f, "extra_colors"); extra && !extra->empty()) {
        std::string list = fil["color_hex"].is_string() ? fil["color_hex"].get<std::string>() : "";
        for (const json& c : *extra) {
            if (c.is_string() && is_color_hex(ascii_upper(c.get<std::string>()))) {
                list += (list.empty() ? "" : ",") + ascii_upper(c.get<std::string>());
            }
        }
        fil["multi_color_hexes"] = list;
    }
    const std::string brand = json_util::safe_string(f, "brand", "");
    if (!brand.empty()) {
        fil["vendor"] = {{"name", brand}, {"empty_spool_weight", nullptr}};
    }
    if (const auto* w = json_util::find_member(f, "weight"); w && is_weight(*w)) {
        fil["weight"] = *w;
        record["initial_weight"] = *w;
    }
    const auto lo = json_util::safe_int(f, "nozzle_min", 0);
    const auto hi = json_util::safe_int(f, "nozzle_max", 0);
    if (lo > 0 && hi >= lo) {
        fil["settings_extruder_temp"] = (lo + hi) / 2;
    }
    if (const auto bed = json_util::safe_int(f, "bed_temp", 0); bed > 0) {
        fil["settings_bed_temp"] = bed;
    }
    registry_["spool_" + id] = record;
    bump(id);
    if (!uid.empty()) {
        link_tag(uid, json_util::safe_string(last_, "format", ""), id);
    }
    last_["spool_ref"] = ref_of(id);
    Reply reply;
    reply.result = {{"spool", nullptr}, {"spool_ref", ref_of(id)}, {"scan", last_}};
    return reply;
}

Reply LanetagMockProducer::assign_registry(const std::string& lane, Reply reply) {
    const std::string held = spool_with_tag(json_util::safe_string(last_, "uid", ""));
    if (!held.empty() && !lane.empty()) {
        set_lane(lane, held);
    }
    reply.result["spool"] = nullptr;
    reply.result["spool_ref"] = held.empty() ? json(nullptr) : ref_of(held);
    return reply;
}

Reply LanetagMockProducer::consumed_registry(const json& params, const std::string& uid) {
    const std::string lane = json_util::safe_string(params, "lane", "");
    if (!lane_status::is_lane_name(lane)) {
        return refuse("no lane " + lane);
    }
    const json* spool = json_util::find_member(params, "spool");
    std::string id;
    if (spool != nullptr && spool->is_object() &&
        json_util::safe_string(*spool, "tracker", "") == "local") {
        const json* ref_id = json_util::find_member(*spool, "id");
        if (!is_id(ref_id) || !registry_.contains("spool_" + ref_id->get<std::string>())) {
            return refuse("no such spool");
        }
        id = ref_id->get<std::string>();
    }
    if (!id.empty() && !uid.empty()) {
        link_tag(uid, json_util::safe_string(last_, "format", ""), id);
    }
    if (!id.empty() || spool == nullptr || spool->is_null()) {
        set_lane(lane, id);
    }
    close_pending();
    Reply reply;
    reply.result = {{"uid", uid},
                    {"spool", nullptr},
                    {"bind", !id.empty()},
                    {"spool_ref", id.empty() ? json(nullptr) : ref_of(id)}};
    return reply;
}

Reply LanetagMockProducer::export_spoolman(const json& params) {
    if (export_.is_object() && export_["state"] == "running") {
        return refuse("an export is running");
    }
    std::set<std::string> wanted;
    if (const auto* ids = json_util::find_member(params, "ids")) {
        if (!ids->is_array()) {
            return refuse("ids must be a list");
        }
        for (const json& id : *ids) {
            if (!is_id(&id)) {
                return refuse("bad spool id " + id.dump());
            }
            wanted.insert(id.get<std::string>());
        }
    }
    export_queue_.clear();
    std::vector<long> ids;
    for (auto it = registry_.begin(); it != registry_.end(); ++it) {
        if (it.key().rfind("spool_", 0) == 0 && field(it.value(), "exported").is_null()) {
            ids.push_back(id_number(it.key().substr(6)));
        }
    }
    std::sort(ids.begin(), ids.end());
    for (const long id : ids) {
        const std::string key = std::to_string(id);
        if (wanted.empty() || wanted.count(key) != 0) {
            export_queue_.push_back(key);
        }
    }
    export_clock_ = 0.0;
    export_ = {{"state", export_queue_.empty() ? "done" : "running"},
               {"done", 0},
               {"total", export_queue_.size()},
               {"message", ""}};
    Reply reply;
    reply.result = {{"total", export_queue_.size()}};
    return reply;
}

void LanetagMockProducer::step_export(double seconds) {
    if (!export_.is_object() || export_["state"] != "running") {
        return;
    }
    export_clock_ += seconds;
    while (export_clock_ >= kExportStepS && !export_queue_.empty()) {
        export_clock_ -= kExportStepS;
        const std::string id = export_queue_.front();
        export_queue_.erase(export_queue_.begin());
        if (const auto it = registry_.find("spool_" + id); it != registry_.end()) {
            (*it)["exported"] = {{"tracker", "spoolman"},
                                 {"id", std::to_string(next_export_id_++)}};
            (*it)["archived"] = true;
            bump(id);
        }
        export_["done"] = export_["done"].get<int>() + 1;
    }
    if (export_queue_.empty()) {
        export_["state"] = "done";
    }
}

} // namespace helix::mock
