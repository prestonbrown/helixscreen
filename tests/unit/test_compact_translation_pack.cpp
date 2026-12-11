// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The firmware's compact translation packs, read from the files
// scripts/compact_translation_pack.py wrote into tests/fixtures/compact_translation/
// (tests/python/test_compact_translation_pack.py pins the encoder to the same bytes).
// LVGL keeps every registered pack, so each case registers under a language of its
// own and selects English again when done.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/unique_temp_dir.h"
#include "compact_translation_pack.h"
#include "core/file_io.h"
#include "translation_loader.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

namespace cp = helix::ui::compact_pack;

namespace {

std::string fixture(const std::string& name) {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    const std::string root = pos != std::string::npos ? src.substr(0, pos) + "/" : "";
    return root + "tests/fixtures/compact_translation/" + name;
}

std::string keys_path() {
    return fixture(std::string(cp::kKeysFile));
}

std::string fixture_bytes(const std::string& name) {
    auto bytes = helix::text_io::read_file(fixture(name));
    REQUIRE(bytes.has_value());
    return *bytes;
}

void put_u32(std::string& out, std::size_t at, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out[at + i] = static_cast<char>((v >> (8 * i)) & 0xFF);
}

// A well-formed table holding `strings`, naming `table_hash` as its key table.
std::string make_table(std::string_view magic, const std::vector<std::string>& strings,
                       std::uint32_t table_hash) {
    std::string body;
    for (const auto& s : strings)
        body += s + '\0';
    std::string out(cp::kHeaderSize, '\0');
    out.replace(0, 4, magic);
    put_u32(out, 4, static_cast<std::uint32_t>(strings.size()));
    put_u32(out, 8, table_hash);
    put_u32(out, 12, cp::fnv1a(body));
    return out + body;
}

class ScopedEnglish {
  public:
    ScopedEnglish() = default;
    ~ScopedEnglish() {
        lv_translation_set_language(helix::ui::kIdentityLocale);
    }
    ScopedEnglish(const ScopedEnglish&) = delete;
    ScopedEnglish& operator=(const ScopedEnglish&) = delete;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "A compact pack translates as its XML pack does",
                 "[compact_pack][translation][i18n]") {
    ScopedEnglish restore;
    REQUIRE(cp::register_pack("qx-good", keys_path(), fixture("qx.hxtr")));
    lv_translation_set_language("qx-good");

    CHECK(std::string(lv_tr("Cancel")) == "Annuler");
    CHECK(std::string(lv_tr("\"%s\" failed to load")) == "\"%s\" ne se charge pas");
    CHECK(std::string(lv_tr("Line one\nline two")) == "Ligne un\nligne deux");
    CHECK(std::string(lv_tr("{} of {}")) == "{} sur {}");
    CHECK(std::string(helix::ui::tr_context("buffer|Neutral")) == "Neutre");

    // A key the language has no value for, and one only another language has,
    // read as the key itself: the caller's own pointer, as with no pack at all.
    const char* untranslated = "Untranslated here";
    CHECK(lv_tr(untranslated) == untranslated);
    const char* other_language = "Only in qy";
    CHECK(lv_tr(other_language) == other_language);
}

TEST_CASE_METHOD(LVGLTestFixture, "Languages share one key table",
                 "[compact_pack][translation][i18n]") {
    ScopedEnglish restore;
    REQUIRE(cp::register_pack("qx-shared", keys_path(), fixture("qx.hxtr")));
    REQUIRE(cp::register_pack("qy-shared", keys_path(), fixture("qy.hxtr")));

    lv_translation_set_language("qy-shared");
    CHECK(std::string(lv_tr("Cancel")) == "Abbrechen");
    CHECK(std::string(lv_tr("Untranslated here")) == "Hier übersetzt");
    lv_translation_set_language("qx-shared");
    CHECK(std::string(lv_tr("Cancel")) == "Annuler");
}

TEST_CASE_METHOD(LVGLTestFixture, "A language reads its own key table when it has one",
                 "[compact_pack][translation][i18n]") {
    ScopedEnglish restore;
    const std::string dir = fixture("");

    // qv translates too few keys to share _keys.hxtr; its value table pairs only
    // with _keys.qv.hxtr.
    REQUIRE(cp::register_language("qv", dir));
    lv_translation_set_language("qv");
    CHECK(std::string(lv_tr("Cancel")) == "Cancel (qv)");

    REQUIRE(cp::register_language("qy", dir));
    lv_translation_set_language("qy");
    CHECK(std::string(lv_tr("Cancel")) == "Abbrechen");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "A leftover own key table that does not pair falls back to the shared one",
                 "[compact_pack][translation][i18n]") {
    // A language that was once sparse kept _keys.<lang>.hxtr on a device whose
    // updates only add files; its value table now pairs with _keys.hxtr.
    ScopedEnglish restore;
    helix::test::ScopedTempDir dir("compact_pack_stale_own");
    REQUIRE(helix::text_io::write_file(dir.file(std::string(cp::kKeysFile)),
                                       fixture_bytes(std::string(cp::kKeysFile))));
    REQUIRE(helix::text_io::write_file(dir.file("qs.hxtr"), fixture_bytes("qx.hxtr")));
    REQUIRE(helix::text_io::write_file(dir.file(cp::own_keys_file("qs")),
                                       fixture_bytes(cp::own_keys_file("qv"))));

    REQUIRE(cp::register_language("qs", dir.file("")));
    lv_translation_set_language("qs");
    CHECK(std::string(lv_tr("Cancel")) == "Annuler");
}

TEST_CASE_METHOD(LVGLTestFixture, "A damaged compact pack registers nothing and reads English",
                 "[compact_pack][translation][i18n]") {
    ScopedEnglish restore;
    helix::test::ScopedTempDir dir("compact_pack");
    const std::string good = fixture_bytes("qx.hxtr");

    std::string damaged;
    std::string lang;
    SECTION("truncated") {
        damaged = good.substr(0, good.size() - 5);
        lang = "qx-truncated";
    }
    SECTION("a flipped byte") {
        damaged = good;
        damaged[cp::kHeaderSize + 3] ^= 0x20;
        lang = "qx-flipped";
    }
    SECTION("shorter than its header") {
        damaged = good.substr(0, 10);
        lang = "qx-headerless";
    }
    SECTION("built for another key table") {
        damaged = make_table(cp::kValuesMagic, {"", "x", "", "", "", "", ""}, 0x1234);
        lang = "qx-foreign";
    }
    SECTION("a key table where the value table belongs") {
        damaged = fixture_bytes(std::string(cp::kKeysFile));
        lang = "qx-swapped";
    }
    const std::string path = dir.file("qx.hxtr");
    REQUIRE(helix::text_io::write_file(path, damaged));

    CHECK_FALSE(cp::register_pack(lang, keys_path(), path));
    lv_translation_set_language(lang.c_str());
    const char* tag = "Cancel";
    CHECK(lv_tr(tag) == tag);
}

TEST_CASE_METHOD(LVGLTestFixture, "A missing or damaged key table registers nothing",
                 "[compact_pack][translation][i18n]") {
    ScopedEnglish restore;
    helix::test::ScopedTempDir dir("compact_pack_keys");

    CHECK_FALSE(cp::register_pack("qx-nokeys", dir.file("absent.hxtr"), fixture("qx.hxtr")));

    std::string keys = fixture_bytes(std::string(cp::kKeysFile));
    keys[cp::kHeaderSize + 1] ^= 0x01;
    REQUIRE(helix::text_io::write_file(dir.file("keys.hxtr"), keys));
    CHECK_FALSE(cp::register_pack("qx-badkeys", dir.file("keys.hxtr"), fixture("qx.hxtr")));

    lv_translation_set_language("qx-badkeys");
    const char* tag = "Cancel";
    CHECK(lv_tr(tag) == tag);
}

TEST_CASE("parse_table refuses what does not add up", "[compact_pack]") {
    const std::string table = make_table(cp::kKeysMagic, {"a", "bc"}, 7);
    auto parsed = cp::parse_table(table, cp::kKeysMagic);
    REQUIRE(parsed.has_value());
    CHECK(parsed->table_hash == 7);
    REQUIRE(parsed->strings.size() == 2);
    CHECK(std::string(parsed->strings[1]) == "bc");

    CHECK_FALSE(cp::parse_table(table, cp::kValuesMagic).has_value());

    std::string overcounted = table;
    put_u32(overcounted, 4, 3);
    CHECK_FALSE(cp::parse_table(overcounted, cp::kKeysMagic).has_value());

    std::string undercounted = table;
    put_u32(undercounted, 4, 1);
    CHECK_FALSE(cp::parse_table(undercounted, cp::kKeysMagic).has_value());

    // A body whose last string has no NUL, its hash made to match.
    std::string unterminated = table.substr(0, table.size() - 1);
    put_u32(unterminated, 12, cp::fnv1a(std::string_view(unterminated).substr(cp::kHeaderSize)));
    CHECK_FALSE(cp::parse_table(unterminated, cp::kKeysMagic).has_value());

    const std::string empty = make_table(cp::kKeysMagic, {}, 0);
    auto none = cp::parse_table(empty, cp::kKeysMagic);
    REQUIRE(none.has_value());
    CHECK(none->strings.empty());
}
