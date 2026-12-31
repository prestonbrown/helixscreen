// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "spool_assign.h"

#include "core/text_io.h"
#include "lane_translation.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace helix::spool_assign {

const std::vector<CommonSpool>& common_spools() {
    // The General palette's black, white and gray, so a pick rings its swatch.
    static const std::vector<CommonSpool> kCommon = [] {
        std::vector<CommonSpool> out;
        const char* const materials[] = {"PLA", "PETG", "ABS", "ASA"};
        const struct {
            const char* name;
            uint32_t rgb;
        } colors[] = {{"Black", 0x1A1A1A}, {"White", 0xFFFFFF}, {"Gray", 0x7F7F7F}};
        for (const char* material : materials) {
            for (const auto& color : colors) {
                out.push_back({material, color.name, color.rgb});
            }
        }
        return out;
    }();
    return kCommon;
}

std::string spool_tile_label(const std::string& vendor, const std::string& name) {
    // A product named after its maker ("Bambu ASA") says the vendor already.
    // So does one led by the maker's first word: "Bambu Lab" makes "Bambu ASA".
    const auto led_by = [&name](const std::string& word) {
        return !word.empty() && name.size() > word.size() && name[word.size()] == ' ' &&
               helix::text_io::equals_ignore_case(name.substr(0, word.size()), word);
    };
    if (vendor.empty() || led_by(vendor) || led_by(vendor.substr(0, vendor.find(' ')))) {
        return name;
    }
    return name.empty() ? vendor : vendor + " " + name;
}

std::vector<SpoolTile> spool_tiles(const std::vector<FavoriteTile>& favorites, size_t count) {
    std::vector<SpoolTile> tiles;
    for (const auto& fav : favorites) {
        if (tiles.size() >= count) {
            return tiles;
        }
        tiles.push_back({spool_tile_label(fav.brand, fav.name), 0, fav.product_id, 0});
    }
    // common_spools() is material-major with three colors each; the grid reads
    // a color at a time.
    const auto& common = common_spools();
    constexpr size_t kColors = 3;
    const size_t materials = common.size() / kColors;
    for (size_t c = 0; c < kColors; ++c) {
        for (size_t m = 0; m < materials && tiles.size() < count; ++m) {
            const size_t index = m * kColors + c;
            tiles.push_back({spool_tile_label("Generic", common[index].material),
                             common[index].rgb,
                             {},
                             index});
        }
    }
    return tiles;
}

bool product_names_material(const std::string& product, const std::string& material) {
    if (material.empty() || product.size() < material.size()) {
        return false;
    }
    const auto word_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
    const std::string hay = helix::text_io::to_lower(product);
    const std::string needle = helix::text_io::to_lower(material);
    for (size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + 1)) {
        const size_t end = at + needle.size();
        const bool starts_word = at == 0 || !word_char(hay[at - 1]) || !word_char(needle.front());
        const bool ends_word =
            end == hay.size() || !word_char(hay[end]) || !word_char(needle.back());
        if (starts_word && ends_word) {
            return true;
        }
    }
    return false;
}

RunoutLine runout_line(const helix::printer::EndlessSpoolCapabilities& caps,
                       std::optional<int> backup) {
    using helix::printer::EndlessSpoolEnabled;
    if (!caps.available() || caps.enabled == EndlessSpoolEnabled::Unknown) {
        return RunoutLine::None;
    }
    if (caps.enabled == EndlessSpoolEnabled::Off) {
        return RunoutLine::Off;
    }
    if (caps.enabled == EndlessSpoolEnabled::OnWithoutBackup) {
        return RunoutLine::NoMatch;
    }
    if (!backup) {
        return RunoutLine::FirmwareChooses;
    }
    return *backup >= 0 ? RunoutLine::Continues : RunoutLine::NoMatch;
}

LaneTap lane_tap(bool lane_editable, bool refill_switchable) {
    return lane_editable       ? LaneTap::LanePage
           : refill_switchable ? LaneTap::RefillToggle
                               : LaneTap::None;
}

