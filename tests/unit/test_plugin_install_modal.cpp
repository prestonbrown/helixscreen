// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_plugin_install_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/plugin_script_sandbox.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "helix_plugin_installer.h"
#include "text_clipboard.h"

#include <functional>
#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::PluginInstallState;

// The install modal runs install.sh off the main thread
//
// install.sh runs in a temp dir (PluginScriptSandbox), never the repository's
// script, which edits moonraker.conf.

namespace {

/// A shown install dialog wired to a sandboxed installer whose work is held
/// until the test runs it.
struct InstallRig {
    helix::HelixPluginInstaller installer;
    helix::test::PluginScriptSandbox sandbox{installer};
    std::unique_ptr<PluginInstallModal> modal = std::make_unique<PluginInstallModal>();
    std::vector<std::function<void()>> submitted;
    int restarts = 0;
    int toasts = 0;

    explicit InstallRig(lv_obj_t* screen) {
        helix::ui::set_test_toast_hook(
            [this](ToastSeverity, const std::string&, uint32_t) { ++toasts; });
        sandbox.write_script("exit 0");
        modal->set_installer(&installer);
        modal->set_moonraker_restarter([this]() {
            ++restarts;
            return true;
        });
        modal->set_install_submitter(
            [this](std::function<void()> work) { submitted.push_back(std::move(work)); });
        REQUIRE(modal->show(screen));
        helix::ui::UpdateQueue::instance().drain();
    }
    ~InstallRig() {
        helix::ui::set_test_toast_hook(nullptr);
    }

    /// A widget of the open dialog, by its XML name.
    static lv_obj_t* widget(const char* name) {
        lv_obj_t* found = lv_obj_find_by_name(Modal::get_top(), name);
        REQUIRE(found != nullptr);
        return found;
    }
    static bool shown(const char* name) {
        return !lv_obj_is_hidden(widget(name));
    }
    /// What a tap on the button does, as LVGL delivers it.
    static void tap(const char* name) {
        lv_obj_send_event(widget(name), LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }
    /// The worker's part alone: its outcome waits for the main thread's next turn.
    void run_worker() {
        submitted.front()();
    }
};

} // namespace

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "PluginInstallModal runs install.sh off the Install button and finishes on a later turn",
    "[plugin_installer][plugin_install_modal]") {
    InstallRig rig(test_screen());
    REQUIRE(Modal::get_top() != nullptr);
    REQUIRE(InstallRig::shown("local_button_row"));

    InstallRig::tap("btn_install");

    // The tap only hands the script to a worker: nothing has run or finished.
    REQUIRE(rig.submitted.size() == 1);
    CHECK(rig.sandbox.script_args().empty());
    CHECK(rig.installer.get_state() == PluginInstallState::INSTALLING);
    CHECK(rig.restarts == 0);
    CHECK(InstallRig::shown("installing_container"));
    // The dialog's phase hides the row that holds the Install button.
    CHECK_FALSE(InstallRig::shown("local_button_row"));

    SECTION("a second tap while it runs starts nothing") {
        InstallRig::tap("btn_install");
        CHECK(rig.submitted.size() == 1);
    }

    SECTION("the outcome lands in the dialog on the main thread after the worker ends") {
        rig.run_worker();
        CHECK(rig.sandbox.script_args() == "--no-restart --auto ");
        CHECK(rig.restarts == 0);
        CHECK_FALSE(InstallRig::shown("result_container"));

        helix::ui::UpdateQueue::instance().drain();
        CHECK(rig.installer.get_state() == PluginInstallState::SUCCESS);
        CHECK(rig.restarts == 1);
        CHECK(InstallRig::shown("result_container"));
        CHECK(InstallRig::shown("btn_ok"));
        // The dialog says the result; no toast repeats it.
        CHECK(rig.toasts == 0);
    }

    SECTION("a dialog closed while install.sh runs gets the outcome as a toast") {
        Modal::hide(Modal::get_top());
        rig.run_worker();
        CHECK(rig.restarts == 0);

        helix::ui::UpdateQueue::instance().drain();
        CHECK(rig.installer.get_state() == PluginInstallState::SUCCESS);
        CHECK(rig.restarts == 1);
        CHECK(rig.toasts == 1);
    }

    SECTION("a modal destroyed mid-install drops the outcome") {
        auto work = rig.submitted.front();
        rig.modal.reset();
        work();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(rig.restarts == 0);
        CHECK(rig.toasts == 0);
        CHECK(rig.installer.get_state() == PluginInstallState::INSTALLING);
    }
}

// The remote Plugin Install dialog offers Copy Command only where a
//        system clipboard exists; elsewhere the command text is the answer.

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
