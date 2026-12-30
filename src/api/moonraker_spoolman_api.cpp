// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "moonraker_spoolman_api.h"

#include "core/text_io.h"
#include "hv/hurl.h"
#include "i_moonraker_client.h"
#include "json_utils.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <mutex>
#include <string>
#include <unordered_set>

using namespace helix;

// Aliases for json_utils.h helpers
using helix::json_util::safe_double;
using helix::json_util::safe_float;
using helix::json_util::safe_int;
using helix::json_util::safe_string;

// Bring the header-declared parser into this translation unit's unqualified
// scope so the in-file call sites below stay unchanged.
using helix::spoolman_detail::parse_spool_info;

// Helper to parse a Spoolman spool JSON object into SpoolInfo.
// Non-static + declared in the header so tests can exercise the real parser (#1087).
SpoolInfo helix::spoolman_detail::parse_spool_info(const nlohmann::json& spool_json) {
    SpoolInfo info;

    info.id = safe_int(spool_json, "id", 0);
    info.archived = json_util::safe_bool(spool_json, "archived", false);
    info.remaining_weight_g = safe_double(spool_json, "remaining_weight");
    info.initial_weight_g = safe_double(spool_json, "initial_weight");
    info.spool_weight_g = safe_double(spool_json, "spool_weight");
    info.price = safe_double(spool_json, "price");
    info.lot_nr = safe_string(spool_json, "lot_nr");
    info.comment = safe_string(spool_json, "comment");
    info.location = safe_string(spool_json, "location");
    info.last_used = safe_string(spool_json, "last_used");
    info.registered = safe_string(spool_json, "registered");

    if (const json* extra = json_util::find_object(spool_json, "extra")) {
        info.color_name = helix::spoolman_detail::parse_extra_color_name(*extra);
    }

    // used_weight for fallback initial weight calculation
    double used_weight_g = safe_double(spool_json, "used_weight");

    // Length is in mm from Spoolman, convert to meters
    double remaining_length_mm = safe_double(spool_json, "remaining_length");
    info.remaining_length_m = remaining_length_mm / 1000.0;

    // Parse nested filament object
    if (const json* filament_json = json_util::find_object(spool_json, "filament")) {
        const auto& filament = *filament_json;

        info.filament_id = safe_int(filament, "id", 0);
        info.material = safe_string(filament, "material");
        info.filament_name = safe_string(filament, "name");
        info.filament_price = safe_double(filament, "price");
        info.filament_weight_g = safe_double(filament, "weight");
        info.filament_spool_weight_g = safe_double(filament, "spool_weight");
        info.color_hex = safe_string(filament, "color_hex");
        info.multi_color_hexes = safe_string(filament, "multi_color_hexes");
        info.multi_color_direction = safe_string(filament, "multi_color_direction");

        // Spoolman stores one temperature per filament, not a range, and
        // serializes it as present-but-null when unset; safe_int null-guards
        // each read. The single value is both ends of the range
        // apply_spool_to_slot() copies onto a slot's nozzle and bed.
        info.nozzle_temp_recommended = safe_int(filament, "settings_extruder_temp", 0);
        info.bed_temp_recommended = safe_int(filament, "settings_bed_temp", 0);
        info.nozzle_temp_min = info.nozzle_temp_max = info.nozzle_temp_recommended;
        info.bed_temp_min = info.bed_temp_max = info.bed_temp_recommended;

        if (const json* extra = json_util::find_object(filament, "extra")) {
            if (auto k = parse_extra_number(*extra, kSpoolmanPaExtraKey)) {
                info.pressure_advance = static_cast<float>(*k);
            }
            info.orca_filament_id = helix::spoolman_detail::parse_extra_orca_filament_id(*extra);
            if (info.color_name.empty()) {
                info.color_name = helix::spoolman_detail::parse_extra_color_name(*extra);
            }
        }

        // Fallback: use filament definition weight when spool initial_weight is null/0.
        // Spoolman's initial_weight is optional; filament.weight is the canonical
        // net weight for this filament type.
        if (info.initial_weight_g <= 0) {
            info.initial_weight_g = safe_double(filament, "weight");
        }

        // Nested vendor
        if (const json* vendor = json_util::find_object(filament, "vendor")) {
            info.vendor = safe_string(*vendor, "name");
            info.vendor_id = safe_int(*vendor, "id", 0);
        }
    }

    // Final fallback: compute initial weight from remaining + used
    if (info.initial_weight_g <= 0 && used_weight_g > 0) {
        info.initial_weight_g = info.remaining_weight_g + used_weight_g;
    }

    return info;
}

