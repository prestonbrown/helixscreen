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
#include "helix_plugin_installer.h"
#include "text_clipboard.h"

#include <lvgl.h>
#include <string>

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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Plugin install never splits a word of the command across lines",
                 "[plugin][plugin_install]") {
    // LVGL breaks a label at '-' too, which turned the shell's "--" into "- -"
    // at a line end. The words sit in their own labels, so a line breaks only
    // between them, and in order they spell the command exactly.
    helix::HelixPluginInstaller installer;
    installer.set_url_source([]() { return std::string("ws://192.0.2.10:7125"); });
    REQUIRE_FALSE(installer.is_local_moonraker());
    const std::string command = installer.get_remote_install_command();
    REQUIRE(command.find(" -- ") != std::string::npos);

    PluginInstallModal modal;
    modal.set_installer(&installer);
    REQUIRE(modal.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* words = lv_obj_find_by_name(modal.dialog(), "command_words");
    REQUIRE(words != nullptr);
    lv_obj_update_layout(words);

    std::string spelled;
    int32_t line_h = -1;
    bool dashes_whole = false;
    for (uint32_t i = 0; i < lv_obj_get_child_count(words); ++i) {
        lv_obj_t* word = lv_obj_get_child(words, static_cast<int32_t>(i));
        const std::string text = lv_label_get_text(word);
        spelled += (i ? " " : "") + text;
        dashes_whole = dashes_whole || text == "--";
        line_h = std::max(line_h, lv_obj_get_height(word));
    }
    CHECK(spelled == command);
    CHECK(dashes_whole);
    for (uint32_t i = 0; i < lv_obj_get_child_count(words); ++i) {
        INFO("word " << i);
        CHECK(lv_obj_get_height(lv_obj_get_child(words, static_cast<int32_t>(i))) == line_h);
    }

    modal.hide();
    helix::ui::UpdateQueue::instance().drain();
}
