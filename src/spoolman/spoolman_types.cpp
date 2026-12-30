// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "spoolman_types.h"

#include "ams_types.h"
#include "color_utils.h"
#include "filament_display_name.h"
#include "lane_observation.h"
#include "lane_translation.h"

#include <cctype>
#include <cstdio>
#include <string>

// NAMESPACE_OK: defines the file-scope declaration in spoolman_types.h
void apply_spool_to_slot(helix::SlotInfo& info, const SpoolInfo& spool) {
    // A link replaces the slot's identity whole, so a field the spool does not
    // state lands blank rather than leaving the previous spool's value behind.
    const helix::ams::Observation stated = helix::ams::spool_identity_observation(spool);
    info.spoolman_filament_id = spool.filament_id;
    info.spoolman_vendor_id = stated.spoolman_vendor_id.value_or(0);
    helix::set_spool_link(info, spool.link());
    info.spoolman_orca_filament_id = stated.spoolman_orca_filament_id.value_or(std::string{});
    info.material = stated.material.value_or(std::string{});
    info.brand = stated.brand.value_or(std::string{});
    info.spool_name = stated.spool_name.value_or(std::string{});
    info.multi_color_hexes = stated.multi_color_hexes.value_or(spool.multi_color_hexes);
    info.color_mode = stated.color_mode.value_or(std::string{});
    info.translucent = stated.translucent.value_or(false);
    info.remaining_weight_g = static_cast<float>(spool.remaining_weight_g);
    info.total_weight_g = static_cast<float>(spool.initial_weight_g);
    info.nozzle_temp_min = spool.nozzle_temp_min;
    info.nozzle_temp_max = spool.nozzle_temp_max;
    info.bed_temp = spool.bed_temp_recommended;

    // A Spoolman spool record has no colour-name field, so there is nothing
    // truthful to put in SlotInfo::color_name — the field docs/specs/filament_slots.md
    // defines as "human-readable COLOUR label, distinct from the `color` hex" and
    // publishes to the lane_data namespace that OrcaSlicer and Happy Hare read.
    // Deriving one from the hex would freeze a value that is recomputable for
    // free from the `color` we already publish, and that goes stale the moment
    // an override changes the hex; the display path already calls
    // helix::get_color_name_from_hex() as its own fallback.
    //
    // Blank is therefore the answer, but only when Spoolman actually replaces
    // the colour: an existing user-entered colour label describes the colour it
    // was entered against, so it survives a link that carries no colour and is
    // dropped by one that does.
    if (stated.color_rgb.has_value()) {
        info.color_rgb = *stated.color_rgb;
        info.color_name.clear();
    }
}

std::string SpoolInfo::color_label() const {
    if (!color_name.empty()) {
        return helix::label_has_words(filament_name, color_name) ? std::string() : color_name;
    }
    if (is_multi_color() || helix::mentions_color(filament_name)) {
        return {};
    }
    const auto rgb = helix::parse_hex_color(color_hex);
    if (!rgb) {
        return {};
    }
    // A spool without a record holds a lane's color, whose default means none was set.
    const bool translucent = is_translucent();
    return id > 0 ? helix::get_color_name_from_hex(*rgb, translucent)
                  : helix::ams::slot_color_name(*rgb, translucent);
}

namespace helix {

// Here rather than beside the Spoolman client: the print cost formats
// amounts with it on builds that carry no Spoolman.
std::string format_price_with_currency(double price, const std::string& currency,
                                       bool zero_is_amount) {
    if (zero_is_amount && price == 0.0) {
        price = 0.0; // a negative zero would print "-0.00"
    } else if (!(price > 0)) {
        return {};
    }

    struct CurrencyStyle {
        const char* code;
        const char* symbol;
        int decimals;
    };
    // Only symbols the text fonts carry: ASCII, Latin-1 (pound, yen) and the euro sign.
    static constexpr CurrencyStyle kStyles[] = {
        {"USD", "$", 2},        {"EUR", "\xE2\x82\xAC", 2}, {"GBP", "\xC2\xA3", 2},
        {"JPY", "\xC2\xA5", 0}, {"KRW", nullptr, 0},
    };

    std::string code;
    for (char c : currency) {
        code += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }

    const CurrencyStyle* style = nullptr;
    for (const auto& s : kStyles) {
        if (code == s.code) {
            style = &s;
            break;
        }
    }

    const int decimals = style ? style->decimals : 2;
    char amount[32];
    snprintf(amount, sizeof(amount), "%.*f", decimals, price);

    if (style && style->symbol) {
        return std::string(style->symbol) + amount;
    }
    if (code.empty()) {
        return amount;
    }
    return std::string(amount) + " " + code;
}

} // namespace helix