std::optional<double> helix::spoolman_detail::parse_extra_number(const nlohmann::json& extra,
                                                                 const std::string& key) {
    if (!extra.is_object()) {
        return std::nullopt;
    }
    const auto* it = helix::json_util::find_member(extra, key);
    if (it == nullptr) {
        return std::nullopt;
    }
    if (it->is_number()) {
        return it->get<double>();
    }
    if (!it->is_string()) {
        return std::nullopt;
    }
    // The stored string is itself JSON: a bare number, or a quoted one for a
    // text field.
    const auto decoded = nlohmann::json::parse(it->get<std::string>(), nullptr, false);
    if (decoded.is_number()) {
        return decoded.get<double>();
    }
    if (decoded.is_string()) {
        return helix::text_io::parse_leading<double>(decoded.get<std::string>());
    }
    return std::nullopt;
}

std::string helix::spoolman_detail::parse_extra_orca_filament_id(const nlohmann::json& extra) {
    if (!extra.is_object()) {
        return {};
    }
    const auto* it = helix::json_util::find_member(extra, kSpoolmanOrcaIdExtraKey);
    if (it == nullptr || !it->is_string()) {
        return {};
    }
    const std::string& raw = it->get_ref<const std::string&>();
    const auto decoded = nlohmann::json::parse(raw, nullptr, false);
    std::string id = decoded.is_string() ? decoded.get<std::string>() : std::string{};
    if (is_usable_orca_filament_id(id)) {
        return id;
    }
    // Every poll reparses every linked spool, so a refused value is reported
    // the first time it is seen rather than once per fetch.
    static std::mutex s_logged_mutex;
    static std::unordered_set<std::string> s_logged;
    std::lock_guard<std::mutex> lock(s_logged_mutex);
    if (s_logged.insert(raw).second) {
        spdlog::debug("[Spoolman] Ignoring filament extra {}={}: not a usable OrcaSlicer id",
                      kSpoolmanOrcaIdExtraKey, raw);
    }
    return {};
}

namespace {

constexpr std::string_view kColorNameKey = "color_name";

/// The color name field @p key of an extra dict holds, empty when it holds none.
std::string color_name_field(std::string_view key, const nlohmann::json& value) {
    constexpr std::string_view kSuffix = "_color_name";
    const bool named = key == kColorNameKey || (key.size() > kSuffix.size() &&
                                                key.substr(key.size() - kSuffix.size()) == kSuffix);
    if (!named || !value.is_string()) {
        return {};
    }
    const auto decoded = nlohmann::json::parse(value.get_ref<const std::string&>(), nullptr, false);
    return decoded.is_string()
               ? std::string(helix::text_io::trim(decoded.get_ref<const std::string&>()))
               : std::string();
}

} // namespace

std::string helix::spoolman_detail::parse_extra_color_name(const nlohmann::json& extra) {
    if (!extra.is_object()) {
        return {};
    }
    std::string prefixed;
    for (auto it = extra.begin(); it != extra.end(); ++it) {
        std::string name = color_name_field(it.key(), *it);
        if (!name.empty() && it.key() == kColorNameKey) {
            return name;
        }
        if (prefixed.empty()) {
            prefixed = std::move(name);
        }
    }
    return prefixed;
}

bool helix::spoolman_detail::rename_extra_color(nlohmann::json& extra, const std::string& name) {
    if (!extra.is_object()) {
        return false;
    }
    bool renamed = false;
    for (auto it = extra.begin(); it != extra.end(); ++it) {
        if (!color_name_field(it.key(), *it).empty()) {
            *it = nlohmann::json(name).dump();
            renamed = true;
        }
    }
    return renamed;
}

std::string helix::spoolman_detail::encode_extra_number(const std::string& field_type,
                                                        double value) {
    const std::string number = fmt::format("{:.4f}", value);
    if (field_type == "text") {
        return nlohmann::json(number).dump();
    }
    return number;
}

