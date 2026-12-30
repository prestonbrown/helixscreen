// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

/**
 * @file color_utils.h
 * @brief Color manipulation and naming utilities
 *
 * Provides functions for describing colors in natural language,
 * converting between color spaces, and parsing and formatting color values.
 */

namespace helix {

/**
 * @brief Get a human-readable description of an RGB color
 *
 * Uses HSL color space to generate descriptive names like:
 * - "Vibrant Red", "Deep Blue", "Light Muted Green"
 * - Special cases: "White", "Black", "Deep Black", "Gray" (with a lightness prefix)
 * - Near-black (l < 8% at any saturation, or l < 18% with s < 25%) is "Black"
 *   (neutral l < 4.5% is "Deep Black");
 *   near-white (l > 98%, or l >= 94% with s < 25%) is "White"
 *
 * Algorithm ported from Klipper DESCRIBE_COLOR macro.
 *
 * @param rgb RGB color value (0x00RRGGBB format)
 * @return Descriptive color name string
 *
 * @example
 * describe_color(0xFF0000); // Returns "Medium Vibrant Red"
 * describe_color(0x808080); // Returns "Medium Gray"
 * describe_color(0x1A237E); // Returns "Deep Blue"
 */
std::string describe_color(uint32_t rgb);

/**
 * @brief True when @p name is one describe_color() could give: its own words
 * in its own order ("Dark Gray", "Light Soft Blue", "Black").
 *
 * Such a name says nothing the hex does not, so a stored one is a cache of an
 * older describe_color() and goes stale when the naming changes. A product's
 * name ("Galaxy Black", "Navy") is not, and is the spool's own.
 */
bool is_derived_color_name(std::string_view name);

/**
 * @brief Convert RGB to HSL color space
 *
 * @param rgb RGB color value (0x00RRGGBB format)
 * @param h Output: Hue 0-360
 * @param s Output: Saturation 0-100
 * @param l Output: Lightness 0-100
 */
void rgb_to_hsl(uint32_t rgb, float& h, float& s, float& l);

/**
 * @brief Parse hex color string into RGB value
 *
 * Accepts: #RRGGBB, RRGGBB, #RGB, RGB, 0xRRGGBB, #RRGGBBAA, RRGGBBAA
 * Case-insensitive, trims leading/trailing whitespace.
 *
 * 8-digit input is #RRGGBBAA: the alpha byte is dropped and the RGB returned,
 * because no consumer in this tree composites gcode or filament colors. Slicers
 * emit the 8-digit form.
 *
 * Digits accumulate into a uint32_t directly rather than via strtol, so an
 * 8-digit value with RR >= 0x80 does not saturate to LONG_MAX on 32-bit ARM.
 *
 * @param input Input string (null-terminated)
 * @param out_rgb Output: parsed RGB value (0x00RRGGBB format)
 * @return true if valid, false otherwise
 */
bool parse_hex_color(const char* input, uint32_t& out_rgb);

/**
 * @brief Parse hex color string into RGB value (optional-returning overload)
 *
 * Convenience wrapper around parse_hex_color(const char*, uint32_t&) that
 * returns std::optional<uint32_t> instead of using an out-param.
 *
 * Accepts: #RRGGBB, RRGGBB, #RGB, RGB, 0xRRGGBB, #RRGGBBAA, RRGGBBAA
 * Case-insensitive, trims leading/trailing whitespace. 8-digit input drops alpha.
 *
 * @param hex_str Input string
 * @return Parsed RGB value (0x00RRGGBB format), or std::nullopt if invalid
 */
std::optional<uint32_t> parse_hex_color(const std::string& hex_str);

/**
 * @brief Convert RGB value to #RRGGBB hex string
 *
 * @param rgb RGB color value (0x00RRGGBB format)
 * @return Hex string in "#RRGGBB" format (e.g., "#FF0000")
 */
std::string color_to_hex_string(uint32_t rgb);

/// The alpha a translucent filament is written with, where a store keeps one:
/// half way, which every reader of an RRGGBBAA color takes as see-through.
/// HelixScreen keeps one level (translucent or opaque), so the exact value is
/// only what other tools show.
inline constexpr uint8_t kTranslucentFilamentAlpha = 0x80;

/// The alpha byte @p hex states: its last two digits when it is an 8-digit
/// #RRGGBBAA color, 0xFF for a 3- or 6-digit one, nullopt when it is no color
/// parse_hex_color() reads.
std::optional<uint8_t> parse_hex_alpha(const std::string& hex);

/// Whether @p hex is a color below full opacity: any alpha under FF.
bool hex_color_is_translucent(const std::string& hex);

/// The alpha a filament of that translucency is written with.
constexpr uint8_t filament_alpha(bool translucent) {
    return translucent ? kTranslucentFilamentAlpha : uint8_t{0xFF};
}

/**
 * @brief Key of the palette entry nearest to @p rgb by squared RGB distance.
 *
 * For firmware that stores a color as an index into a fixed palette, where a
 * color outside it cannot be stored at all.
 *
 * @param entries (key, 0xRRGGBB) pairs: a std::map<int, uint32_t>, or a vector
 *        of pairs. Ties keep the first entry.
 * @param fallback Returned when @p entries is empty.
 */
template <typename Entries, typename Key>
Key nearest_palette_key(const Entries& entries, uint32_t rgb, Key fallback) {
    Key best = fallback;
    long best_dist = -1;
    const long r = (rgb >> 16) & 0xFF;
    const long g = (rgb >> 8) & 0xFF;
    const long b = rgb & 0xFF;
    for (const auto& [key, packed] : entries) {
        const long pr = (packed >> 16) & 0xFF;
        const long pg = (packed >> 8) & 0xFF;
        const long pb = packed & 0xFF;
        const long dist = (r - pr) * (r - pr) + (g - pg) * (g - pg) + (b - pb) * (b - pb);
        if (best_dist < 0 || dist < best_dist) {
            best_dist = dist;
            best = key;
        }
    }
    return best;
}

/**
 * @brief Name a filament's or light's color
 *
 * Uses algorithmic color naming (HSL-based) with special names for
 * preset colors that have non-standard names (Gold, Bronze, Wood, etc.)
 * A translucent color with no visible hue that is not dark is "Clear"; any other
 * is "Translucent " and the name without its shade words ("Translucent Red").
 *
 * @param rgb Color as RGB packed uint32_t
 * @param translucent Whether light shows through it
 * @return Human-readable color name
 */
std::string get_color_name_from_hex(uint32_t rgb, bool translucent);

/// Whether @p text ("PLA Silk Blue") has a color among its words, in any case. A name that
/// does needs no color added from the hex, which may well call the same color otherwise.
bool mentions_color(std::string_view text);

/// @p text without its color words and the shade in front of one: "PLA Matte Dark Blue" gives
/// "PLA Matte". Words are what whitespace separates.
std::string without_color_words(std::string_view text);

} // namespace helix
