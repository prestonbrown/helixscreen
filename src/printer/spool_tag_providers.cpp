// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_tag_providers.h"

#include "json_utils.h"
#include "lane_status_parse.h"
#include "local_spool_ref.h"
#include "material_temp_limits.h"
#include "printer_discovery.h"
#include "utf8_validation.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cctype>
#include <cmath>

#include "hv/json.hpp"

namespace helix::spool_tags {
namespace {

/// One row per tag source HelixScreen talks to natively. The only place that names a
/// source's Klipper object, its endpoints or the client id this build leases under.
struct Provider {
    const char* object;        ///< Klipper status object, also the endpoint prefix
    const char* lease_client;  ///< client id this build holds the prompt under
    const char* endpoints[14]; ///< per Call, in enum order
};

// lanetag-klipper (DIEHARDave/lanetag-klipper), contract 1.x: lane-status-spec
// REFERENCE.md Part D §1.
const Provider kProviders[] = {
    {"lanetag_klipper",
     "helixscreen-native",
     {"screen", "assign", "consumed", "cancel", "rescan", "prompt", "create_spool", "spools",
      "spool", "spool_set", "spool_lane", "spool_archive", "spool_delete", "export_spoolman"}},
};

static_assert(static_cast<int>(Call::ExportSpoolman) + 1 == 14,
              "every Call has an endpoint name in each row");

constexpr int kProviderCount = static_cast<int>(sizeof(kProviders) / sizeof(kProviders[0]));

/// The longest UID kept, in hex digits: a 10-byte NFC UID is 20, an ISO 15693 one 16.
constexpr std::size_t kMaxUidHex = 32;
/// The heaviest spool a tag may state, grams: anything past it is a misread.
constexpr float kMaxSpoolGrams = 20000.0f;
/// The most modifiers or extra colors kept from one tag.
constexpr std::size_t kMaxListItems = 8;
/// The most slots kept from one offer: more than any filament system this build drives.
constexpr std::size_t kMaxChoices = 64;

bool has_object(const PrinterDiscovery& hw, const char* name) {
    const auto& objects = hw.printer_objects();
    return std::find(objects.begin(), objects.end(), name) != objects.end();
}

std::string tag_text(const nlohmann::json* v) {
    return v != nullptr && v->is_string() ? clean_text(v->get_ref<const std::string&>()) : "";
}

std::optional<uint32_t> color_of(const nlohmann::json* v) {
    if (v == nullptr || !v->is_string()) {
        return std::nullopt;
    }
    return parse_rgb(v->get_ref<const std::string&>());
}

/// A whole number inside [lo, hi], else nullopt.
std::optional<int> int_in(const nlohmann::json* v, int lo, int hi) {
    if (v == nullptr) {
        return std::nullopt;
    }
    const auto n = json_util::read_integer(*v);
    if (!n || *n < lo || *n > hi) {
        return std::nullopt;
    }
    return n;
}

bool bool_of(const nlohmann::json* v) {
    return v != nullptr && v->is_boolean() && v->get<bool>();
}

/// Upper-case hex of up to kMaxUidHex digits, else "".
std::string uid_of(const nlohmann::json* v) {
    if (v == nullptr || !v->is_string()) {
        return "";
    }
    const std::string& s = v->get_ref<const std::string&>();
    if (s.empty() || s.size() > kMaxUidHex) {
        return "";
    }
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) {
            return "";
        }
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    return out;
}

/// A `{tracker, id}` ref: a short lower-case tracker name and an id of letters, digits, '_'
/// and '-'. Anything else reads as no ref.
std::optional<lane_tags::SpoolRef> read_spool_ref(const nlohmann::json* v) {
    if (v == nullptr || !v->is_object()) {
        return std::nullopt;
    }
    const auto* tracker = json_util::find_member(*v, "tracker");
    const auto* id = json_util::find_member(*v, "id");
    if (tracker == nullptr || id == nullptr || !tracker->is_string() || !id->is_string()) {
        return std::nullopt;
    }
    const std::string& t = tracker->get_ref<const std::string&>();
    const std::string& i = id->get_ref<const std::string&>();
    const auto in = [](const std::string& s, std::size_t max, bool upper_ok) {
        return !s.empty() && s.size() <= max && std::all_of(s.begin(), s.end(), [upper_ok](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                   (upper_ok && c >= 'A' && c <= 'Z');
        });
    };
    if (!in(t, 32, false) || !in(i, 64, true)) {
        return std::nullopt;
    }
    return lane_tags::SpoolRef{t, i};
}

RegistryState read_registry_state(const nlohmann::json& v) {
    if (!v.is_string()) {
        return RegistryState::Unavailable;
    }
    const std::string& s = v.get_ref<const std::string&>();
    if (s == "off") {
        return RegistryState::Off;
    }
    if (s == "active") {
        return RegistryState::Active;
    }
    if (s == "spoolman") {
        return RegistryState::Spoolman;
    }
    if (s == "other_owner") {
        return RegistryState::OtherOwner;
    }
    return RegistryState::Unavailable;
}

std::optional<RegistryExport> read_registry_export(const nlohmann::json& v) {
    if (!v.is_object()) {
        return std::nullopt;
    }
    const auto* state = json_util::find_member(v, "state");
    if (state == nullptr || !state->is_string()) {
        return std::nullopt;
    }
    RegistryExport out;
    const std::string& s = state->get_ref<const std::string&>();
    if (s == "running") {
        out.phase = RegistryExport::Phase::Running;
    } else if (s == "done") {
        out.phase = RegistryExport::Phase::Done;
    } else if (s == "failed") {
        out.phase = RegistryExport::Phase::Failed;
    } else {
        return std::nullopt;
    }
    constexpr int kMostSpools = 100000;
    out.total = int_in(json_util::find_member(v, "total"), 0, kMostSpools).value_or(0);
    out.done =
        std::min(int_in(json_util::find_member(v, "done"), 0, kMostSpools).value_or(0), out.total);
    out.message = tag_text(json_util::find_member(v, "message"));
    return out;
}

ScanFilament read_filament(const nlohmann::json& f) {
    using settings::kMaterialBedMaxC;
    using settings::kMaterialNozzleMaxC;
    using settings::kMaterialNozzleMinC;
    ScanFilament out;
    out.brand = tag_text(json_util::find_member(f, "brand"));
    out.name = tag_text(json_util::find_member(f, "name"));
    if (const auto* mods = json_util::find_member(f, "modifiers"); mods && mods->is_array()) {
        for (const auto& m : *mods) {
            if (out.modifiers.size() == kMaxListItems) {
                break;
            }
            if (std::string t = tag_text(&m); !t.empty()) {
                out.modifiers.push_back(std::move(t));
            }
        }
    }
    if (const auto* extra = json_util::find_member(f, "extra_colors"); extra && extra->is_array()) {
        for (const auto& c : *extra) {
            if (out.extra_colors.size() == kMaxListItems) {
                break;
            }
            if (const auto rgb = color_of(&c)) {
                out.extra_colors.push_back(*rgb);
            }
        }
    }
    out.nozzle_min_c =
        int_in(json_util::find_member(f, "nozzle_min"), kMaterialNozzleMinC, kMaterialNozzleMaxC);
    out.nozzle_max_c =
        int_in(json_util::find_member(f, "nozzle_max"), kMaterialNozzleMinC, kMaterialNozzleMaxC);
    out.bed_c = int_in(json_util::find_member(f, "bed_temp"), 0, kMaterialBedMaxC);
    if (const auto* w = json_util::find_member(f, "weight"); w && w->is_number()) {
        const float g = w->get<float>();
        if (std::isfinite(g) && g > 0.0f && g <= kMaxSpoolGrams) {
            out.weight_g = g;
        }
    }
    return out;
}

std::optional<Scan> read_scan(const nlohmann::json& v) {
    if (!v.is_object()) {
        return std::nullopt;
    }
    Scan s;
    s.uid = uid_of(json_util::find_member(v, "uid"));
    s.tag_kind = tag_text(json_util::find_member(v, "tag"));
    s.format = tag_text(json_util::find_member(v, "format"));
    s.title = tag_text(json_util::find_member(v, "title"));
    s.material = tag_text(json_util::find_member(v, "material"));
    s.color_rgb = color_of(json_util::find_member(v, "color"));
    s.spoolman_id = int_in(json_util::find_member(v, "spool_id"), 1, INT32_MAX);
    s.spool_ref = read_spool_ref(json_util::find_member(v, "spool_ref"));
    if (const auto* t = json_util::find_member(v, "time"); t && t->is_number()) {
        const double d = t->get<double>();
        s.time = std::isfinite(d) ? d : 0.0;
    }
    if (const auto* f = json_util::find_object(v, "filament")) {
        s.filament = read_filament(*f);
    }
    return s;
}

std::optional<Choices> read_choices(const nlohmann::json& v) {
    if (!v.is_object()) {
        return std::nullopt;
    }
    Choices c;
    c.hint = tag_text(json_util::find_member(v, "hint"));
    c.create_spool = bool_of(json_util::find_member(v, "create_spool"));
    if (const auto* slots = json_util::find_member(v, "slots"); slots && slots->is_array()) {
        for (const auto& item : *slots) {
            if (c.slots.size() == kMaxChoices) {
                break;
            }
            if (!item.is_object()) {
                continue;
            }
            const auto slot = int_in(json_util::find_member(item, "slot"), 0, INT32_MAX);
            if (!slot) {
                continue; // a choice no assign call could name
            }
            Choice ch;
            ch.slot = *slot;
            if (const auto* lane = json_util::find_member(item, "lane");
                lane && lane->is_string() &&
                lane_status::is_lane_name(lane->get_ref<const std::string&>())) {
                ch.lane = lane->get<std::string>();
            }
            ch.label = tag_text(json_util::find_member(item, "label"));
            ch.material = tag_text(json_util::find_member(item, "material"));
            ch.color_rgb = color_of(json_util::find_member(item, "color"));
            ch.loaded = bool_of(json_util::find_member(item, "loaded"));
            c.slots.push_back(std::move(ch));
        }
    }
    return c;
}

std::optional<WriteJob> read_write(const nlohmann::json& v) {
    if (!v.is_object()) {
        return std::nullopt;
    }
    const auto* state = json_util::find_member(v, "state");
    if (state == nullptr || !state->is_string()) {
        return std::nullopt;
    }
    WriteJob w;
    const std::string& s = state->get_ref<const std::string&>();
    if (s == "waiting") {
        w.state = WriteState::Waiting;
    } else if (s == "done") {
        w.state = WriteState::Done;
    } else if (s == "failed") {
        w.state = WriteState::Failed;
    } else {
        return std::nullopt;
    }
    w.title = tag_text(json_util::find_member(v, "title"));
    w.format = tag_text(json_util::find_member(v, "format"));
    w.message = tag_text(json_util::find_member(v, "message"));
    return w;
}

/// Fold one row's object delta into @p s: each key present replaces its field.
void fold(ScanState& s, const nlohmann::json& d) {
    if (const auto* v = json_util::find_member(d, "contract")) {
        s.contract = v->is_string() ? clean_text(v->get_ref<const std::string&>()) : "";
    }
    if (const auto* v = json_util::find_member(d, "enabled")) {
        s.enabled = bool_of(v);
    }
    if (const auto* v = json_util::find_member(d, "reader")) {
        s.reader = tag_text(v);
    }
    if (const auto* v = json_util::find_member(d, "state")) {
        s.reader_state = tag_text(v);
    }
    if (const auto* v = json_util::find_member(d, "error")) {
        s.reader_error = tag_text(v);
    }
    if (const auto* v = json_util::find_member(d, "pending")) {
        s.pending = bool_of(v);
    }
    if (const auto* v = json_util::find_member(d, "last")) {
        s.last = read_scan(*v);
    }
    if (const auto* v = json_util::find_member(d, "screen")) {
        s.screen = tag_text(v);
    }
    if (const auto* v = json_util::find_member(d, "choices")) {
        s.choices = read_choices(*v);
    }
    if (const auto* v = json_util::find_member(d, "write")) {
        s.write = read_write(*v);
    }
    if (const auto* v = json_util::find_member(d, "slot_reader")) {
        s.slot_reader = bool_of(v);
    }
    if (const auto* v = json_util::find_member(d, "pa_override")) {
        s.pa_override = bool_of(v);
    }
    if (const auto* v = json_util::find_member(d, "registry")) {
        s.registry = read_registry_state(*v);
    }
    if (const auto* v = json_util::find_member(d, "registry_revision")) {
        s.registry_revision = int_in(v, 0, INT32_MAX);
    }
    if (const auto* v = json_util::find_member(d, "registry_export")) {
        s.registry_export = read_registry_export(*v);
    }
}

const Provider* row(const ScanState& state) {
    if (state.provider < 0 || state.provider >= kProviderCount) {
        return nullptr;
    }
    return &kProviders[state.provider];
}

} // namespace

