// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/unique_temp_dir.h"
#include "compact_translation_pack.h"
#include "core/file_io.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "system_settings_manager.h"
#include "translation_loader.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

// The firmware's compact translation packs, read from the files
// scripts/compact_translation_pack.py wrote into tests/fixtures/compact_translation/
// (tests/python/test_compact_translation_pack.py pins the encoder to the same bytes).
// LVGL keeps every registered pack, so each case registers under a language of its
// own and selects English again when done.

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

// A component that hands a literal text prop to a child forwards its
//        translation tag too, so the child follows a language switch.
//
// helix-xml implies a tag from a literal only on the element that receives it
// (label="Fan" reads as label_tag="Fan"); a component that passes $label on
// without $label_tag leaves its child in the startup language.

namespace {

struct Forward {
    const char* component;
    const char* prop;
    const char* value; ///< A literal that has a German translation
};

constexpr Forward kForwards[] = {
    {"button_group_item", "text", "All"},
    {"calib_tile", "label", "Bed Mesh"},
    {"chamber_air_target_row", "label", "Exhaust fan speed"},
    {"connecting_state", "text", "Connecting to network..."},
    {"fan_dial", "fan_name", "Part Fan"},
    {"motion_home_button", "text", "All"},
    {"setting_form_dropdown", "label", "Type:"},
    {"setting_form_macro_field", "label", "Off:"},
    {"setting_section_header", "action_button_text", "Add"},
    {"setting_value_row", "description", "Average draw while printing, in watts"},
    {"tour_preview_chip", "text", "Part"},
    {"tour_preview_step", "text", "Bed mesh"},
};

bool shows(lv_obj_t* obj, const std::string& text) {
    if (lv_obj_check_type(obj, &lv_label_class) && text == lv_label_get_text(obj)) {
        return true;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        if (shows(lv_obj_get_child(obj, static_cast<int32_t>(i)), text)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "a component's forwarded literal follows a language switch",
                 "[xml][translation][i18n]") {
    int n = 0;
    std::string untranslated;
    for (const auto& f : kForwards) {
        helix::SystemSettingsManager::instance().set_language("en");
        helix::ui::UpdateQueue::instance().drain();
        const std::string name = "fwd_tag_probe_" + std::to_string(n++);
        const std::string xml = std::string("<component><view extends=\"lv_obj\" width=\"400\" "
                                            "height=\"300\"><") +
                                f.component + " " + f.prop + "=\"" + f.value +
                                "\"/></view></component>";
        REQUIRE(lv_xml_register_component_from_data(name.c_str(), xml.c_str()) == LV_RESULT_OK);
        auto* root = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), name.c_str(), nullptr));
        REQUIRE(root != nullptr);
        REQUIRE(shows(root, f.value));

        helix::SystemSettingsManager::instance().set_language("de");
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
        const std::string want = lv_tr(f.value);
        REQUIRE(want != f.value);
        if (!shows(root, want)) {
            untranslated += std::string(f.component) + "." + f.prop + " ";
        }
        lv_obj_delete(root);
    }
    CHECK(untranslated == "");
}
