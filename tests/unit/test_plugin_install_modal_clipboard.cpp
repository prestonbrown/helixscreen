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
    // LVGL breaks a line at '-' too, which turned the shell's "--" into "- -"
    // at a line end. The command shows whole, and at every width the two
    // dashes stay on one line.
    helix::HelixPluginInstaller installer;
    installer.set_url_source([]() { return std::string("ws://192.0.2.10:7125"); });
    REQUIRE_FALSE(installer.is_local_moonraker());
    const std::string command = installer.get_remote_install_command();
    const size_t dashes = command.find(" -- ");
    REQUIRE(dashes != std::string::npos);

    PluginInstallModal modal;
    modal.set_installer(&installer);
    REQUIRE(modal.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* text = lv_obj_find_by_name(modal.dialog(), "command_text");
    REQUIRE(text != nullptr);
    CHECK(std::string(lv_label_get_text(text)) == command);

    // Byte index == letter index: the command is ASCII.
    std::string split_at;
    for (int32_t width = 120; width <= 700; width += 2) {
        lv_obj_set_width(text, width);
        lv_obj_update_layout(text);
        lv_point_t first{};
        lv_point_t second{};
        lv_label_get_letter_pos(text, static_cast<uint32_t>(dashes + 1), &first);
        lv_label_get_letter_pos(text, static_cast<uint32_t>(dashes + 2), &second);
        if (first.y != second.y) {
            split_at += std::to_string(width) + " ";
        }
    }
    CHECK(split_at.empty());

    modal.hide();
    helix::ui::UpdateQueue::instance().drain();
}
