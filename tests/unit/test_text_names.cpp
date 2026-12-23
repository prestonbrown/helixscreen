// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_exclude_object_badges.h"
#include "ui_fonts.h"
#include "ui_text.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/zero_lane_numbering.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::get_owned_user_string;
using helix::ui::set_owned_user_string;
using namespace helix::ui;

TEST_CASE_METHOD(LVGLTestFixture, "set_owned_user_string stores and replaces its own copy",
                 "[ui_utils][l069]") {
    lv_obj_t* obj = lv_obj_create(lv_screen_active());
    // A view into a larger buffer: size() bytes are copied and terminated.
    const std::string backing = "prefix|payload|suffix";
    REQUIRE(set_owned_user_string(obj, std::string_view(backing.data() + 7, 7)));
    REQUIRE(get_owned_user_string(obj) != nullptr);
    CHECK(std::string(get_owned_user_string(obj)) == "payload");

    // The cleanup handler is registered once, or teardown would free twice.
    const uint32_t events = lv_obj_get_event_count(obj);
    REQUIRE(set_owned_user_string(obj, "second-and-longer"));
    CHECK(std::string(get_owned_user_string(obj)) == "second-and-longer");
    CHECK(lv_obj_get_event_count(obj) == events);

    REQUIRE(set_owned_user_string(obj, ""));
    REQUIRE(get_owned_user_string(obj) != nullptr); // owned and empty, not absent
    CHECK(std::string(get_owned_user_string(obj)).empty());
    lv_obj_delete(obj);
}

TEST_CASE_METHOD(LVGLTestFixture, "owned user string never touches a slot it does not own",
                 "[ui_utils][l069]") {
    CHECK(get_owned_user_string(nullptr) == nullptr);
    lv_obj_t* obj = lv_obj_create(lv_screen_active());
    CHECK(get_owned_user_string(obj) == nullptr); // slot empty

    int foreign = 42; // stands in for a widget's own data struct
    lv_obj_set_user_data(obj, &foreign);
    CHECK(get_owned_user_string(obj) == nullptr);
    CHECK_FALSE(set_owned_user_string(obj, "mine"));
    CHECK(lv_obj_get_user_data(obj) == &foreign);
    lv_obj_set_user_data(obj, nullptr); // don't let teardown free a stack int
    lv_obj_delete(obj);
}

TEST_CASE_METHOD(LVGLTestFixture, "owned user string is released when the object dies",
                 "[ui_utils][l069]") {
    lv_obj_t* obj = lv_obj_create(lv_screen_active());
    REQUIRE(set_owned_user_string(obj, "released-on-delete"));

    // The cleanup handler must null the slot as well as free it, so a second
    // DELETE pass (LVGL delivers DELETE to the subtree) cannot double-free.
    lv_obj_send_event(obj, LV_EVENT_DELETE, nullptr);
    REQUIRE(lv_obj_get_user_data(obj) == nullptr);
    REQUIRE(get_owned_user_string(obj) == nullptr);

    lv_obj_delete(obj); // real delete: handler runs again, must be a no-op
}

// Object names come from the slicer in any script, while the UI fonts carry
// only what the active language needs. A name the label's font cannot draw is
// shown as "Object <n>", numbered like the object's badge.

namespace {

// The compiled UI font. CJK glyphs reach it only through the fallback the
// zh/ja languages attach, which a test never loads.
const lv_font_t* const kFont = &noto_sans_14;

constexpr const char* kCjk = "\xE7\xAB\x8B\xE6\x96\xB9\xE4\xBD\x93"; // 立方体
constexpr const char* kMixed = "Cube_\xE7\xAB\x8B\xE6\x96\xB9";      // Cube_立方
constexpr const char* kCyrillic = "\xD0\x9A\xD1\x83\xD0\xB1_1";      // Куб_1

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "object_display_name keeps a drawable name, else numbers it",
                 "[object_display_name]") {
    struct Row {
        const char* name;
        int index;
        const char* shown;
    };
    const Row rows[] = {
        {"Cube_id_1", 0, "Cube_id_1"}, {kCyrillic, 4, kCyrillic}, {kCjk, 0, "Object 1"},
        {kMixed, 2, "Object 3"},       {"", 1, "Object 2"},       {kCjk, -1, "Object"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name, row.index);
        CHECK(object_display_name(row.name, row.index, kFont) == row.shown);
    }

    ScopedZeroLaneNumbering zero; // printed objects are counted, not numbered positions
    CHECK(object_display_name(kCjk, 0, kFont) == "Object 1");
}
