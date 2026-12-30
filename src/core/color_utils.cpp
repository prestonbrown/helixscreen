// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "color_utils.h"

#include "core/text_io.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace helix {

void rgb_to_hsl(uint32_t rgb, float& h, float& s, float& l) {
    float r = static_cast<float>((rgb >> 16) & 0xFF) / 255.0f;
    float g = static_cast<float>((rgb >> 8) & 0xFF) / 255.0f;
    float b = static_cast<float>(rgb & 0xFF) / 255.0f;

    float cmin = std::min({r, g, b});
    float cmax = std::max({r, g, b});
    float delta = cmax - cmin;

    l = (cmax + cmin) / 2.0f;

    if (delta < 0.00001f) {
        // Achromatic (gray)
        h = 0.0f;
        s = 0.0f;
    } else {
        // Saturation depends on lightness
        if (l < 0.5f) {
            s = delta / (cmax + cmin);
        } else {
            s = delta / (2.0f - cmax - cmin);
        }

        if (std::abs(cmax - r) < 0.00001f) {
            float segment = (g - b) / delta;
            float shift = (segment < 0) ? 6.0f : 0.0f;
            h = segment + shift;
        } else if (std::abs(cmax - g) < 0.00001f) {
            h = (b - r) / delta + 2.0f;
        } else {
            h = (r - g) / delta + 4.0f;
        }

        h /= 6.0f;
    }

    h *= 360.0f;
    s *= 100.0f;
    l *= 100.0f;
}

namespace {

// describe_color's whole vocabulary. is_derived_color_name() reads the same
// tables, so a name describe_color can give always reads as derived.
enum Hue {
    kRed,
    kOrange,
    kYellow,
    kLime,
    kGreen,
    kTeal,
    kCyan,
    kBlue,
    kIndigo,
    kPurple,
    kMagenta,
    kPink
};
constexpr std::array<std::string_view, 12> kHueNames = {"Red",    "Orange", "Yellow",  "Lime",
                                                        "Green",  "Teal",   "Cyan",    "Blue",
                                                        "Indigo", "Purple", "Magenta", "Pink"};
enum Saturation { kGrayish, kMuted, kSoft, kVibrant };
constexpr std::array<std::string_view, 4> kSaturationNames = {"Grayish", "Muted", "Soft",
                                                              "Vibrant"};
enum Lightness { kDark, kDeep, kMedium, kLight, kPale };
constexpr std::array<std::string_view, 5> kLightnessNames = {"Dark", "Deep", "Medium", "Light",
                                                             "Pale"};
constexpr int kWhiteSpread = 10;
// A see-through filament this pale, with this little spread, is clear: natural and
// blue-tinted ones record a tint (0xF5F5DC, 0xE8E8FF) nobody would name.
constexpr int kClearSpread = 25;
constexpr float kClearLightness = 80.0f;
constexpr std::string_view kClear = "Clear";
constexpr std::string_view kTranslucentPrefix = "Translucent ";
constexpr std::string_view kWhite = "White";
constexpr std::string_view kBlack = "Black";
constexpr std::string_view kDeepBlack = "Deep Black";
constexpr std::string_view kGray = "Gray";

// Special preset names that don't follow standard color naming
static const struct {
    uint32_t hex;
    const char* name;
} SPECIAL_COLOR_NAMES[] = {
    {0xD4AF37, "Gold"},   {0xCD7F32, "Bronze"},   {0x8B4513, "Wood"},         {0xE8E8FF, "Clear"},
    {0xC0C0C0, "Silver"}, {0xE0D5C7, "Marble"},   {0xFF7043, "Coral"},        {0x1A237E, "Navy"},
    {0xBCAAA4, "Taupe"},  {0x7A1E2C, "Burgundy"}, {0x1B5E20, "Forest Green"},
};

template <size_t N>
bool names_one_of(std::string_view word, const std::array<std::string_view, N>& names) {
    return std::find(names.begin(), names.end(), word) != names.end();
}

int channel_spread(uint32_t rgb) {
    const int r = (rgb >> 16) & 0xFF;
    const int g = (rgb >> 8) & 0xFF;
    const int b = rgb & 0xFF;
    return std::max({r, g, b}) - std::min({r, g, b});
}

} // namespace

