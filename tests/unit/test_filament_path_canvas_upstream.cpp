// SPDX-License-Identifier: GPL-3.0-or-later

// ui_filament_path_canvas_set/get_slot_upstream: the caption store behind the upstream caption
// a fed lane's column draws.

#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "ams_types.h"

#include <string>

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: upstream caption set, read and cleared",
                 "[filament_path][upstream]") {
    lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
    REQUIRE(path != nullptr);
    const auto read = [&](int slot) {
        char buf[64];
        ui_filament_path_canvas_get_slot_upstream(path, slot, buf, sizeof(buf));
        return std::string(buf);
    };

    ui_filament_path_canvas_set_slot_upstream(path, 0, "ACE 2 \xc2\xb7 3");
    CHECK(read(0) == "ACE 2 \xc2\xb7 3");
    CHECK(read(1).empty());
    ui_filament_path_canvas_set_slot_upstream(path, 0, nullptr);
    CHECK(read(0).empty());

    // 24 bytes of store: 23 characters and the terminator.
    ui_filament_path_canvas_set_slot_upstream(path, 2, "0123456789012345678901234567890123456789");
    CHECK(read(2) == "01234567890123456789012");

    for (const int slot : {helix::kAmsMaxSlots, -1}) {
        CAPTURE(slot);
        ui_filament_path_canvas_set_slot_upstream(path, slot, "X");
        CHECK(read(slot).empty());
    }
}
