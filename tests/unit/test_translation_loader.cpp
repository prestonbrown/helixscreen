// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_language.h"
#include "../test_helpers/unique_temp_dir.h"
#include "compact_translation_pack.h"
#include "core/data_root_resolver.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl.h"
#include "system_settings_manager.h"
#include "translation_loader.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

// Counts LVGL log lines containing a needle. No other test installs a print
// callback, so restoring nullptr (LVGL's default path) is a faithful restore.
int g_missing_lang_lines = 0;

std::string fixture_path() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    std::string root = pos != std::string::npos ? src.substr(0, pos) + "/" : "";
    return root + "tests/fixtures/translation_key_cases.json";
}

} // namespace

// Covers the English-pack skip in helix::ui::ensure_translation_loaded() and
// the warn-once behaviour it depends on
// (patches/lvgl_translation_warn_once.patch). The two are one change: skipping
// en.xml is only tolerable because LVGL no longer logs "language is not found"
// on every single lookup.

TEST_CASE_METHOD(LVGLTestFixture, "Every selectable language has a compact pack in the tree",
                 "[translation][i18n]") {
    // The build writes the packs from ui_xml/translations/*.xml (TRANS_HXTR in
    // mk/translations.mk); a language without one would show English.
    const std::string dir = helix::asset_path("ui_xml/translations/");
    int checked = 0;
    for (int i = 1;; ++i) {
        const std::string lang = helix::SystemSettingsManager::language_index_to_code(i);
        if (lang == helix::ui::kIdentityLocale)
            break;
        INFO("language " << lang);
        CHECK(helix::ui::compact_pack::register_language(lang, dir));
        ++checked;
    }
    REQUIRE(checked >= 9);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "lv_tr from another thread survives language switches and pack loads",
                 "[translation][threading]") {
    REQUIRE(lv_xml_register_translation_from_data(
                "<translations languages=\"de fr\">"
                "  <translation tag=\"tr_threadsafe_tag\" de=\"Hallo\" fr=\"Bonjour\"/>"
                "</translations>") == LV_RESULT_OK);
    helix::ScopedLanguage restore(helix::ui::kIdentityLocale);

    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::atomic<long> lookups{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const char* s = lv_tr("tr_threadsafe_tag");
            if (std::strcmp(s, "Hallo") != 0 && std::strcmp(s, "Bonjour") != 0 &&
                std::strcmp(s, "tr_threadsafe_tag") != 0)
                bad.fetch_add(1, std::memory_order_relaxed);
            lookups.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // Overlap is only real once the reader is running; a loaded machine can
    // otherwise finish the whole writer loop before the thread is scheduled.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (lookups.load() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    const bool reader_started = lookups.load() > 0;

    const char* langs[] = {"de", "fr", "en"};
    for (int i = 0; i < 3000; i++) {
        lv_translation_set_language(langs[i % 3]);
        // A language switch loads the target locale's pack while lookups run.
        if (i % 600 == 0) {
            std::string lang = "zz" + std::to_string(i);
            std::string pack = "<translations languages=\"" + lang +
                               "\">"
                               "<translation tag=\"tr_threadsafe_tag\" " +
                               lang + "=\"x\"/></translations>";
            REQUIRE(lv_xml_register_translation_from_data(pack.c_str()) == LV_RESULT_OK);
        }
    }

    stop = true;
    reader.join();

    REQUIRE(reader_started);
    CHECK(bad.load() == 0);
}

// helix::ui::is_translation_key() decides which literals the XML engine gives an
// implied translation tag; the extractor's should_skip_text() decides which ones
// become catalog keys. tests/fixtures/translation_key_cases.json holds the
// verdicts both must reach, and tests/python/test_implied_tags.py checks the
// Python side against the same file.

TEST_CASE("is_translation_key agrees with the extractor on every fixture case",
          "[translation][implied_tags]") {
    std::ifstream f(fixture_path());
    REQUIRE(f.is_open());
    auto j = nlohmann::json::parse(f, nullptr, false);
    REQUIRE_FALSE(j.is_discarded());
    const auto& cases = j["cases"];
    REQUIRE(cases.size() > 1000);

    size_t disagreements = 0;
    for (const auto& c : cases) {
        const std::string text = c[0].get<std::string>();
        const bool expected = c[1].get<bool>();
        if (helix::ui::is_translation_key(text) != expected) {
            ++disagreements;
            UNSCOPED_INFO("\"" << text << "\" expected " << (expected ? "key" : "non-key"));
        }
    }
    CHECK(disagreements == 0);
}
