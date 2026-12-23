// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_fonts.h"

#include "../lvgl_test_fixture.h"
#include "keyboard_layout_provider.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

struct Layout {
    const char* name;
    keyboard_layout_mode_t mode;
    bool caps;
    const char* letters;
    const char* shift;
    std::vector<const char*> mode_keys;
};

const Layout kLayouts[] = {
    {"lowercase",
     KEYBOARD_LAYOUT_ALPHA_LC,
     false,
     "abcdefghijklmnopqrstuvwxyz",
     ICON_KEYBOARD_SHIFT,
     {"?123"}},
    {"one-shot shift",
     KEYBOARD_LAYOUT_ALPHA_UC,
     false,
     "ABCDEFGHIJKLMNOPQRSTUVWXYZ",
     ICON_KEYBOARD_SHIFT,
     {"?123"}},
    {"caps lock",
     KEYBOARD_LAYOUT_ALPHA_UC,
     true,
     "ABCDEFGHIJKLMNOPQRSTUVWXYZ",
     ICON_KEYBOARD_CAPS,
     {"?123"}},
    {"numbers",
     KEYBOARD_LAYOUT_NUMBERS_SYMBOLS,
     false,
     "0123456789-/:;()$&@*.,?!\"_",
     nullptr,
     {"#+=", "XYZ"}},
    {"symbols", KEYBOARD_LAYOUT_ALT_SYMBOLS, false, "[]{}#%^+=_\\|`~<>';", nullptr, {"123", "XYZ"}},
};

std::vector<std::string> keys_of(const Layout& layout) {
    const char* const* map = keyboard_layout_get_map(layout.mode, layout.caps);
    std::vector<std::string> keys;
    for (size_t i = 0; map[i][0] != '\0'; i++) {
        if (strcmp(map[i], "\n") != 0) {
            keys.emplace_back(map[i]);
        }
    }
    return keys;
}

} // namespace

TEST_CASE("Keyboard Layout: every character is typable and only control keys are non-printing",
          "[ui][layout]") {
    std::string typable;
    for (const Layout& layout : kLayouts) {
        INFO(layout.name);
        const std::vector<std::string> keys = keys_of(layout);
        const lv_buttonmatrix_ctrl_t* ctrl = keyboard_layout_get_ctrl_map(layout.mode);
        auto has = [&](const std::string& key) {
            return std::find(keys.begin(), keys.end(), key) != keys.end();
        };
        for (const char* c = layout.letters; *c != '\0'; ++c) {
            CAPTURE(*c);
            CHECK(has(std::string(1, *c)));
            typable += *c;
        }

        std::vector<std::string> control = {ICON_KEYBOARD_CLOSE, ICON_KEYBOARD_RETURN,
                                            ICON_BACKSPACE};
        control.insert(control.end(), layout.mode_keys.begin(), layout.mode_keys.end());
        if (layout.shift != nullptr) {
            control.emplace_back(layout.shift);
        }
        for (const std::string& key : control) {
            CAPTURE(key);
            CHECK(has(key));
        }
        CHECK(has(keyboard_layout_get_spacebar_text()));
        for (size_t i = 0; i < keys.size(); ++i) {
            CAPTURE(keys[i]);
            CHECK(((ctrl[i] & LV_BUTTONMATRIX_CTRL_CUSTOM_1) != 0) ==
                  (std::find(control.begin(), control.end(), keys[i]) != control.end()));
        }
    }
    // A WiFi password may hold any printable ASCII character.
    for (char c = '!'; c <= '~'; ++c) {
        CAPTURE(c);
        CHECK(typable.find(c) != std::string::npos);
    }
}

// Installing a layout (prestonbrown/helixscreen#1884)

TEST_CASE_METHOD(LVGLTestFixture,
                 "Keyboard Layout: the popover setting decides the preview bubbles",
                 "[ui][layout][keyboard_popover]") {
    lv_obj_t* kb = lv_keyboard_create(lv_screen_active());

    for (const bool popovers : {false, true}) {
        lv_keyboard_set_popovers(kb, popovers);
        for (const Layout& layout : kLayouts) {
            INFO(layout.name << " popovers " << popovers);
            keyboard_layout_apply(kb, layout.mode, layout.caps);
            const lv_buttonmatrix_ctrl_t* ctrl = keyboard_layout_get_ctrl_map(layout.mode);
            const size_t buttons = keys_of(layout).size();
            size_t popover_keys = 0;
            for (uint32_t i = 0; i < buttons; ++i) {
                CAPTURE(i);
                const bool wants = (ctrl[i] & LV_BUTTONMATRIX_CTRL_POPOVER) != 0;
                popover_keys += wants;
                CHECK(lv_buttonmatrix_has_button_ctrl(kb, i, LV_BUTTONMATRIX_CTRL_POPOVER) ==
                      (popovers && wants));
                if (wants && !popovers) {
                    // Still types on release, so a long press can offer alternates first.
                    CHECK(lv_buttonmatrix_has_button_ctrl(kb, i, LV_BUTTONMATRIX_CTRL_CLICK_TRIG));
                }
            }
            CHECK(popover_keys > 0);
        }
    }
    lv_obj_delete(kb);
}