std::string describe_color(uint32_t rgb) {
    float h, s, l;
    rgb_to_hsl(rgb, h, s, l);

    // Teal and cyan share hues around 180 degrees: a dark one (#008080) is teal, and so
    // is a light one leaning green (#20B2AA at 177); the rest is cyan (#00CED1 at 181).
    // Past about 195 a color reads as blue (#1E88E5 at 208, #2196F3 at 207).
    Hue hue = kPink;
    if (h < 15.0f || h >= 345.0f) {
        hue = kRed;
    } else if (h < 45.0f) {
        hue = kOrange;
    } else if (h < 70.0f) {
        hue = kYellow;
    } else if (h < 80.0f) {
        hue = kLime;
    } else if (h < 163.0f) {
        hue = kGreen;
    } else if (h < 195.0f) {
        hue = (l >= 40.0f && h >= 178.0f) ? kCyan : kTeal;
    } else if (h <= 240.0f) {
        hue = kBlue;
    } else if (h < 260.0f) {
        hue = kIndigo;
    } else if (h < 280.0f) {
        hue = kPurple;
    } else if (h < 320.0f) {
        hue = kMagenta;
    }

    std::string_view saturation_name;
    if (s < 10.0f) {
        saturation_name = kSaturationNames[kGrayish];
    } else if (s < 30.0f) {
        saturation_name = kSaturationNames[kMuted];
    } else if (s < 60.0f) {
        saturation_name = kSaturationNames[kSoft];
    } else if (s >= 80.0f) {
        saturation_name = kSaturationNames[kVibrant];
    }

    std::string_view lightness_name;
    if (l < 15.0f) {
        lightness_name = kLightnessNames[kDark];
    } else if (l < 40.0f) {
        lightness_name = kLightnessNames[kDeep];
    } else if (l < 55.0f) {
        lightness_name = kLightnessNames[kMedium];
    } else if (l >= 75.0f && l < 90.0f) {
        lightness_name = kLightnessNames[kLight];
    } else if (l >= 90.0f) {
        lightness_name = kLightnessNames[kPale];
    }

    std::string color_name;

    // HSL saturation blows up near white (0xF4FAFC is 57% saturated), so the spread
    // of the channels says whether a hue shows there.
    const int spread = channel_spread(rgb);

    // Special cases: white, black, gray
    // Below ~8% lightness no hue is perceptible at any saturation; up to ~18% a
    // near-neutral still reads as black, and below ~4.5% a neutral is "Deep Black".
    // Near-white with a spread too small to see is white.
    if ((l > 98.0f) || (l >= 94.0f && spread <= kWhiteSpread)) {
        return std::string(kWhite);
    } else if (s < 25.0f && l < 4.5f) {
        return std::string(kDeepBlack);
    } else if ((l < 8.0f) || (s < 25.0f && l < 18.0f)) {
        return std::string(kBlack);
    } else if (s < 10.0f) {
        if (!lightness_name.empty()) {
            color_name = lightness_name;
            color_name += " ";
        }
        color_name += kGray;
        return color_name;
    }

    if (!lightness_name.empty()) {
        color_name = lightness_name;
    }

    if (s > 10.0f && !saturation_name.empty()) {
        if (!color_name.empty()) {
            color_name += " ";
        }
        color_name += saturation_name;
    }

    if (!color_name.empty()) {
        color_name += " ";
    }
    color_name += kHueNames[hue];

    return color_name;
}

bool is_derived_color_name(std::string_view name) {
    // "Clear" is not one: people and brands store it themselves.
    if (name.substr(0, kTranslucentPrefix.size()) == kTranslucentPrefix) {
        const std::string_view rest = name.substr(kTranslucentPrefix.size());
        return std::any_of(std::begin(SPECIAL_COLOR_NAMES), std::end(SPECIAL_COLOR_NAMES),
                           [rest](const auto& entry) { return rest == entry.name; }) ||
               is_derived_color_name(rest);
    }
    if (name == kWhite || name == kBlack || name == kDeepBlack)
        return true;
    // The rest is "[Lightness] [Saturation] Hue" or "[Lightness] Gray", one
    // space between words.
    std::vector<std::string_view> words;
    for (size_t start = 0;;) {
        const size_t space = name.find(' ', start);
        words.push_back(
            name.substr(start, space == std::string_view::npos ? space : space - start));
        if (space == std::string_view::npos)
            break;
        start = space + 1;
    }
    if (words.size() > 3)
        return false;
    size_t i = 0;
    if (words.size() > 1 && names_one_of(words[i], kLightnessNames))
        ++i;
    if (words.size() - i == 1 && words[i] == kGray)
        return true;
    if (words.size() - i > 1 && names_one_of(words[i], kSaturationNames))
        ++i;
    return words.size() - i == 1 && names_one_of(words[i], kHueNames);
}

