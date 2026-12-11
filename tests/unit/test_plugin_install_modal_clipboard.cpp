// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_plugin_install_modal_clipboard.cpp
 * @brief The remote Plugin Install dialog offers Copy Command only where a
 *        system clipboard exists; elsewhere the command text is the answer.
 */

#include "ui_plugin_install_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"
#include "text_clipboard.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLUITestFixture, "Plugin install without a system clipboard shows no Copy",
                 "[plugin][plugin_install]") {
    // The test binary never starts SDL video, as a framebuffer display never has it.
    REQUIRE_FALSE(helix::clipboard::os_clipboard_available());

    PluginInstallModal modal; // no installer: the remote prompt
    REQUIRE(modal.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* dialog = modal.dialog();
    REQUIRE(dialog != nullptr);

    lv_obj_t* text = lv_obj_find_by_name(dialog, "remote_description");
    lv_obj_t* copy = lv_obj_find_by_name(dialog, "btn_copy");
    lv_obj_t* done = lv_obj_find_by_name(dialog, "btn_done");
    REQUIRE(text != nullptr);
    REQUIRE(copy != nullptr);
    REQUIRE(done != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(text));
    CHECK_FALSE(lv_obj_is_hidden(done));
    CHECK(lv_obj_is_hidden(copy));
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "plugin_install_copy_result")) == 0);

    modal.hide();
    helix::ui::UpdateQueue::instance().drain();
}
