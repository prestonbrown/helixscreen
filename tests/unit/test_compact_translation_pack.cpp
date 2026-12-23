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
    SECTION("built for another key table") {
        damaged = make_table(cp::kValuesMagic, {"", "x", "", "", "", "", ""}, 0x1234);
        lang = "qx-foreign";
    }
    const std::string path = dir.file("qx.hxtr");
    REQUIRE(helix::text_io::write_file(path, damaged));

    CHECK_FALSE(cp::register_pack(lang, keys_path(), path));
    lv_translation_set_language(lang.c_str());
    const char* tag = "Cancel";
    CHECK(lv_tr(tag) == tag);
}