bool parse_hex_color(const char* input, uint32_t& out_rgb) {
    if (input == nullptr) {
        return false;
    }

    while (*input && std::isspace(static_cast<unsigned char>(*input))) {
        ++input;
    }

    // Handle 0x/0X prefix
    if (input[0] == '0' && (input[1] == 'x' || input[1] == 'X')) {
        input += 2;
    }
    // Handle # prefix
    else if (*input == '#') {
        ++input;
    }

    size_t hex_len = 0;
    const char* hex_start = input;
    while (std::isxdigit(static_cast<unsigned char>(input[hex_len]))) {
        ++hex_len;
    }

    // Must be exactly 3, 6, or 8 hex digits (8 = #RRGGBBAA)
    if (hex_len != 3 && hex_len != 6 && hex_len != 8) {
        return false;
    }

    const char* after_hex = input + hex_len;
    while (*after_hex && std::isspace(static_cast<unsigned char>(*after_hex))) {
        ++after_hex;
    }

    if (*after_hex != '\0') {
        return false;
    }

    uint32_t value = 0;
    for (size_t i = 0; i < hex_len; ++i) {
        char c = hex_start[i];
        uint32_t digit;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = 10 + (c - 'a');
        } else {
            digit = 10 + (c - 'A');
        }
        value = (value << 4) | digit;
    }

    // Expand 3-digit shorthand (RGB → RRGGBB)
    if (hex_len == 3) {
        uint32_t r = (value >> 8) & 0xF;
        uint32_t g = (value >> 4) & 0xF;
        uint32_t b = value & 0xF;
        value = (r << 20) | (r << 16) | (g << 12) | (g << 8) | (b << 4) | b;
    } else if (hex_len == 8) {
        // #RRGGBBAA. Alpha is meaningless to every consumer, so SHIFT it off.
        // Masking (value & 0xFFFFFF) would keep GGBBAA and paint the wrong hue:
        // #800080FF would become 0x0080FF, bright azure instead of purple.
        value >>= 8;
    }

    out_rgb = value;
    return true;
}

std::optional<uint32_t> parse_hex_color(const std::string& hex_str) {
    uint32_t rgb = 0;
    if (parse_hex_color(hex_str.c_str(), rgb)) {
        return rgb;
    }
    return std::nullopt;
}

std::optional<uint8_t> parse_hex_alpha(const std::string& hex) {
    uint32_t rgb = 0;
    if (!parse_hex_color(hex.c_str(), rgb)) {
        return std::nullopt;
    }
    // parse_hex_color() accepted it, so the digits are the last run before any
    // trailing whitespace, and eight of them carry an alpha byte.
    size_t end = hex.size();
    while (end > 0 && std::isspace(static_cast<unsigned char>(hex[end - 1]))) {
        --end;
    }
    size_t begin = end;
    while (begin > 0 && std::isxdigit(static_cast<unsigned char>(hex[begin - 1]))) {
        --begin;
    }
    // A "#" or "0x" prefix ends the run: neither '#' nor 'x' is a hex digit.
    if (end - begin != 8) {
        return uint8_t{0xFF};
    }
    const auto nibble = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9')
            return static_cast<uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f')
            return static_cast<uint8_t>(10 + c - 'a');
        return static_cast<uint8_t>(10 + c - 'A');
    };
    return static_cast<uint8_t>((nibble(hex[end - 2]) << 4) | nibble(hex[end - 1]));
}

bool hex_color_is_translucent(const std::string& hex) {
    const auto alpha = parse_hex_alpha(hex);
    return alpha.has_value() && *alpha < 0xFF;
}

std::string color_to_hex_string(uint32_t rgb) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "#%06X", rgb & 0xFFFFFF);
    return std::string(buf);
}