namespace {
/// A lane holds a spool when filament its status reports is there, or it records
/// one by link or material. A lane its sensor reports empty holds none, whatever
/// filament it still records: that is what it last held.
bool lane_holds_spool(const SlotInfo& lane) {
    if (lane.status == SlotStatus::EMPTY) {
        return false;
    }
    // Filament the lane reports is a spool, recorded or not.
    if (slot_status_reports_filament(lane.status).value_or(false)) {
        return true;
    }
    return has_tracked_spool(lane) || !lane.material.empty();
}

/// The chip a spool with @p remaining_g of @p total_g left lights: a full
/// spool of a chip's size lights that chip, anything else lights Partial.
int size_chip_for(float remaining_g, float total_g) {
    if (std::fabs(remaining_g - total_g) < 0.5f) {
        for (int i = 0; i < kPartialChip; ++i) {
            if (std::fabs(total_g - kSizeChipGrams[i]) < 0.5f) {
                return i;
            }
        }
    }
    return kPartialChip;
}
} // namespace

SpoolSize size_for_reading(float remaining_g, float total_g) {
    if (remaining_g < 0 && total_g <= 0) {
        return {};
    }
    const float remaining = remaining_g >= 0 ? remaining_g : total_g;
    const float total =
        total_g > 0 ? std::max(total_g, remaining) : std::max(remaining, kDefaultSpoolGrams);
    return {size_chip_for(remaining, total), remaining, total};
}

SpoolSize size_for_history_pick(const SlotInfo& lane, const SpoolSize& staged) {
    if (!lane_holds_spool(lane) || lane.remaining_weight_g < 0) {
        return staged;
    }
    return size_for_reading(lane.remaining_weight_g, lane.total_weight_g);
}

bool undo_still_applies(const SlotInfo& now, const SlotInfo& after) {
    return spool_link_of(now) == spool_link_of(after) && now.material == after.material &&
           now.brand == after.brand && now.color_rgb == after.color_rgb;
}

bool save_changed_lane(const SlotInfo& before, const SlotInfo& after) {
    constexpr float kWeightEpsilonG = 0.5f;
    return !undo_still_applies(after, before) || before.product_name != after.product_name ||
           std::fabs(before.remaining_weight_g - after.remaining_weight_g) > kWeightEpsilonG ||
           std::fabs(before.total_weight_g - after.total_weight_g) > kWeightEpsilonG;
}

namespace {
/// @p rgb as a spool record states a color: RRGGBB, no '#'.
std::string record_color(uint32_t rgb) {
    return helix::color_to_hex_string(rgb).substr(1);
}
} // namespace

SpoolInfo spool_edited_by_lane(const SpoolInfo& spool, const SlotInfo& lane) {
    SpoolInfo edited = spool;
    edited.material = lane.material;
    // "Generic" is the form's word for no maker: a record without one keeps it so.
    if (!(spool.vendor.empty() && helix::text_io::equals_ignore_case(lane.brand, "Generic"))) {
        edited.vendor = lane.brand;
    }
    edited.filament_name = lane.spool_name;
    // A color the lane does not state, or states as the record's own, leaves the record's.
    if (ams::is_declarable_color(lane.color_rgb)) {
        const auto held = helix::parse_hex_color(spool.color_hex);
        if (!held || *held != lane.color_rgb) {
            edited.color_hex = record_color(lane.color_rgb);
            edited.multi_color_hexes.clear();
            edited.multi_color_direction.clear();
        }
    }
    return edited;
}

SpoolInfo spool_drafted_from_lane(const SlotInfo& lane) {
    SpoolInfo draft;
    draft.material = lane.material;
    draft.vendor = helix::text_io::equals_ignore_case(lane.brand, "Generic") ? "" : lane.brand;
    draft.filament_name = lane.spool_name.empty() ? lane.product_name : lane.spool_name;
    if (ams::is_declarable_color(lane.color_rgb)) {
        draft.color_hex = record_color(lane.color_rgb);
    }
    draft.initial_weight_g = lane.total_weight_g > 0.0f ? lane.total_weight_g : kDefaultSpoolGrams;
    draft.remaining_weight_g =
        lane.remaining_weight_g >= 0.0f
            ? std::min<double>(lane.remaining_weight_g, draft.initial_weight_g)
            : draft.initial_weight_g;
    return draft;
}

int spool_key(const LinkedSpool& link) {
    if (link.spoolman_id > 0) {
        return link.spoolman_id;
    }
    return link.local_spool_id > 0 ? -link.local_spool_id : 0;
}

} // namespace helix::spool_assign
