// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The theme's small_text: which typeface font_small and font_xs are drawn in.
//
// Each of the two tokens names one font object owned here, for the life of the
// process. A widget's style keeps the font pointer it was built with, so changing
// what the object holds restyles built widgets and later ones alike; pointing the
// token at another face would reach only widgets built afterwards.

#include "helix-xml/src/xml/lv_xml.h"
#include "theme_manager.h"
#include "theme_manager_internal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <string>

namespace {

struct SmallText {
    const char* token;
    const char* face_name; ///< the name `font` is registered under
    lv_font_t font{};
    const lv_font_t* standard = nullptr;
    std::string standard_name;
    helix::UiBreakpoint tier = helix::UiBreakpoint::Medium;
};

SmallText g_small[] = {
    {"font_small", "helix_text_small"},
    {"font_xs", "helix_text_xs"},
};

/// A monospaced letter is wider than the UI typeface's at one size, so the technical face
/// is drawn about a tenth smaller, down to the smallest size that reads at arm's length.
constexpr int kTechnicalPercent = 90;
constexpr int kTechnicalMinPx = 12;

/// A build without a mono size may register another face under its name.
bool is_monospaced(const lv_font_t* face) {
    return lv_font_get_glyph_width(face, 'i', 0) == lv_font_get_glyph_width(face, 'W', 0);
}

const lv_font_t* technical_face(const std::string& standard_name) {
    const size_t digits = standard_name.find_last_not_of("0123456789") + 1;
    const int px = std::atoi(standard_name.c_str() + digits);
    if (px < kTechnicalMinPx) {
        return nullptr; // never larger than the face it stands in for
    }
    for (int size = std::max(px * kTechnicalPercent / 100, kTechnicalMinPx);
         size >= kTechnicalMinPx; --size) {
        const std::string name = "source_code_pro_" + std::to_string(size);
        const lv_font_t* face = lv_xml_get_font_silent(nullptr, name.c_str());
        if (face && is_monospaced(face)) {
            return face;
        }
    }
    return nullptr;
}

void fill(SmallText& s) {
    const lv_font_t* face = nullptr;
    // Below Medium a row has no width to spare for the wider letters.
    if (helix::active_theme().properties.small_text == helix::SmallTextFace::Technical &&
        s.tier >= helix::UiBreakpoint::Medium) {
        face = technical_face(s.standard_name);
    }
    s.font = face ? *face : *s.standard;
    // The standard face draws whatever this one lacks, and carries the runtime CJK
    // fallback, which is linked to it after this copy is made.
    s.font.fallback = s.standard;
}

} // namespace

const char* helix::theme::detail::bind_small_text_face(const std::string& token,
                                                       const char* standard_face,
                                                       UiBreakpoint tier) {
    const auto it = std::find_if(std::begin(g_small), std::end(g_small),
                                 [&](const SmallText& s) { return token == s.token; });
    if (it == std::end(g_small)) {
        return standard_face;
    }
    const lv_font_t* standard = lv_xml_get_font_silent(nullptr, standard_face);
    if (!standard) {
        return standard_face;
    }
    it->standard = standard;
    it->standard_name = standard_face;
    it->tier = tier;
    fill(*it);
    if (lv_xml_get_font_silent(nullptr, it->face_name) != &it->font) {
        lv_xml_register_font(nullptr, it->face_name, &it->font);
    }
    return it->face_name;
}

void helix::theme::detail::refresh_small_text_faces() {
    for (SmallText& s : g_small) {
        if (s.standard) {
            fill(s);
        }
    }
}

const lv_font_t* helix::theme_compiled_face(const lv_font_t* font) {
    for (const SmallText& s : g_small) {
        if (font == &s.font) {
            return s.standard;
        }
    }
    return font;
}
