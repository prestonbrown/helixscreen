// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl/lvgl.h"

#include <atomic>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace helix::system {

/// Attaches runtime-loaded CJK glyphs to the compiled text faces as LVGL font
/// fallbacks. Three independent reasons load them:
///  - a zh/ja/ko UI language: every face gets its translation bin;
///  - a CJK print filename on screen, in any language: the faces at the
///    filename labels' pixel sizes get a filename bin (common hanzi and kana)
///    chained behind a translation bin of the same size;
///  - Hangul anywhere on screen: the last link of every chain is a stub font
///    that loads the Hangul bin of its pixel size the first time LVGL asks it
///    for a Hangul codepoint, so no caller has to report its text.
/// Main thread only: the fallbacks are read by every label render.
class CjkFontManager {
  public:
    static CjkFontManager& instance();

    void on_language_changed(const std::string& lang);

    bool is_loaded() const {
        return loaded_;
    }

    /// Number of language bins loaded, one per pixel size. Compared against the
    /// count of baked .bin files on disk, this proves every baked bin is reachable
    /// through the face table and every mapped entry resolves to a real file.
    size_t loaded_font_count() const {
        return loaded_fonts_.size();
    }

    /// Load the filename glyphs for the pixel sizes of @p faces (the faces the
    /// filename labels currently use) and attach them to every face of those
    /// sizes. Idempotent per size; a size with no filename bin on disk, or a
    /// face outside the CJK face table, is skipped.
    void ensure_filename_glyphs(std::initializer_list<const lv_font_t*> faces);

    /// Pixel sizes whose filename bin is loaded, ascending.
    std::vector<int> filename_glyph_sizes() const;

    /// Chain the Hangul stub behind every face. Idempotent. Nothing is read from
    /// disk until Hangul text is looked up.
    void enable_hangul();

    /// Pixel sizes whose Hangul font is loaded, ascending.
    std::vector<int> hangul_glyph_sizes() const;

    void shutdown();

  private:
    CjkFontManager() = default;

    static bool needs_cjk(const std::string& lang);
    bool load();
    void unload();
    void relink();
    void load_filename_ui_fonts();
    void destroy_filename_ui_fonts();

    /// A language bin, shared by every face of its pixel size.
    struct FontEntry {
        int px;
        lv_font_t* cjk_font;
    };

    /// The filename glyphs at one pixel size. `ui` is a translation bin of the
    /// same size, owned here only while no UI language has loaded its own.
    struct FilenameFonts {
        int px;
        lv_font_t* names = nullptr;
        lv_font_t* ui = nullptr;
    };

    enum class HangulState { Unloaded, Requested, Ready, Failed };

    /// The Hangul link for one pixel size, shared by every weight. `stub` stays
    /// in the fallback chains for as long as it exists and nothing relinks when
    /// `font` loads: the stub borrows its glyph table and answers for it.
    /// `state` publishes those borrowed fields to a draw thread.
    struct HangulSlot {
        lv_font_t stub{};
        int px = 0;
        std::atomic<HangulState> state{HangulState::Unloaded};
        lv_font_t* font = nullptr;
    };

    static bool hangul_stub_glyph(const lv_font_t* stub, lv_font_glyph_dsc_t* dsc, uint32_t letter,
                                  uint32_t letter_next);
    static void load_hangul(HangulSlot& slot);
    void load_requested_hangul();
    lv_font_t* hangul_stub(int px) const;

    std::vector<std::unique_ptr<HangulSlot>> hangul_;
    std::vector<FontEntry> loaded_fonts_;
    std::vector<FilenameFonts> filename_fonts_;
    std::string current_lang_;
    bool loaded_ = false;
};

} // namespace helix::system
