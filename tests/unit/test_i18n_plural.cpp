// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_i18n_plural.cpp
 * @brief CLDR plural categories, and count strings picking their per-category
 *        form from a translation pack (prestonbrown/helixscreen#1808).
 */

#include "../lvgl_test_fixture.h"
#include "display_format.h"
#include "display_numbering.h"
#include "i18n_plural.h"
#include "lane_count_label.h"
#include "lvgl.h"
#include "translation_loader.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::plural_category;
using helix::ui::PluralCategory;

namespace {

// Packs cannot be unregistered, but selecting a language no pack declares makes
// every later lookup miss again, which is what the rest of the suite assumes.
class ScopedLanguage {
  public:
    ScopedLanguage() = default;
    ~ScopedLanguage() {
        lv_translation_set_language(helix::ui::kIdentityLocale);
    }
    ScopedLanguage(const ScopedLanguage&) = delete;
    ScopedLanguage& operator=(const ScopedLanguage&) = delete;
};

constexpr uint64_t kDayMs = 86400000ULL;

} // namespace

TEST_CASE("plural_category follows CLDR integer rules", "[i18n][plural]") {
    using C = PluralCategory;
    struct Row {
        const char* lang;
        C form;
        std::vector<uint64_t> counts;
    };
    const Row rows[] = {
        {"ru", C::One, {1, 21, 101}},
        {"ru", C::Few, {2, 3, 4, 22, 24, 122}},
        {"ru", C::Many, {0, 5, 11, 12, 13, 14, 20, 25, 111, 112}},
        // Unlike Russian, Polish `one` is exactly 1.
        {"pl", C::One, {1}},
        {"pl", C::Few, {2, 4, 22, 24, 122}},
        {"pl", C::Many, {0, 5, 12, 14, 21, 25, 101, 112}},
        {"en", C::One, {1}},
        {"en", C::Other, {0, 2, 21, 1000000}},
        {"de", C::Other, {0, 1000000}},
        {"nl", C::One, {1}},
        {"tr", C::Other, {2}},
        // es and it add CLDR's `many` for exact millions.
        {"es", C::One, {1}},
        {"es", C::Other, {0, 2, 1000001}},
        {"es", C::Many, {1000000, 2000000}},
        {"it", C::Many, {1000000}},
        // fr and pt treat 0 as singular, and also have the million `many`.
        {"fr", C::One, {0, 1}},
        {"fr", C::Other, {2, 1000001}},
        {"fr", C::Many, {1000000}},
        {"pt", C::One, {0, 1}},
        {"ja", C::Other, {0, 1, 2, 5}},
        {"zh", C::Other, {1}},
        {"ko", C::Other, {1}},
        // The primary subtag decides; an unknown language reads as English.
        {"ru_RU", C::Few, {3}},
        {"pt-BR", C::One, {0}},
        {"zh_CN", C::Other, {1}},
        {"xx", C::One, {1}},
        {"", C::Other, {2}},
    };
    for (const auto& row : rows) {
        for (const uint64_t n : row.counts) {
            INFO(row.lang << " n=" << n);
            CHECK(plural_category(row.lang, n) == row.form);
        }
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "count strings agree with the count in the shipped packs",
                 "[i18n][plural][format_utils]") {
    using helix::ui::LaneNoun;
    ScopedLanguage restore_lang;
    struct Row {
        const char* lang;
        std::optional<LaneNoun> noun; // none: the relative time, n days ago
        int n;
        const char* text;
    };
    const Row rows[] = {
        {"ru", std::nullopt, 1, "1 день назад"},
        {"ru", std::nullopt, 2, "2 дня назад"},
        {"ru", std::nullopt, 5, "5 дней назад"},
        {"ru", std::nullopt, 11, "11 дней назад"},
        {"ru", std::nullopt, 21, "21 день назад"},
        {"ru", std::nullopt, 22, "22 дня назад"},
        {"ru", LaneNoun::Slot, 1, "1 слот"},
        {"ru", LaneNoun::Slot, 4, "4 слота"},
        {"ru", LaneNoun::Slot, 12, "12 слотов"},
        {"ru", LaneNoun::Lane, 1, "1 канал"},
        {"ru", LaneNoun::Lane, 21, "21 канал"},
        {"ru", LaneNoun::Toolhead, 2, "2 печатающие головки"},
        {"ru", LaneNoun::Toolhead, 5, "5 печатающих головок"},
        {"de", LaneNoun::Lane, 1, "1 Spur"},
        {"de", LaneNoun::Lane, 4, "4 Spuren"},
        {"de", LaneNoun::Toolhead, 1, "1 Werkzeugkopf"},
        // French counts zero with the singular too.
        {"fr", LaneNoun::Slot, 0, "0 emplacement"},
        {"fr", LaneNoun::Slot, 1, "1 emplacement"},
        {"fr", LaneNoun::Slot, 2, "2 emplacements"},
    };
    for (const auto& row : rows) {
        INFO(row.lang << " n=" << row.n << " " << row.text);
        helix::ui::ensure_translation_loaded(row.lang);
        lv_translation_set_language(row.lang);
        const std::string got = row.noun
                                    ? helix::ui::lane_count_label(*row.noun, row.n)
                                    : helix::display_format::format_relative_time(row.n * kDayMs);
        CHECK(got == row.text);
    }
}
