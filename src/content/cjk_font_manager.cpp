// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "cjk_font_manager.h"

#include "core/gcode_filename.h"
#include "core/locale_code.h"
#include "core/noto_sans_fonts.h"
#include "core/update_queue.h"
#include "spdlog/spdlog.h"

#include <algorithm>
#include <chrono>

#ifndef HELIX_MAX_FONT_TIER
#define HELIX_MAX_FONT_TIER 6 // default: all tiers (micro=0 .. xxlarge=6)
#endif

namespace helix::system {

namespace {

struct FaceRow {
    lv_font_t* compiled;
    const char* bin_filename;
    int px;
};

#define HELIX_CJK_FACE(face, bin, px) {&face, bin, px},
const FaceRow kFaces[] = {
#include "cjk_font_faces.inc"
};
#undef HELIX_CJK_FACE

constexpr const char* kCjkFontDir = "A:assets/fonts/cjk/";
constexpr const char* kFilenameFontDir = "A:assets/fonts/cjk/filename/";
constexpr const char* kHangulFontDir = "A:assets/fonts/cjk/hangul/";
constexpr int kSmallestHangulPx = 8;
constexpr int kLargestHangulPx = 64;

// The bitmaps stay in the file and are read per glyph drawn; only the glyph
// table is held in memory, about 56 KB per size.
lv_font_t* open_hangul_bin(int px) {
    const std::string path =
        std::string(kHangulFontDir) + "noto_sans_hangul_" + std::to_string(px) + ".bin";
    lv_binfont_dsc_t dsc{};
    dsc.path = path.c_str();
    dsc.dynamic_glyph_load = true;
    return lv_binfont_create_ex(&dsc);
}

// A package carries only the sizes its panel's text styles use, so a face
// outside them takes the nearest size below, then above.
lv_font_t* load_hangul_bin(int px) {
    for (int at = px; at >= kSmallestHangulPx; --at) {
        if (lv_font_t* font = open_hangul_bin(at))
            return font;
    }
    for (int at = px + 1; at <= kLargestHangulPx; ++at) {
        if (lv_font_t* font = open_hangul_bin(at))
            return font;
    }
    return nullptr;
}

lv_font_t* load_bin(const std::string& path) {
    lv_font_t* font = lv_binfont_create(path.c_str());
    if (!font) {
        spdlog::warn("[CjkFontManager] Failed to load: {}", path);
    }
    return font;
}

} // namespace

CjkFontManager& CjkFontManager::instance() {
    static CjkFontManager s_instance;
    return s_instance;
}

bool CjkFontManager::needs_cjk(const std::string& lang) {
    const std::string_view base = locale_base_language(lang);
    return base == "zh" || base == "ja" || base == "ko";
}

void CjkFontManager::on_language_changed(const std::string& lang) {
    if (needs_cjk(lang)) {
        if (!loaded_) {
            if (!load()) {
                spdlog::warn("[CjkFontManager] Failed to load CJK fonts for '{}'", lang);
            }
        }
        current_lang_ = lang;
    } else {
        if (loaded_) {
            unload();
        }
        current_lang_.clear();
    }
}

// Every fallback pointer is derived here from what is loaded, so the language,
// filename and Hangul paths never have to know about each other's links.
void CjkFontManager::relink() {
    auto filename_at = [this](int px) -> const FilenameFonts* {
        for (const auto& f : filename_fonts_) {
            if (f.px == px && f.names)
                return &f;
        }
        return nullptr;
    };
    for (const auto& row : kFaces) {
        const FilenameFonts* names = filename_at(row.px);
        lv_font_t* hangul = hangul_stub(row.px);
        lv_font_t* lang = nullptr;
        for (auto& entry : loaded_fonts_) {
            if (entry.px == row.px)
                lang = entry.cjk_font;
        }
        if (lang) {
            lang->fallback = names ? names->names : hangul;
            row.compiled->fallback = lang;
        } else if (names) {
            row.compiled->fallback = names->ui ? names->ui : names->names;
        } else {
            row.compiled->fallback = hangul;
        }
    }
    for (auto& f : filename_fonts_) {
        if (f.ui)
            f.ui->fallback = f.names;
        if (f.names)
            f.names->fallback = hangul_stub(f.px);
    }
}

lv_font_t* CjkFontManager::hangul_stub(int px) const {
    for (const auto& slot : hangul_) {
        if (slot->px == px)
            return &slot->stub;
    }
    return nullptr;
}

bool CjkFontManager::hangul_stub_glyph(const lv_font_t* stub, lv_font_glyph_dsc_t* dsc,
                                       uint32_t letter, uint32_t letter_next) {
    if (!helix::gcode::is_hangul(letter))
        return false;
    auto* slot = static_cast<HangulSlot*>(stub->user_data);
    HangulState state = slot->state.load(std::memory_order_acquire);
    if (state == HangulState::Unloaded || state == HangulState::Requested) {
        if (!helix::ui::is_main_thread()) {
            // A draw thread opens no file: the main thread loads, then lays the
            // text out again.
            HangulState unasked = HangulState::Unloaded;
            if (slot->state.compare_exchange_strong(unasked, HangulState::Requested)) {
                helix::ui::queue_update("cjk_hangul_load",
                                        [] { instance().load_requested_hangul(); });
            }
            return false;
        }
        load_hangul(*slot);
        state = slot->state.load(std::memory_order_relaxed);
    }
    return state == HangulState::Ready && slot->font->get_glyph_dsc(stub, dsc, letter, letter_next);
}

// One attempt per size: a size that fails stays failed, so a missing file costs
// one warning and no read per glyph.
void CjkFontManager::load_hangul(HangulSlot& slot) {
    const auto start = std::chrono::steady_clock::now();
    lv_font_t* font = load_hangul_bin(slot.px);
    if (!font) {
        spdlog::warn("[CjkFontManager] No Hangul font for {}px under {}", slot.px, kHangulFontDir);
        slot.state.store(HangulState::Failed, std::memory_order_release);
        return;
    }
    // LVGL draws a glyph through the font that described it, which is the stub.
    // line_height and base_line are the stub's own: a label takes its metrics
    // from the face at the head of the chain.
    slot.stub.dsc = font->dsc;
    slot.stub.get_glyph_bitmap = font->get_glyph_bitmap;
    slot.stub.release_glyph = font->release_glyph;
    slot.stub.line_height = font->line_height;
    slot.stub.base_line = font->base_line;
    slot.stub.subpx = font->subpx;
    slot.stub.kerning = font->kerning;
    slot.font = font;
    slot.state.store(HangulState::Ready, std::memory_order_release);
    spdlog::info("[CjkFontManager] Hangul glyphs at {}px loaded in {:.1f} ms", slot.px,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                     .count());
}

void CjkFontManager::load_requested_hangul() {
    bool loaded = false;
    for (auto& slot : hangul_) {
        if (slot->state.load(std::memory_order_acquire) != HangulState::Requested)
            continue;
        load_hangul(*slot);
        loaded = loaded || slot->state.load(std::memory_order_relaxed) == HangulState::Ready;
    }
    if (loaded)
        lv_obj_report_style_change(nullptr);
}

void CjkFontManager::enable_hangul() {
#if HELIX_HAS_CJK
    if (!hangul_.empty())
        return;
    for (const auto& row : kFaces) {
        if (hangul_stub(row.px))
            continue;
        auto slot = std::make_unique<HangulSlot>();
        slot->px = row.px;
        slot->stub.get_glyph_dsc = &CjkFontManager::hangul_stub_glyph;
        slot->stub.user_data = slot.get();
        hangul_.push_back(std::move(slot));
    }
    relink();
#endif
}

std::vector<int> CjkFontManager::hangul_glyph_sizes() const {
    std::vector<int> sizes;
    for (const auto& slot : hangul_) {
        if (slot->state.load(std::memory_order_acquire) == HangulState::Ready)
            sizes.push_back(slot->px);
    }
    std::sort(sizes.begin(), sizes.end());
    return sizes;
}

bool CjkFontManager::load() {
    spdlog::info("[CjkFontManager] Loading CJK runtime fonts...");

    for (const auto& row : kFaces) {
        const bool have = std::any_of(loaded_fonts_.begin(), loaded_fonts_.end(),
                                      [&row](const FontEntry& e) { return e.px == row.px; });
        if (have)
            continue;
        // A package leaves out the sizes no text on its panel uses, so a missing bin is normal.
        const std::string path = std::string(kCjkFontDir) + row.bin_filename;
        if (lv_font_t* cjk = lv_binfont_create(path.c_str())) {
            loaded_fonts_.push_back({row.px, cjk});
        } else {
            spdlog::info("[CjkFontManager] No CJK font at {}px, skipped", row.px);
        }
    }

    if (loaded_fonts_.empty()) {
        spdlog::error("[CjkFontManager] No CJK fonts loaded — check assets/fonts/cjk/");
        return false;
    }

    loaded_ = true;
    relink();
    // The language bins now sit in front of the filename glyphs.
    destroy_filename_ui_fonts();
    spdlog::info("[CjkFontManager] Loaded {} CJK fallback fonts", loaded_fonts_.size());
    return true;
}

void CjkFontManager::unload() {
    if (!loaded_)
        return;

    spdlog::info("[CjkFontManager] Unloading {} CJK fonts", loaded_fonts_.size());

    // Relink before destroying, so no render call can follow a dangling pointer.
    loaded_ = false;
    std::vector<FontEntry> doomed;
    doomed.swap(loaded_fonts_);
    load_filename_ui_fonts();
    relink();
    for (auto& entry : doomed) {
        lv_binfont_destroy(entry.cjk_font);
    }
    current_lang_.clear();
}

void CjkFontManager::load_filename_ui_fonts() {
    if (loaded_)
        return;
    for (auto& f : filename_fonts_) {
        if (!f.names || f.ui)
            continue;
        for (const auto& row : kFaces) {
            if (row.px == f.px) {
                f.ui = load_bin(std::string(kCjkFontDir) + row.bin_filename);
                break;
            }
        }
    }
}

void CjkFontManager::destroy_filename_ui_fonts() {
    std::vector<lv_font_t*> doomed;
    for (auto& f : filename_fonts_) {
        if (f.ui) {
            doomed.push_back(f.ui);
            f.ui = nullptr;
        }
    }
    relink();
    for (lv_font_t* font : doomed) {
        lv_binfont_destroy(font);
    }
}

void CjkFontManager::ensure_filename_glyphs(std::initializer_list<const lv_font_t*> faces) {
#if HELIX_HAS_CJK
    bool added = false;
    for (const lv_font_t* face : faces) {
        const auto row = std::find_if(std::begin(kFaces), std::end(kFaces),
                                      [face](const FaceRow& r) { return r.compiled == face; });
        if (row == std::end(kFaces))
            continue;
        const int px = row->px;
        const bool known = std::any_of(filename_fonts_.begin(), filename_fonts_.end(),
                                       [px](const FilenameFonts& f) { return f.px == px; });
        if (known)
            continue;
        // A size with no bin (pruned, or a high-DPI rung) is remembered as
        // tried, so later filenames do not retry the open.
        FilenameFonts fonts{px};
        fonts.names = lv_binfont_create((std::string(kFilenameFontDir) + "noto_sans_cjk_filename_" +
                                         std::to_string(px) + ".bin")
                                            .c_str());
        spdlog::info("[CjkFontManager] Filename glyphs at {}px: {}", px,
                     fonts.names ? "loaded" : "no bin, skipped");
        filename_fonts_.push_back(fonts);
        added = added || fonts.names != nullptr;
    }
    if (added) {
        load_filename_ui_fonts();
        relink();
        // A label laid out before this load measured its CJK text with missing
        // glyphs; a style refresh makes every label measure and wrap it again.
        lv_obj_report_style_change(nullptr);
    }
#else
    (void)faces;
#endif
}

std::vector<int> CjkFontManager::filename_glyph_sizes() const {
    std::vector<int> sizes;
    for (const auto& f : filename_fonts_) {
        if (f.names)
            sizes.push_back(f.px);
    }
    std::sort(sizes.begin(), sizes.end());
    return sizes;
}

void CjkFontManager::shutdown() {
    std::vector<FilenameFonts> doomed;
    doomed.swap(filename_fonts_);
    std::vector<std::unique_ptr<HangulSlot>> hangul;
    hangul.swap(hangul_);
    if (loaded_)
        unload();
    else
        relink();
    for (auto& f : doomed) {
        if (f.ui)
            lv_binfont_destroy(f.ui);
        if (f.names)
            lv_binfont_destroy(f.names);
    }
    for (auto& slot : hangul) {
        if (slot->font)
            lv_binfont_destroy(slot->font);
    }
}

} // namespace helix::system
