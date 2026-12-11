// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers the English-pack skip in helix::ui::ensure_translation_loaded() and
// the warn-once behaviour it depends on
// (patches/lvgl_translation_warn_once.patch). The two are one change: skipping
// en.xml is only tolerable because LVGL no longer logs "language is not found"
// on every single lookup.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/unique_temp_dir.h"
#include "compact_translation_pack.h"
#include "core/data_root_resolver.h"
#include "system_settings_manager.h"
#include "translation_loader.h"

#include <filesystem>
#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

// Counts LVGL log lines containing a needle. No other test installs a print
// callback, so restoring nullptr (LVGL's default path) is a faithful restore.
int g_missing_lang_lines = 0;

void counting_log_cb(lv_log_level_t level, const char* buf) {
    if (level == LV_LOG_LEVEL_WARN &&
        std::string(buf).find("language is not found") != std::string::npos) {
        ++g_missing_lang_lines;
    }
}

class ScopedLogCounter {
  public:
    ScopedLogCounter() {
        g_missing_lang_lines = 0;
        lv_log_register_print_cb(counting_log_cb);
    }
    ~ScopedLogCounter() {
        lv_log_register_print_cb(nullptr);
    }
    ScopedLogCounter(const ScopedLogCounter&) = delete;
    ScopedLogCounter& operator=(const ScopedLogCounter&) = delete;

    static int count() {
        return g_missing_lang_lines;
    }
};

// Packs cannot be unregistered (LVGL has no remove API), but selecting a
// language no pack declares makes every lookup miss again, which is what the
// rest of the suite assumes.
class ScopedLanguage {
  public:
    ScopedLanguage() = default;
    ~ScopedLanguage() {
        lv_translation_set_language(helix::ui::kIdentityLocale);
    }
    ScopedLanguage(const ScopedLanguage&) = delete;
    ScopedLanguage& operator=(const ScopedLanguage&) = delete;
};

// Points asset_path() at a scratch root for one test and removes it after.
class ScopedAssetRoot {
  public:
    ScopedAssetRoot()
        : saved_(helix::asset_root()), root_(helix::test::unique_temp_dir("translation_root")) {
        std::filesystem::create_directories(translations());
        helix::set_asset_root(root_);
    }
    ~ScopedAssetRoot() {
        helix::set_asset_root(saved_);
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }
    ScopedAssetRoot(const ScopedAssetRoot&) = delete;
    ScopedAssetRoot& operator=(const ScopedAssetRoot&) = delete;

    std::filesystem::path translations() const {
        return std::filesystem::path(root_) / "ui_xml" / "translations";
    }

  private:
    std::string saved_;
    std::string root_;
};

std::filesystem::path compact_fixture(const std::string& name) {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    const std::string root = pos != std::string::npos ? src.substr(0, pos) + "/" : "";
    return root + "tests/fixtures/compact_translation/" + name;
}

} // namespace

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

TEST_CASE_METHOD(LVGLTestFixture, "A language loads from its compact pack, never its XML",
                 "[translation][i18n]") {
    ScopedLanguage restore_lang;
    ScopedAssetRoot root;
    namespace fs = std::filesystem;

    // The XML alone: nothing loads, so the UI stays English.
    fs::copy_file(compact_fixture("qx.xml"), root.translations() / "qx.xml");
    helix::ui::ensure_translation_loaded("qx");
    lv_translation_set_language("qx");
    const char* tag = "Cancel";
    CHECK(lv_translation_get(tag) == tag);

    // The pack beside it: the language loads.
    fs::copy_file(compact_fixture("qx.hxtr"), root.translations() / "qx.hxtr");
    fs::copy_file(compact_fixture("_keys.hxtr"), root.translations() / "_keys.hxtr");
    helix::ui::ensure_translation_loaded("qx");
    lv_translation_set_language("qx");
    CHECK(std::string(lv_translation_get(tag)) == "Annuler");
}