bool contract_supported(std::string_view contract) {
    const auto dot = contract.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 == contract.size()) {
        return false;
    }
    const auto digits = [](std::string_view part) {
        return std::all_of(part.begin(), part.end(),
                           [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
    };
    return contract.substr(0, dot) == "1" && digits(contract.substr(dot + 1));
}

bool active(const ScanState& state) {
    return row(state) != nullptr && contract_supported(state.contract);
}

bool handles_object(const ScanState& state, std::string_view object) {
    return active(state) && object == row(state)->object;
}

nlohmann::json required_status_objects(const PrinterDiscovery& hw) {
    nlohmann::json out = nlohmann::json::object();
    for (const auto& p : kProviders) {
        if (has_object(hw, p.object)) {
            out[p.object] = nullptr;
        }
    }
    return out;
}

bool present(const PrinterDiscovery& hw) {
    return std::any_of(std::begin(kProviders), std::end(kProviders),
                       [&hw](const Provider& p) { return has_object(hw, p.object); });
}

bool apply(ScanState& state, const nlohmann::json& status) {
    if (!status.is_object()) {
        return false;
    }
    for (int i = 0; i < kProviderCount; ++i) {
        const auto* delta = json_util::find_object(status, kProviders[i].object);
        if (delta == nullptr) {
            continue;
        }
        if (state.provider != i) {
            state = ScanState{};
            state.provider = i;
        }
        fold(state, *delta);
        return true;
    }
    return false;
}

std::string method(const ScanState& state, Call call) {
    const Provider* p = row(state);
    if (p == nullptr) {
        return "";
    }
    return std::string("printer.") + p->object + "." + p->endpoints[static_cast<int>(call)];
}

std::string lease_client(const ScanState& state) {
    const Provider* p = row(state);
    return p != nullptr ? p->lease_client : "";
}

nlohmann::json lease_params(const ScanState& state, int seconds) {
    return {{"client", lease_client(state)}, {"lease", std::max(0, seconds)}};
}

nlohmann::json assign_params(int slot) {
    return {{"slot", slot}};
}

nlohmann::json consumed_params(const std::string& lane, const std::string& uid,
                               const std::optional<lane_tags::SpoolRef>& spool) {
    nlohmann::json params = {{"lane", lane}};
    if (!uid.empty()) {
        params["uid"] = uid;
    }
    params["spool"] = spool ? nlohmann::json{{"tracker", spool->tracker}, {"id", spool->id}}
                            : nlohmann::json(nullptr);
    return params;
}

nlohmann::json create_spool_params(const std::string& uid) {
    nlohmann::json params = nlohmann::json::object();
    if (!uid.empty()) {
        params["uid"] = uid;
    }
    return params;
}

nlohmann::json rescan_params(std::optional<int> slot) {
    nlohmann::json params = nlohmann::json::object();
    if (slot) {
        params["slot"] = *slot;
    }
    return params;
}

nlohmann::json empty_params() {
    return nlohmann::json::object();
}

nlohmann::json spools_params(std::optional<int> since, bool archived) {
    nlohmann::json params = nlohmann::json::object();
    if (since) {
        params["since"] = *since;
    }
    if (archived) {
        params["archived"] = true;
    }
    return params;
}

nlohmann::json spool_params(const std::string& id) {
    return {{"id", id}};
}

nlohmann::json spool_set_params(const std::optional<std::string>& id, const nlohmann::json& set) {
    nlohmann::json params = {{"set", set}};
    // The owner works out used_weight from a remaining or gross weight; a client's copy of
    // it may already be out of date.
    if (params["set"].is_object()) {
        params["set"].erase("used_weight");
    }
    if (id) {
        params["id"] = *id;
    }
    return params;
}

nlohmann::json spool_lane_params(const std::string& lane, const std::optional<std::string>& id) {
    return {{"lane", lane}, {"id", id ? nlohmann::json(*id) : nlohmann::json(nullptr)}};
}

nlohmann::json spool_archive_params(const std::string& id, bool archived) {
    return {{"id", id}, {"archived", archived}};
}

nlohmann::json export_params(const std::vector<std::string>& ids) {
    nlohmann::json params = nlohmann::json::object();
    if (!ids.empty()) {
        params["ids"] = ids;
    }
    return params;
}

std::optional<lane_tags::SpoolRef> reply_spool_ref(const nlohmann::json& reply) {
    return read_spool_ref(json_util::find_member(reply, "spool_ref"));
}

PickPlan plan_pick(const ScanState& state, const std::string& lane) {
    if (lane.empty() || !state.choices) {
        return {};
    }
    for (const auto& choice : state.choices->slots) {
        if (choice.lane == lane) {
            return {true, choice.slot};
        }
    }
    return {};
}

ams::TagReading tag_reading_from(const Scan& scan) {
    ams::TagReading r;
    if (!scan.material.empty()) {
        r.material = scan.material;
    }
    r.color_rgb = scan.color_rgb;
    r.spoolman_id = scan.spoolman_id;
    if (!scan.filament) {
        return r;
    }
    const ScanFilament& f = *scan.filament;
    if (!f.brand.empty()) {
        r.brand = f.brand;
    }
    if (!f.name.empty()) {
        r.product_name = f.name;
    }
    if (scan.color_rgb && !f.extra_colors.empty()) {
        r.multi_color_hexes = fmt::format("#{:06X}", *scan.color_rgb);
        for (const uint32_t c : f.extra_colors) {
            r.multi_color_hexes += fmt::format(",#{:06X}", c);
        }
    }
    r.nozzle_temp_min = f.nozzle_min_c;
    r.nozzle_temp_max = f.nozzle_max_c;
    r.bed_temp = f.bed_c;
    r.total_weight_g = f.weight_g;
    return r;
}

std::optional<ams::TagReading> assigned_tag_reading(const SlotInfo& slot,
                                                    const std::optional<Scan>& scan) {
    if (!scan || slot.status == SlotStatus::EMPTY) {
        return std::nullopt;
    }
    const LinkedSpool scanned =
        scan->spoolman_id
            ? LinkedSpool::spoolman(*scan->spoolman_id)
            : LinkedSpool::local(spool_registry::local_id(scan->spool_ref).value_or(0));
    if (spool_link_of(slot) != scanned) {
        return std::nullopt;
    }
    return tag_reading_from(*scan);
}

std::string clean_text(std::string_view text) {
    std::string out;
    out.reserve(std::min(text.size(), kMaxTextBytes));
    std::size_t i = 0;
    while (i < text.size()) {
        const auto seq = text_io::decode_utf8(text, i);
        if (!seq) {
            return "";
        }
        const bool control = seq->codepoint < 0x20 || seq->codepoint == 0x7F ||
                             (seq->codepoint >= 0x80 && seq->codepoint < 0xA0);
        if (!control) {
            if (out.size() + seq->length > kMaxTextBytes) {
                break;
            }
            out.append(text.substr(i, seq->length));
        }
        i += seq->length;
    }
    return out;
}

std::optional<uint32_t> parse_rgb(std::string_view hex) {
    if (hex.size() != 6) {
        return std::nullopt;
    }
    uint32_t rgb = 0;
    for (const char c : hex) {
        const auto u = static_cast<unsigned char>(c);
        if (!std::isxdigit(u)) {
            return std::nullopt;
        }
        rgb = (rgb << 4) |
              static_cast<uint32_t>(std::isdigit(u) ? u - '0' : std::tolower(u) - 'a' + 10);
    }
    return rgb;
}

} // namespace helix::spool_tags