std::optional<ExternalFilament>
helix::spoolman_detail::parse_external_filament(const nlohmann::json& filament_json) {
    if (!filament_json.is_object()) {
        return std::nullopt;
    }
    ExternalFilament f;
    f.id = safe_string(filament_json, "id");
    if (f.id.empty()) {
        return std::nullopt;
    }
    f.manufacturer = safe_string(filament_json, "manufacturer");
    f.name = safe_string(filament_json, "name");
    f.material = safe_string(filament_json, "material");
    f.color_hex = safe_string(filament_json, "color_hex");
    auto* hexes = helix::json_util::find_array(filament_json, "color_hexes");
    if (hexes != nullptr) {
        for (const auto& hex : *hexes) {
            if (hex.is_string()) {
                f.color_hexes.push_back(hex.get<std::string>());
            }
        }
    }
    f.multi_color_direction = safe_string(filament_json, "multi_color_direction");
    f.density = safe_float(filament_json, "density", 0.0f);
    f.diameter = safe_float(filament_json, "diameter", 0.0f);
    f.weight = safe_float(filament_json, "weight", 0.0f);
    f.spool_weight = safe_float(filament_json, "spool_weight", 0.0f);
    f.extruder_temp = safe_int(filament_json, "extruder_temp", 0);
    f.bed_temp = safe_int(filament_json, "bed_temp", 0);
    return f;
}

static VendorInfo parse_vendor_info(const nlohmann::json& vendor_json) {
    VendorInfo info;
    info.id = safe_int(vendor_json, "id", 0);
    info.name = safe_string(vendor_json, "name");
    return info;
}

static FilamentInfo parse_filament_info(const nlohmann::json& filament_json) {
    FilamentInfo info;
    info.id = safe_int(filament_json, "id", 0);
    info.material = safe_string(filament_json, "material");
    info.filament_name = safe_string(filament_json, "name");
    info.color_hex = safe_string(filament_json, "color_hex");
    info.multi_color_hexes = safe_string(filament_json, "multi_color_hexes");
    info.multi_color_direction = safe_string(filament_json, "multi_color_direction");
    info.density = safe_float(filament_json, "density", 0.0f);
    info.diameter = safe_float(filament_json, "diameter", 1.75f);
    info.weight = safe_float(filament_json, "weight", 0.0f);
    info.spool_weight = safe_float(filament_json, "spool_weight", 0.0f);
    // One temperature per filament in Spoolman; it is both ends of the range.
    info.nozzle_temp_min = info.nozzle_temp_max =
        safe_int(filament_json, "settings_extruder_temp", 0);
    info.bed_temp_min = info.bed_temp_max = safe_int(filament_json, "settings_bed_temp", 0);

    // Extract vendor_id from top-level field (always present in Spoolman response)
    info.vendor_id = safe_int(filament_json, "vendor_id", 0);

    // Nested vendor object (may override vendor_id, adds vendor_name)
    if (const json* vendor = json_util::find_object(filament_json, "vendor")) {
        info.vendor_id = safe_int(*vendor, "id", info.vendor_id);
        info.vendor_name = safe_string(*vendor, "name");
    }

    return info;
}

// MoonrakerSpoolmanAPI Implementation

MoonrakerSpoolmanAPI::MoonrakerSpoolmanAPI(IMoonrakerClient& client) : client_(client) {}

void MoonrakerSpoolmanAPI::get_spoolman_status(std::function<void(bool, int)> on_success,
                                               ErrorCallback on_error, bool silent) {
    spdlog::debug("[SpoolmanAPI] get_spoolman_status()");

    client_.send_jsonrpc(
        "server.spoolman.status", json::object(),
        [on_success](const json& response) {
            bool connected = false;
            int active_spool_id = 0;

            if (const json* reply = json_util::find_member(response, "result")) {
                const auto& result = *reply;
                connected = json_util::safe_bool(result, "spoolman_connected", false);
                active_spool_id = json_util::read_field<int>(result, "spool_id").value_or(0);
            }

            spdlog::debug("[SpoolmanAPI] Spoolman status: connected={}, active_spool={}", connected,
                          active_spool_id);

            if (on_success) {
                on_success(connected, active_spool_id);
            }
        },
        on_error, 0, silent);
}