TEST_CASE_METHOD(LVGLTestFixture, "English registers no translation pack", "[translation][i18n]") {
    ScopedLanguage restore_lang;

    helix::ui::ensure_translation_loaded(helix::ui::kIdentityLocale);
    lv_translation_set_language(helix::ui::kIdentityLocale);

    // With no pack registered for the selected language, lv_translation_get()
    // hands back the caller's own pointer. A registered pack — even an
    // identity one like en.xml — returns its own heap copy instead, so pointer
    // identity is what distinguishes "skipped" from "loaded", not string
    // equality (en.xml maps every tag to itself).
    const char* tag = "Cancel";
    REQUIRE(lv_translation_get(tag) == tag);
}

TEST_CASE_METHOD(LVGLTestFixture, "Non-English locales still load their pack",
                 "[translation][i18n]") {
    ScopedLanguage restore_lang;

    helix::ui::ensure_translation_loaded("de");
    lv_translation_set_language("de");

    const char* tag = "Cancel";
    const char* translated = lv_translation_get(tag);

    // Guards the early return in ensure_translation_loaded(): a predicate that
    // matched every locale rather than just "en" would leave this returning
    // the tag itself.
    REQUIRE(translated != tag);
    REQUIRE(std::string(translated) == "Abbrechen");
}

TEST_CASE_METHOD(LVGLTestFixture, "Missing-language warning is logged once per language",
                 "[translation][i18n]") {
    ScopedLanguage restore_lang;
    ScopedLogCounter counter;

    // A locale nothing registers a pack for — the same situation English is in
    // once en.xml is skipped, but without depending on which packs earlier
    // tests in this shard happened to leave behind.
    lv_translation_set_language("qq-nonexistent");
    for (int i = 0; i < 50; ++i) {
        (void)lv_translation_get("Cancel");
    }

    // Before the patch this was 50 — one warning per lv_tr() call, which is
    // the entire reason en.xml was being loaded.
    REQUIRE(ScopedLogCounter::count() == 1);

    // Switching language must re-arm the warning, or a genuinely missing pack
    // for a language the user switches into would go unreported forever.
    lv_translation_set_language("zz-nonexistent");
    (void)lv_translation_get("Cancel");
    REQUIRE(ScopedLogCounter::count() == 2);

    // ...and stay armed only once for the new language too.
    for (int i = 0; i < 10; ++i) {
        (void)lv_translation_get("Cancel");
    }
    REQUIRE(ScopedLogCounter::count() == 2);
}

TEST_CASE_METHOD(LVGLTestFixture, "A regional variant reads its own string, else its base's",
                 "[translation][i18n]") {
    ScopedLanguage restore_lang;

    helix::ui::ensure_translation_loaded("en-GB");
    lv_translation_set_language("en-GB");

    // The variant's own value.
    CHECK(std::string(lv_translation_get("Color")) == "Colour");
    CHECK(std::string(lv_translation_get("Bed Leveling")) == "Bed Levelling");
    // Empty in en-GB.yml: the base language's text, which for en is the tag.
    CHECK(std::string(lv_translation_get("Cancel")) == "Cancel");

    // A variant whose pack does not exist reads the English source text, never
    // an empty string or a dotted key.
    helix::ui::ensure_translation_loaded("qq-ZZ");
    lv_translation_set_language("qq-ZZ");
    const char* tag = "Color";
    CHECK(lv_translation_get(tag) == tag);
}

TEST_CASE_METHOD(LVGLTestFixture, "A context key reads its own sense, and its text in English",
                 "[translation][i18n]") {
    ScopedLanguage restore_lang;

    lv_translation_set_language(helix::ui::kIdentityLocale);
    CHECK(std::string(helix::ui::tr_context("buffer|Neutral")) == "Neutral");

    helix::ui::ensure_translation_loaded("zh");
    lv_translation_set_language("zh");
    CHECK(std::string(helix::ui::tr_context("buffer|Neutral")) == "中位");
    CHECK(std::string(lv_tr("Neutral")) == "中性");
    // A bar inside an ordinary string is not a context prefix.
    CHECK(std::string(helix::ui::tr_context("ON: {} | OFF: {}")) == lv_tr("ON: {} | OFF: {}"));
}
