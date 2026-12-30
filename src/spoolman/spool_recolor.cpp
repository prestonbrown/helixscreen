// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_recolor.h"

#include "color_utils.h"
#include "core/text_io.h"
#include "json_utils.h"
#include "moonraker_spoolman_api.h"
#include "spoolman_catalog_search.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>
#include <vector>

#include "hv/json.hpp"

namespace helix::spoolman {

namespace {

using json_util::find_object;
using json_util::safe_float;
using json_util::safe_int;
using json_util::safe_string;
using nlohmann::json;

std::string color_words_of(const json& filament) {
    return color_words(safe_string(filament, "color_hex"),
                       safe_string(filament, "multi_color_hexes"));
}

json filament_of(const json& spool) {
    const json* filament = find_object(spool, "filament");
    return filament ? *filament : json::object();
}

/// @p patch with @p record's extra fields, the color name among them set to @p words. All of
/// them go back: older Spoolman replaces the whole dict. @p patch alone when none is a name.
json with_color_name(json patch, const json& record, const std::string& words) {
    if (const json* current = find_object(record, "extra")) {
        json extra = *current;
        if (spoolman_detail::rename_extra_color(extra, words)) {
            patch["extra"] = std::move(extra);
        }
    }
    return patch;
}

/// The body that files a copy of @p filament in the color of @p color_patch.
json recolored_copy(const json& filament, const json& color_patch, const std::string& words) {
    json copy = json::object();
    for (auto it = filament.begin(); it != filament.end(); ++it) {
        // What names this one record or its color stays behind.
        const std::string& key = it.key();
        if (!it->is_null() && key != "id" && key != "registered" && key != "vendor" &&
            key != "external_id" && key != "article_number") {
            copy[key] = *it;
        }
    }
    if (const json* vendor = find_object(filament, "vendor")) {
        copy["vendor_id"] = safe_int(*vendor, "id", 0);
    }
    for (auto it = color_patch.begin(); it != color_patch.end(); ++it) {
        if (it->is_null()) {
            copy.erase(it.key());
        } else {
            copy[it.key()] = *it;
        }
    }
    const std::string old_words = color_words_of(filament);
    if (words == old_words) {
        return copy;
    }
    const std::string name = safe_string(filament, "name");
    if (mentions_color(name)) {
        // A name filed from a color ends with its words, which no single one marks as color.
        const std::string filed = " " + old_words;
        const bool ends = !old_words.empty() && text_io::ends_with_ignore_case(name, filed);
        const std::string product = without_color_words(
            ends ? std::string_view(name).substr(0, name.size() - filed.size()) : name);
        copy["name"] =
            new_filament_name(product.empty() ? safe_string(filament, "material") : product, words);
    }
    return with_color_name(std::move(copy), filament, words);
}

json without_extra(json patch) {
    patch.erase("extra");
    return patch;
}

/// Send @p body, and @p plain when Spoolman refuses the color name in @p body: a name that
/// cannot be stored is no reason to lose the color.
void send_named(const json& body, const json& plain,
                const std::function<void(const json&, RecolorFail)>& send, RecolorFail on_error) {
    if (body == plain) {
        send(body, on_error);
        return;
    }
    send(body, [plain, send, on_error](const MoonrakerError& err) {
        spdlog::warn("[SpoolRecolor] New color name refused ({}); saving the rest", err.message);
        send(plain, on_error);
    });
}

void patch_spool(ISpoolmanAPI& api, int spool_id, const json& patch, RecolorDone on_success,
                 RecolorFail on_error) {
    if (patch.empty()) {
        on_success();
        return;
    }
    send_named(
        patch, without_extra(patch),
        [&api, spool_id, on_success](const json& body, RecolorFail fail) {
            api.update_spoolman_spool(spool_id, body, on_success, fail);
        },
        on_error);
}

/// Point the spool at @p filament_id, with everything else it changes in the same write.
void move_spool(ISpoolmanAPI& api, int spool_id, json patch, int filament_id,
                RecolorDone on_success, RecolorFail on_error) {
    spdlog::info("[SpoolRecolor] Spool {} moves to filament {}", spool_id, filament_id);
    patch["filament_id"] = filament_id;
    patch_spool(api, spool_id, std::move(patch), on_success, on_error);
}

} // namespace

std::string color_words(const std::string& color_hex, const std::string& multi_color_hexes) {
    if (!multi_color_hexes.empty()) {
        return {};
    }
    const auto rgb = parse_hex_color(color_hex);
    return rgb ? get_color_name_from_hex(*rgb, hex_color_is_translucent(color_hex)) : std::string();
}

void patch_recolored_spool(ISpoolmanAPI& api, int spool_id, const json& patch,
                           const std::string& color_words, RecolorDone on_success,
                           RecolorFail on_error) {
    api.get_spoolman_spool_record(
        spool_id,
        [&api, spool_id, patch, color_words, on_success, on_error](const json& spool) {
            const bool renamed = color_words != color_words_of(filament_of(spool));
            patch_spool(api, spool_id, renamed ? with_color_name(patch, spool, color_words) : patch,
                        on_success, on_error);
        },
        [&api, spool_id, patch, on_success, on_error](const MoonrakerError& err) {
            spdlog::warn("[SpoolRecolor] Spool {} unreadable ({}); its color name stays", spool_id,
                         err.message);
            patch_spool(api, spool_id, patch, on_success, on_error);
        });
}

void recolor_spool(ISpoolmanAPI& api, int spool_id, const json& spool_patch,
                   const json& color_patch, RecolorDone on_success, RecolorFail on_error) {
    const auto recolor = [&api, spool_id, spool_patch, color_patch, on_success,
                          on_error](const json& spool, int spools) {
        const json filament = filament_of(spool);
        const int filament_id = safe_int(filament, "id", 0);
        const std::string words = color_words_of(color_patch);
        const bool renamed = words != color_words_of(filament);
        const json patch = renamed ? with_color_name(spool_patch, spool, words) : spool_patch;

        if (spools <= 1) {
            const json in_place =
                renamed ? with_color_name(color_patch, filament, words) : color_patch;
            // The spool first: a retry after a failed filament write still sees the old color.
            patch_spool(
                api, spool_id, patch,
                [&api, filament_id, in_place, on_success, on_error]() {
                    send_named(
                        in_place, without_extra(in_place),
                        [&api, filament_id, on_success](const json& body, RecolorFail fail) {
                            api.update_spoolman_filament(filament_id, body, on_success, fail);
                        },
                        on_error);
                },
                on_error);
            return;
        }

        const json copy = recolored_copy(filament, color_patch, words);
        const int vendor_id = safe_int(copy, "vendor_id", 0);
        json unnamed = copy;
        if (const json* was = find_object(filament, "extra")) {
            for (auto it = was->begin(); it != was->end(); ++it) {
                if (unnamed["extra"][it.key()] != *it) {
                    unnamed["extra"].erase(it.key());
                }
            }
        }
        const auto file_copy = [&api, spool_id, patch, copy, unnamed, on_success, on_error]() {
            send_named(
                copy, unnamed,
                [&api, spool_id, patch, on_success, on_error](const json& body, RecolorFail fail) {
                    api.create_spoolman_filament(
                        body,
                        [&api, spool_id, patch, on_success, on_error](const FilamentInfo& created) {
                            move_spool(api, spool_id, patch, created.id, on_success, on_error);
                        },
                        fail);
                },
                on_error);
        };
        const auto pick = [&api, spool_id, patch, copy, vendor_id, file_copy, on_success,
                           on_error](std::vector<FilamentInfo> filaments) {
            // The same product in another size is another filament.
            const auto differs = [&copy](const char* key, float value) {
                return std::abs(safe_float(copy, key, value) - value) > 0.005f;
            };
            filaments.erase(std::remove_if(filaments.begin(), filaments.end(),
                                           [&](const FilamentInfo& f) {
                                               return f.vendor_id != vendor_id ||
                                                      differs("diameter", f.diameter) ||
                                                      differs("density", f.density);
                                           }),
                            filaments.end());
            const FilamentInfo* same = find_matching_filament(
                filaments, safe_string(copy, "material"), safe_string(copy, "name"),
                safe_string(copy, "color_hex"), safe_string(copy, "multi_color_hexes"),
                safe_string(copy, "multi_color_direction"));
            if (same) {
                move_spool(api, spool_id, patch, same->id, on_success, on_error);
            } else {
                file_copy();
            }
        };
        if (vendor_id > 0) {
            api.get_spoolman_filaments(vendor_id, pick, on_error);
        } else {
            api.get_spoolman_filaments(pick, on_error);
        }
    };

    api.get_spoolman_spool_record(
        spool_id,
        [&api, recolor, on_error](const json& spool) {
            const int filament_id = safe_int(filament_of(spool), "id", 0);
            if (filament_id <= 0) {
                on_error(MoonrakerError::unknown("The spool has no filament", "recolor_spool"));
                return;
            }
            api.count_spoolman_filament_spools(
                filament_id, [recolor, spool](int spools) { recolor(spool, spools); }, on_error);
        },
        on_error);
}

} // namespace helix::spoolman