static std::string opaque_color_name(uint32_t rgb) {
    for (const auto& entry : SPECIAL_COLOR_NAMES) {
        if (entry.hex == rgb) {
            return entry.name;
        }
    }
    return helix::describe_color(rgb);
}

std::string get_color_name_from_hex(uint32_t rgb, bool translucent) {
    std::string name = opaque_color_name(rgb);
    if (!translucent) {
        return name;
    }
    float h, s, l;
    rgb_to_hsl(rgb, h, s, l);
    if (l >= kClearLightness && channel_spread(rgb) <= kClearSpread) {
        return std::string(kClear);
    }
    // Shade words say how an opaque color looks; what shows through changes that.
    for (size_t space = name.find(' '); space != std::string::npos; space = name.find(' ')) {
        const std::string_view word = std::string_view(name).substr(0, space);
        if (!names_one_of(word, kLightnessNames) && !names_one_of(word, kSaturationNames)) {
            break;
        }
        name.erase(0, space + 1);
    }
    return std::string(kTranslucentPrefix) + name;
}

bool mentions_color(std::string_view text) {
    // Color words in filament names that no hex is described as, in the languages brands
    // print on their spools.
    static constexpr std::string_view kProductColors[] = {
        "grey",     "brown",   "violet", "turquoise",   "beige",   "ivory",  "cream",    "copper",
        "charcoal", "natural", "olive",  "tan",         "rose",    "khaki",  "lavender", "mint",
        "maroon",   "peach",   "salmon", "transparent", "schwarz", "weiß",   "weiss",    "rot",
        "grün",     "blau",    "gelb",   "grau",        "braun",   "silber", "lila",     "rosa",
        "violett",  "türkis",  "noir",   "blanc",       "rouge",   "bleu",   "vert",     "jaune",
        "gris",     "negro",   "blanco", "rojo",        "azul",    "verde",  "amarillo", "nero",
        "bianco",   "rosso"};
    // A longer color also ends joined words ("Skyblue"); "red" and "tan" end too many others.
    constexpr size_t kMinJoined = 4;
    const auto is_color = [](std::string_view word) {
        const auto same = [word](std::string_view name) {
            return name.size() >= kMinJoined ? text_io::ends_with_ignore_case(word, name)
                                             : text_io::equals_ignore_case(word, name);
        };
        return std::any_of(kHueNames.begin(), kHueNames.end(), same) || same(kWhite) ||
               same(kBlack) || same(kGray) ||
               std::any_of(std::begin(kProductColors), std::end(kProductColors), same) ||
               std::any_of(std::begin(SPECIAL_COLOR_NAMES), std::end(SPECIAL_COLOR_NAMES),
                           [&same](const auto& entry) { return same(entry.name); });
    };
    const auto in_word = [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte >= 0x80 || std::isalpha(byte) != 0;
    };
    for (size_t i = 0; i < text.size();) {
        size_t end = i;
        while (end < text.size() && in_word(text[end])) {
            ++end;
        }
        if (end > i && is_color(text.substr(i, end - i))) {
            return true;
        }
        i = end + 1;
    }
    return false;
}

std::string without_color_words(std::string_view text) {
    std::vector<std::string_view> kept;
    const auto is_shade = [](std::string_view word) {
        return std::any_of(kLightnessNames.begin(), kLightnessNames.end(),
                           [word](std::string_view shade) {
                               return text_io::equals_ignore_case(word, shade);
                           }) ||
               text_io::equals_ignore_case(word, "Translucent");
    };
    constexpr std::string_view kSpace = " \t";
    for (size_t i = text.find_first_not_of(kSpace); i != std::string_view::npos;) {
        const size_t end = std::min(text.find_first_of(kSpace, i), text.size());
        const std::string_view word = text.substr(i, end - i);
        // Hues too, but in a product's name they say what it is made of.
        const bool material = text_io::equals_ignore_case(word, "Wood") ||
                              text_io::equals_ignore_case(word, "Marble");
        if (!material && mentions_color(word)) {
            while (!kept.empty() && is_shade(kept.back())) {
                kept.pop_back();
            }
        } else {
            kept.push_back(word);
        }
        i = text.find_first_not_of(kSpace, end);
    }
    std::string out;
    for (const std::string_view word : kept) {
        out.append(out.empty() ? "" : " ").append(word);
    }
    return out;
}

} // namespace helix