void MoonrakerSpoolmanAPI::get_spoolman_spools(SpoolListCallback on_success,
                                               ErrorCallback on_error) {
    spdlog::debug("[SpoolmanAPI] get_spoolman_spools()");

    // Use Moonraker's Spoolman proxy to GET /v1/spool
    json params;
    params["request_method"] = "GET";
    params["path"] = "/v1/spool?limit=1000";

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success](const json& response) {
            std::vector<SpoolInfo> spools;

            // The proxy returns the Spoolman response in "result"
            if (const json* result = json_util::find_array(response, "result")) {
                for (const auto& spool_json : *result) {
                    // Parse each spool independently: a single malformed entry
                    // must not abort the whole list (a null numeric field once
                    // threw type_error and left the picker stuck loading, #1087).
                    try {
                        spools.push_back(parse_spool_info(spool_json));
                    } catch (const std::exception& e) {
                        spdlog::warn("[SpoolmanAPI] Skipping unparseable spool: {}", e.what());
                    }
                }
            }

            sort_spools_by_recency(spools);

            spdlog::debug("[SpoolmanAPI] Got {} spools from Spoolman", spools.size());

            if (on_success) {
                on_success(spools);
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::get_spoolman_spool(int spool_id, SpoolCallback on_success,
                                              ErrorCallback on_error, bool silent) {
    spdlog::trace("[SpoolmanAPI] get_spoolman_spool({})", spool_id);

    // Use Moonraker's Spoolman proxy to GET /v1/spool/{id}
    json params;
    params["request_method"] = "GET";
    params["path"] = "/v1/spool/" + std::to_string(spool_id);

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, spool_id](const json& response) {
            if (const json* result = json_util::find_object(response, "result")) {
                SpoolInfo spool = parse_spool_info(*result);
                spdlog::trace("[SpoolmanAPI] Got spool {}: {} {}", spool_id, spool.vendor,
                              spool.material);
                if (on_success) {
                    on_success(spool);
                }
            } else {
                spdlog::debug("[SpoolmanAPI] Spool {} not found", spool_id);
                if (on_success) {
                    on_success(std::nullopt);
                }
            }
        },
        [on_success, on_error, spool_id](const MoonrakerError& err) {
            // Moonraker's proxy relays Spoolman's 404 for a deleted spool as a
            // not-found error. That is an answer ("no such spool"), not a
            // failure to reach the server.
            if (err.is_not_found()) {
                spdlog::debug("[SpoolmanAPI] Spool {} not found", spool_id);
                if (on_success) {
                    on_success(std::nullopt);
                }
                return;
            }
            if (on_error) {
                on_error(err);
            }
        },
        0, silent);
}

