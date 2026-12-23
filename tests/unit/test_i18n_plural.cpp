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

void add_tr(lv_translation_pack_t* pack, const char* tag, const char* text) {
    lv_translation_tag_dsc_t* dsc = lv_translation_add_tag(pack, tag);
    REQUIRE(dsc != nullptr);
    REQUIRE(lv_translation_set_tag_translation(pack, dsc, 0, text) == LV_RESULT_OK);
}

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

TEST_CASE_METHOD(LVGLTestFixture, "tr_plural picks the pack's form for the count's category",
                 "[i18n][plural]") {
    ScopedLanguage restore_lang;

    lv_translation_pack_t* pack = lv_translation_add_dynamic();
    REQUIRE(pack != nullptr);
    REQUIRE(lv_translation_add_language(pack, "ru") == LV_RESULT_OK);
    add_tr(pack, "1 plural-test gadget", "1 штуковина");
    add_tr(pack, "%d plural-test gadgets", "%d штуковины");
    add_tr(pack, "%d plural-test gadgets_one", "%d штуковина");
    add_tr(pack, "%d plural-test gadgets_few", "%d штуковины");
    add_tr(pack, "%d plural-test gadgets_many", "%d штуковин");
    // Only `other` is translated here, so every category falls back to it.
    add_tr(pack, "%d plural-test sprockets", "%d шестерёнок");

    lv_translation_set_language("ru");

    auto pick = [](uint64_t n) {
        return std::string(
            helix::ui::tr_plural("1 plural-test gadget", "%d plural-test gadgets", n));
    };
    CHECK(pick(1) == "1 штуковина");
    CHECK(pick(2) == "%d штуковины");
    CHECK(pick(5) == "%d штуковин");
    CHECK(pick(11) == "%d штуковин");
    CHECK(pick(21) == "%d штуковина");
    CHECK(pick(22) == "%d штуковины");

    SECTION("a missing variant falls back to the other form") {
        for (uint64_t n : {0ULL, 1ULL, 2ULL, 5ULL, 21ULL}) {
            INFO("n=" << n);
            CHECK(std::string(helix::ui::tr_plural(nullptr, "%d plural-test sprockets", n)) ==
                  "%d шестерёнок");
        }
    }

    SECTION("an untranslated key comes back as the English tag") {
        CHECK(std::string(helix::ui::tr_plural("1 plural-test widget", "%d plural-test widgets",
                                               3)) == "%d plural-test widgets");
        CHECK(std::string(helix::ui::tr_plural("1 plural-test widget", "%d plural-test widgets",
                                               1)) == "1 plural-test widget");
    }
}

TEST_CASE("tr_plural keeps the English one/other choice", "[i18n][plural]") {
    // No English pack is loaded: every lookup returns its tag.
    using helix::ui::tr_plural_in;
    CHECK(std::string(tr_plural_in("en", "1 thing", "%d things", 1)) == "1 thing");
    CHECK(std::string(tr_plural_in("en", "1 thing", "%d things", 0)) == "%d things");
    CHECK(std::string(tr_plural_in("en", "1 thing", "%d things", 21)) == "%d things");
    CHECK(std::string(tr_plural_in("en", nullptr, "%d things", 1)) == "%d things");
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
