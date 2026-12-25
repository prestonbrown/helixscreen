// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "spoolman_catalog_search.h"

#include "color_utils.h"
#include "core/text_io.h"
#include "filament_color_mode.h"
#include "filament_mapper.h"
#include "filament_variants.h"
#include "moonraker_error.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <optional>

namespace helix {

namespace {

struct CachedAvailability {
    uint64_t connection_generation = 0;
    bool available = false;
};

std::optional<CachedAvailability> s_cached;

} // namespace

SpoolmanCatalogSearch::Availability
SpoolmanCatalogSearch::availability(uint64_t connection_generation) {
    if (!s_cached || s_cached->connection_generation != connection_generation) {
        return Availability::Unknown;
    }
    return s_cached->available ? Availability::Available : Availability::Unavailable;
}

void SpoolmanCatalogSearch::record_success(uint64_t connection_generation) {
    s_cached = CachedAvailability{connection_generation, true};
}

void SpoolmanCatalogSearch::record_error(uint64_t connection_generation,
                                         const MoonrakerError& err) {
    if (err.is_not_found()) {
        s_cached = CachedAvailability{connection_generation, false};
    }
}

void SpoolmanCatalogSearch::reset_cache() {
    s_cached.reset();
}

bool SpoolmanCatalogSearch::is_searchable(const std::string& query) {
    return text_io::trim(query).size() >= kMinQueryLength;
}

uint64_t SpoolmanCatalogSearch::begin() {
    return ++generation_;
}

namespace spoolman {

std::string normalized_name(const std::string& name) {
    std::string out;
    bool space = false;
    for (char c : text_io::trim(name)) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            space = true;
            continue;
        }
        if (space && !out.empty()) {
            out += ' ';
        }
        space = false;
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string normalize_color_hex(const std::string& hex) {
    std::string s = hex;
    if (!s.empty() && s[0] == '#') {
        s.erase(0, 1);
    }
    if (s.size() != 6 && s.size() != 8) {
        return "";
    }
    for (char& c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) {
            return "";
        }
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    if (s.size() == 8 && s.compare(6, 2, "FF") == 0) {
        s.resize(6);
    }
    return s;
}

std::string color_hex_for(uint32_t rgb, bool translucent) {
    char buf[12];
    if (translucent) {
        std::snprintf(buf, sizeof(buf), "%06X%02X", rgb & 0xFFFFFFu, helix::filament_alpha(true));
    } else {
        std::snprintf(buf, sizeof(buf), "%06X", rgb & 0xFFFFFFu);
    }
    return buf;
}

std::string color_list_with_alpha(const std::string& csv, bool translucent) {
    std::string out;
    size_t start = 0;
    while (start <= csv.size()) {
        const size_t comma = csv.find(',', start);
        const std::string hex = normalize_color_hex(std::string(text_io::trim(
            csv.substr(start, comma == std::string::npos ? std::string::npos : comma - start))));
        if (!hex.empty()) {
            char alpha[3];
            std::snprintf(alpha, sizeof(alpha), "%02X", helix::filament_alpha(translucent));
            out += (out.empty() ? "" : ",") + normalize_color_hex(hex.substr(0, 6) + alpha);
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

std::string normalize_color_list(const std::string& csv) {
    std::string out;
    size_t count = 0;
    size_t start = 0;
    while (start <= csv.size()) {
        const size_t comma = csv.find(',', start);
        const std::string hex = normalize_color_hex(std::string(text_io::trim(
            csv.substr(start, comma == std::string::npos ? std::string::npos : comma - start))));
        if (!hex.empty()) {
            out += (out.empty() ? "" : ",") + hex;
            ++count;
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return count >= 2 ? out : std::string{};
}

const FilamentInfo* find_matching_filament(const std::vector<FilamentInfo>& filaments,
                                           const std::string& material, const std::string& name,
                                           const std::string& color_hex,
                                           const std::string& multi_color_hexes,
                                           const std::string& direction) {
    const std::string wanted_name = normalized_name(name);
    const std::string wanted_list = normalize_color_list(multi_color_hexes);
    if (!wanted_list.empty()) {
        const std::string wanted_dir = helix::color_mode::to_spoolman_direction(direction);
        for (const auto& f : filaments) {
            if (f.material == material &&
                normalize_color_list(f.multi_color_hexes) == wanted_list &&
                helix::color_mode::to_spoolman_direction(f.multi_color_direction) == wanted_dir &&
                normalized_name(f.filament_name) == wanted_name) {
                return &f;
            }
        }
        return nullptr;
    }
    const std::string needle = normalize_color_hex(color_hex);
    if (needle.empty()) {
        return nullptr;
    }
    for (const auto& f : filaments) {
        if (f.material == material && normalize_color_hex(f.color_hex) == needle &&
            normalize_color_list(f.multi_color_hexes).empty() &&
            normalized_name(f.filament_name) == wanted_name) {
            return &f;
        }
    }
    return nullptr;
}

std::string new_filament_name(const std::string& product, const std::string& color_name) {
    const std::string head(text_io::trim(product));
    const std::string tail(text_io::trim(color_name));
    if (head.empty() || tail.empty()) {
        return head.empty() ? tail : head;
    }
    return head + " " + tail;
}

std::string filament_display_name(const FilamentInfo& filament, const std::string& color_name) {
    std::string name(text_io::trim(filament.filament_name));
    return name.empty() ? new_filament_name(filament.material, color_name) : name;
}

const FilamentInfo* find_similar_filament(const std::vector<FilamentInfo>& filaments,
                                          const std::string& material, const std::string& color_hex,
                                          int exclude_id) {
    const std::string needle = normalize_color_hex(color_hex);
    if (needle.empty() || material.empty()) {
        return nullptr;
    }
    // The first six digits are the colour; an alpha byte does not move it.
    const auto wanted = parse_hex_color(needle.substr(0, 6));
    if (!wanted) {
        return nullptr;
    }
    const FilamentInfo* best = nullptr;
    int best_distance = FilamentMapper::kColorMatchTolerance + 1;
    for (const auto& f : filaments) {
        const std::string hex = normalize_color_hex(f.color_hex);
        if ((exclude_id > 0 && f.id == exclude_id) || hex.empty() ||
            filament::slicer_material(f.material) != material) {
            continue;
        }
        const auto rgb = parse_hex_color(hex.substr(0, 6));
        if (!rgb) {
            continue;
        }
        const int distance = FilamentMapper::color_distance(*wanted, *rgb);
        if (distance < best_distance) {
            best = &f;
            best_distance = distance;
        }
    }
    return best;
}

namespace {

std::string folded(const std::string& s) {
    return text_io::to_lower(std::string(text_io::trim(s)));
}

/// The normalized colours in a comma-separated list, sorted; empty when any
/// entry is not a colour.
std::vector<std::string> color_set(const std::string& colors) {
    std::vector<std::string> set;
    size_t pos = 0;
    while (pos <= colors.size()) {
        const size_t comma = colors.find(',', pos);
        const std::string part =
            colors.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        const std::string hex = normalize_color_hex(std::string(text_io::trim(part)));
        if (hex.empty()) {
            return {};
        }
        set.push_back(hex);
        if (comma == std::string::npos) {
            break;
        }
        pos = comma + 1;
    }
    std::sort(set.begin(), set.end());
    return set;
}

} // namespace

const FilamentInfo* find_catalog_filament(const std::vector<FilamentInfo>& filaments, int vendor_id,
                                          const std::string& name, const std::string& material,
                                          const std::string& colors) {
    const std::vector<std::string> wanted = color_set(colors);
    if (wanted.empty()) {
        return nullptr;
    }
    const std::string wanted_name = folded(name);
    const std::string wanted_material = folded(material);
    for (const auto& f : filaments) {
        const std::string& theirs = f.multi_color_hexes.empty() ? f.color_hex : f.multi_color_hexes;
        if (f.vendor_id == vendor_id && folded(f.filament_name) == wanted_name &&
            folded(f.material) == wanted_material && color_set(theirs) == wanted) {
            return &f;
        }
    }
    return nullptr;
}

std::vector<ColorChoice> color_choices(const std::vector<FilamentInfo>& filaments,
                                       const std::string& vendor_name, const std::string& product,
                                       const std::string& material) {
    const std::string wanted_vendor = folded(vendor_name);
    const std::string wanted_material = folded(material);
    const std::string head = normalized_name(product);
    std::vector<ColorChoice> named; // records filed as "<product> <color>"
    std::vector<ColorChoice> all;   // every record of the vendor and material
    if (wanted_vendor.empty() || wanted_material.empty()) {
        return all;
    }
    for (const FilamentInfo& f : filaments) {
        if (folded(f.vendor_name) != wanted_vendor || folded(f.material) != wanted_material) {
            continue;
        }
        ColorChoice choice;
        choice.filament_id = f.id;
        const std::string list = normalize_color_list(f.multi_color_hexes);
        const std::string& colors = list.empty() ? f.color_hex : list;
        size_t pos = 0;
        while (pos <= colors.size()) {
            const size_t comma = colors.find(',', pos);
            const std::string hex = normalize_color_hex(std::string(text_io::trim(
                colors.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos))));
            if (const auto rgb = hex.empty() ? std::nullopt : parse_hex_color(hex.substr(0, 6))) {
                choice.colors.push_back(*rgb);
                choice.translucent = choice.translucent || hex_color_is_translucent(hex);
            }
            if (comma == std::string::npos) {
                break;
            }
            pos = comma + 1;
        }
        if (choice.colors.empty()) {
            continue;
        }
        if (choice.colors.size() >= 2) {
            choice.mode = helix::color_mode::normalize(f.multi_color_direction);
            if (choice.mode.empty()) {
                choice.mode = std::string(helix::color_mode::kGradient);
            }
        }
        const std::string trimmed(text_io::trim(f.filament_name));
        choice.name = trimmed;
        const std::string name = normalized_name(f.filament_name);
        if (!head.empty() && name.compare(0, head.size(), head) == 0 &&
            (name.size() == head.size() || name[head.size()] == ' ')) {
            // The record's own spelling after the product, in its own case.
            std::string rest(text_io::trim(trimmed.substr(text_io::trim(product).size())));
            ColorChoice with_product = choice;
            if (!rest.empty()) {
                with_product.name = rest;
            }
            named.push_back(std::move(with_product));
        }
        all.push_back(std::move(choice));
    }
    return named.empty() ? all : named;
}

} // namespace spoolman
} // namespace helix