void MoonrakerSpoolmanAPI::get_spoolman_spool_record(
    int spool_id, std::function<void(const nlohmann::json&)> on_success, ErrorCallback on_error) {
    json params;
    params["request_method"] = "GET";
    params["path"] = "/v1/spool/" + std::to_string(spool_id);
    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, on_error](const json& response) {
            if (const json* result = json_util::find_object(response, "result")) {
                on_success(*result);
            } else if (on_error) {
                on_error(
                    MoonrakerError::unknown("Spoolman returned no spool", "server.spoolman.proxy"));
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::count_spoolman_filament_spools(int filament_id,
                                                          std::function<void(int)> on_success,
                                                          ErrorCallback on_error) {
    json params;
    params["request_method"] = "GET";
    params["path"] =
        "/v1/spool?filament.id=" + std::to_string(filament_id) + "&allow_archived=true";
    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [filament_id, on_success, on_error](const json& response) {
            const json* result = json_util::find_array(response, "result");
            if (!result) {
                if (on_error) {
                    on_error(MoonrakerError::unknown("Spoolman returned no spool list",
                                                     "server.spoolman.proxy"));
                }
                return;
            }
            // Counted here too: a server that ignores the filter answers with every spool.
            int count = 0;
            for (const auto& spool : *result) {
                const json* filament = json_util::find_object(spool, "filament");
                count += filament && safe_int(*filament, "id", 0) == filament_id ? 1 : 0;
            }
            on_success(count);
        },
        on_error);
}

void MoonrakerSpoolmanAPI::set_active_spool(int spool_id, SuccessCallback on_success,
                                            ErrorCallback on_error) {
    spdlog::debug("[SpoolmanAPI] set_active_spool({})", spool_id);

    // POST to server.spoolman.post_spool_id
    json params;
    params["spool_id"] = spool_id;

    client_.send_jsonrpc(
        "server.spoolman.post_spool_id", params,
        [on_success, spool_id](const json& /*response*/) {
            spdlog::debug("[SpoolmanAPI] Active spool set to {}", spool_id);
            if (on_success) {
                on_success();
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::get_spool_usage_history(
    int /*spool_id*/, std::function<void(const std::vector<FilamentUsageRecord>&)> /*on_success*/,
    ErrorCallback on_error) {
    spdlog::warn("[SpoolmanAPI] get_spool_usage_history() not yet implemented");
    if (on_error) {
        MoonrakerError err = MoonrakerError::unknown("Spoolman usage history not yet implemented");
        on_error(err);
    }
}

void MoonrakerSpoolmanAPI::update_spoolman_spool_weight(int spool_id, double remaining_weight_g,
                                                        SuccessCallback on_success,
                                                        ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Updating spool {} remaining weight to {:.1f}g", spool_id,
                 remaining_weight_g);

    nlohmann::json body;
    body["remaining_weight"] = remaining_weight_g;

    nlohmann::json params;
    params["request_method"] = "PATCH";
    params["path"] = "/v1/spool/" + std::to_string(spool_id);
    params["body"] = body;

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, spool_id](const json& /*response*/) {
            spdlog::debug("[SpoolmanAPI] Spool {} weight updated successfully", spool_id);
            if (on_success) {
                on_success();
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::update_spoolman_spool(int spool_id, const nlohmann::json& spool_data,
                                                 SuccessCallback on_success,
                                                 ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Updating spool {} with {} fields", spool_id, spool_data.size());

    nlohmann::json params;
    params["request_method"] = "PATCH";
    params["path"] = "/v1/spool/" + std::to_string(spool_id);
    params["body"] = spool_data;

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, spool_id](const json& /*response*/) {
            spdlog::debug("[SpoolmanAPI] Spool {} updated successfully", spool_id);
            if (on_success) {
                on_success();
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::update_spoolman_filament(int filament_id,
                                                    const nlohmann::json& filament_data,
                                                    SuccessCallback on_success,
                                                    ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Updating filament {} with {} fields", filament_id,
                 filament_data.size());

    nlohmann::json params;
    params["request_method"] = "PATCH";
    params["path"] = "/v1/filament/" + std::to_string(filament_id);
    params["body"] = filament_data;

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, filament_id](const json& /*response*/) {
            spdlog::debug("[SpoolmanAPI] Filament {} updated successfully", filament_id);
            if (on_success) {
                on_success();
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::set_spoolman_filament_extra_number(
    int filament_id, const std::string& key, const std::string& display_name, double value,
    SuccessCallback on_success, ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Setting filament {} extra '{}' to {}", filament_id, key, value);

    // Older Spoolman (0.22 among them) replaces a filament's whole extra dict on
    // PATCH, so the write carries every key the filament already has.
    auto patch = [this, filament_id, key, value, on_success,
                  on_error](const std::string& field_type) {
        json get_params;
        get_params["request_method"] = "GET";
        get_params["path"] = "/v1/filament/" + std::to_string(filament_id);
        client_.send_jsonrpc(
            "server.spoolman.proxy", get_params,
            [this, filament_id, key, value, field_type, on_success,
             on_error](const json& response) {
                // Without the filament there is nothing to merge into, and an
                // older Spoolman would take the one-key dict as all there is.
                const json* filament_json = json_util::find_object(response, "result");
                if (!filament_json) {
                    spdlog::warn("[SpoolmanAPI] Filament {} read back no object; not writing",
                                 filament_id);
                    if (on_error) {
                        on_error(MoonrakerError::unknown("Spoolman returned no filament to update",
                                                         "server.spoolman.proxy"));
                    }
                    return;
                }
                nlohmann::json extra = nlohmann::json::object();
                if (const json* current = json_util::find_object(*filament_json, "extra")) {
                    extra = *current;
                }
                extra[key] = spoolman_detail::encode_extra_number(field_type, value);
                nlohmann::json body;
                body["extra"] = extra;
                update_spoolman_filament(filament_id, body, on_success, on_error);
            },
            on_error);
    };

    json list_params;
    list_params["request_method"] = "GET";
    list_params["path"] = "/v1/field/filament";
    client_.send_jsonrpc(
        "server.spoolman.proxy", list_params,
        [this, key, display_name, patch, on_error](const json& response) {
            if (const json* result = json_util::find_array(response, "result")) {
                for (const auto& field : *result) {
                    if (safe_string(field, "key") == key) {
                        // Write in whatever type the field already has: a user
                        // who defined it as text gets text, never a type change.
                        patch(safe_string(field, "field_type"));
                        return;
                    }
                }
            }
            json define_params;
            define_params["request_method"] = "POST";
            define_params["path"] = "/v1/field/filament/" + key;
            define_params["body"] = {{"name", display_name}, {"field_type", "float"}};
            client_.send_jsonrpc(
                "server.spoolman.proxy", define_params,
                [patch](const json& /*response*/) { patch("float"); }, on_error);
        },
        on_error);
}

// Spoolman CRUD Operations

std::string helix::spoolman_detail::parse_spoolman_currency(const nlohmann::json& setting) {
    if (!setting.is_object()) {
        return {};
    }
    const std::string encoded = safe_string(setting, "value");
    const json decoded = json::parse(encoded, nullptr, false);
    if (decoded.is_discarded() || !decoded.is_string()) {
        return {};
    }
    return decoded.get<std::string>();
}

void MoonrakerSpoolmanAPI::get_spoolman_currency(
    std::function<void(const std::string& currency)> on_success, ErrorCallback on_error) {
    json params;
    params["request_method"] = "GET";
    params["path"] = "/v1/setting/currency";

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success](const json& response) {
            const auto* it = helix::json_util::find_member(response, "result");
            const std::string currency = it == nullptr
                                             ? std::string{}
                                             : helix::spoolman_detail::parse_spoolman_currency(*it);
            spdlog::debug("[SpoolmanAPI] Spoolman currency: '{}'", currency);
            if (on_success) {
                on_success(currency);
            }
        },
        on_error, 0, /*silent=*/true);
}

void MoonrakerSpoolmanAPI::get_spoolman_vendors(VendorListCallback on_success,
                                                ErrorCallback on_error) {
    spdlog::debug("[SpoolmanAPI] get_spoolman_vendors()");

    json params;
    params["request_method"] = "GET";
    params["path"] = "/v1/vendor?limit=1000";

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success](const json& response) {
            std::vector<VendorInfo> vendors;

            if (const json* result = json_util::find_array(response, "result")) {
                for (const auto& vendor_json : *result) {
                    vendors.push_back(parse_vendor_info(vendor_json));
                }
            }

            spdlog::debug("[SpoolmanAPI] Got {} vendors from Spoolman", vendors.size());

            if (on_success) {
                on_success(vendors);
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::get_spoolman_filaments(FilamentListCallback on_success,
                                                  ErrorCallback on_error) {
    spdlog::debug("[SpoolmanAPI] get_spoolman_filaments()");

    json params;
    params["request_method"] = "GET";
    params["path"] = "/v1/filament?limit=1000";

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success](const json& response) {
            std::vector<FilamentInfo> filaments;

            if (const json* result = json_util::find_array(response, "result")) {
                for (const auto& filament_json : *result) {
                    filaments.push_back(parse_filament_info(filament_json));
                }
            }

            spdlog::debug("[SpoolmanAPI] Got {} filaments from Spoolman", filaments.size());

            if (on_success) {
                on_success(filaments);
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::create_spoolman_vendor(const nlohmann::json& vendor_data,
                                                  VendorCreateCallback on_success,
                                                  ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Creating Spoolman vendor: {}",
                 vendor_data.value("name", "unknown"));

    json params;
    params["request_method"] = "POST";
    params["path"] = "/v1/vendor";
    params["body"] = vendor_data;

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, on_error](const json& response) {
            if (const json* result = json_util::find_object(response, "result")) {
                VendorInfo vendor = parse_vendor_info(*result);
                spdlog::debug("[SpoolmanAPI] Created vendor {}: {}", vendor.id, vendor.name);
                if (on_success) {
                    on_success(vendor);
                }
            } else {
                spdlog::error("[SpoolmanAPI] create_spoolman_vendor: unexpected response format");
                if (on_error) {
                    on_error(MoonrakerError::unknown("Unexpected response format",
                                                     "create_spoolman_vendor"));
                }
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::create_spoolman_filament(const nlohmann::json& filament_data,
                                                    FilamentCreateCallback on_success,
                                                    ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Creating Spoolman filament: {} {}",
                 filament_data.value("material", "?"), filament_data.value("name", "?"));

    json params;
    params["request_method"] = "POST";
    params["path"] = "/v1/filament";
    params["body"] = filament_data;

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, on_error](const json& response) {
            if (const json* result = json_util::find_object(response, "result")) {
                FilamentInfo filament = parse_filament_info(*result);
                spdlog::debug("[SpoolmanAPI] Created filament {}: {}", filament.id,
                              filament.display_name());
                if (on_success) {
                    on_success(filament);
                }
            } else {
                spdlog::error("[SpoolmanAPI] create_spoolman_filament: unexpected response format");
                if (on_error) {
                    on_error(MoonrakerError::unknown("Unexpected response format",
                                                     "create_spoolman_filament"));
                }
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::create_spoolman_spool(const nlohmann::json& spool_data,
                                                 SpoolCreateCallback on_success,
                                                 ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Creating Spoolman spool");

    json params;
    params["request_method"] = "POST";
    params["path"] = "/v1/spool";
    params["body"] = spool_data;

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, on_error](const json& response) {
            if (const json* result = json_util::find_object(response, "result")) {
                SpoolInfo spool = parse_spool_info(*result);
                spdlog::debug("[SpoolmanAPI] Created spool {}: {}", spool.id, spool.display_name());
                if (on_success) {
                    on_success(spool);
                }
            } else {
                spdlog::error("[SpoolmanAPI] create_spoolman_spool: unexpected response format");
                if (on_error) {
                    on_error(MoonrakerError::unknown("Unexpected response format",
                                                     "create_spoolman_spool"));
                }
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::delete_spoolman_spool(int spool_id, SuccessCallback on_success,
                                                 ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Deleting Spoolman spool {}", spool_id);

    json params;
    params["request_method"] = "DELETE";
    params["path"] = "/v1/spool/" + std::to_string(spool_id);

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, spool_id](const json& /*response*/) {
            spdlog::debug("[SpoolmanAPI] Spool {} deleted successfully", spool_id);
            if (on_success) {
                on_success();
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::get_spoolman_filaments(int vendor_id, FilamentListCallback on_success,
                                                  ErrorCallback on_error) {
    spdlog::debug("[SpoolmanAPI] get_spoolman_filaments(vendor_id={})", vendor_id);

    json params;
    params["request_method"] = "GET";
    params["path"] = "/v1/filament?vendor.id=" + std::to_string(vendor_id);

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, vendor_id](const json& response) {
            std::vector<FilamentInfo> filaments;

            if (const json* result = json_util::find_array(response, "result")) {
                for (const auto& filament_json : *result) {
                    filaments.push_back(parse_filament_info(filament_json));
                }
            }

            spdlog::debug("[SpoolmanAPI] Got {} filaments for vendor_id {}", filaments.size(),
                          vendor_id);

            if (on_success) {
                on_success(filaments);
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::delete_spoolman_vendor(int vendor_id, SuccessCallback on_success,
                                                  ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Deleting Spoolman vendor {}", vendor_id);

    json params;
    params["request_method"] = "DELETE";
    params["path"] = "/v1/vendor/" + std::to_string(vendor_id);

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, vendor_id](const json& /*response*/) {
            spdlog::debug("[SpoolmanAPI] Vendor {} deleted successfully", vendor_id);
            if (on_success) {
                on_success();
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::delete_spoolman_filament(int filament_id, SuccessCallback on_success,
                                                    ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Deleting Spoolman filament {}", filament_id);

    json params;
    params["request_method"] = "DELETE";
    params["path"] = "/v1/filament/" + std::to_string(filament_id);

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, filament_id](const json& /*response*/) {
            spdlog::debug("[SpoolmanAPI] Filament {} deleted successfully", filament_id);
            if (on_success) {
                on_success();
            }
        },
        on_error);
}

void MoonrakerSpoolmanAPI::search_spoolman_external_filaments(
    const std::string& query, int limit, ExternalFilamentListCallback on_success,
    ErrorCallback on_error) {
    spdlog::debug("[SpoolmanAPI] search_spoolman_external_filaments('{}', {})", query, limit);

    json params;
    params["request_method"] = "GET";
    params["path"] = "/v1/external/filament/search?query=" + HUrl::escape(query) +
                     "&limit=" + std::to_string(limit);

    // Silent: a server without the route is expected, and the caller hides the
    // search rather than reporting it.
    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success](const json& response) {
            // Parsed here, on the thread that received the response, so the UI
            // thread is handed finished rows.
            const auto started = std::chrono::steady_clock::now();
            std::vector<ExternalFilament> filaments;
            const json* result = json_util::find_member(response, "result");
            if (result && result->is_array()) {
                filaments.reserve(result->size());
                for (const auto& entry : *result) {
                    if (auto f = spoolman_detail::parse_external_filament(entry)) {
                        filaments.push_back(std::move(*f));
                    }
                }
            }
            spdlog::debug("[SpoolmanAPI] SpoolmanDB search: parsed {} results in {} us",
                          filaments.size(),
                          std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - started)
                              .count());
            if (on_success) {
                on_success(std::move(filaments));
            }
        },
        on_error, 0, /*silent=*/true);
}

// Version and tag links (Spoolman 0.27.0+)

void MoonrakerSpoolmanAPI::get_spoolman_version(
    std::function<void(const std::string& version)> on_success, ErrorCallback on_error) {
    json params;
    params["request_method"] = "GET";
    params["path"] = "/v1/info";

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success](const json& response) {
            const json* result = json_util::find_object(response, "result");
            const std::string version =
                result ? json_util::safe_string(*result, "version") : std::string{};
            spdlog::debug("[SpoolmanAPI] Spoolman version: '{}'", version);
            if (on_success) {
                on_success(version);
            }
        },
        on_error, 0, /*silent=*/true);
}

void MoonrakerSpoolmanAPI::find_spoolman_spool_by_tag(
    const std::string& uid, bool allow_archived, std::function<void(std::optional<int>)> on_success,
    ErrorCallback on_error) {
    json params;
    params["request_method"] = "GET";
    params["path"] =
        "/v1/spool?tag=" + HUrl::escape(uid) + (allow_archived ? "&allow_archived=true" : "");

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success, uid](const json& response) {
            std::optional<int> spool_id;
            if (const json* result = json_util::find_array(response, "result");
                result && !result->empty()) {
                const int id = json_util::safe_int((*result)[0], "id", 0);
                if (id > 0) {
                    spool_id = id;
                }
            }
            spdlog::debug("[SpoolmanAPI] Tag {} is linked to spool {}", uid, spool_id.value_or(0));
            if (on_success) {
                on_success(spool_id);
            }
        },
        on_error, 0, /*silent=*/true);
}

void MoonrakerSpoolmanAPI::link_spoolman_spool_tag(int spool_id, const std::string& uid,
                                                   SuccessCallback on_success,
                                                   ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Linking tag {} to Spoolman spool {}", uid, spool_id);
    json params;
    params["request_method"] = "POST";
    params["path"] = "/v1/spool/" + std::to_string(spool_id) + "/tag";
    params["body"] = json{{"uid", uid}};

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success](const json& /*response*/) {
            if (on_success) {
                on_success();
            }
        },
        on_error, 0, /*silent=*/true);
}

void MoonrakerSpoolmanAPI::unlink_spoolman_spool_tag(int spool_id, const std::string& uid,
                                                     SuccessCallback on_success,
                                                     ErrorCallback on_error) {
    spdlog::info("[SpoolmanAPI] Unlinking tag {} from Spoolman spool {}", uid, spool_id);
    json params;
    params["request_method"] = "DELETE";
    params["path"] = "/v1/spool/" + std::to_string(spool_id) + "/tag/" + HUrl::escape(uid);

    client_.send_jsonrpc(
        "server.spoolman.proxy", params,
        [on_success](const json& /*response*/) {
            if (on_success) {
                on_success();
            }
        },
        on_error, 0, /*silent=*/true);
}
