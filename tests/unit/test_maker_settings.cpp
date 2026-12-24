// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_maker_settings.cpp
 * @brief What each maker's firmware offers in Settings > System, and what a tap on it does.
 */

#include "ui_maker_settings_section.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "core/http_executor.h"
#include "maker_settings.h"
#include "test_helpers/toast_log.h"
#include "test_helpers/unique_temp_dir.h"
#include "u1_stock_screen.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix;
using board::Board;

namespace {

/// A printer's root and install tree under one scratch directory.
struct FakeHost {
    fs::path dir = helix::test::unique_temp_dir("maker_host");
    maker_settings::Host host;

    explicit FakeHost(Board board) {
        host.board = board;
        host.root = dir.string();
        host.install_root = (dir / "install").string();
    }
    ~FakeHost() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    void write(const std::string& path, const std::string& text) const {
        fs::create_directories((dir / path).parent_path());
        std::ofstream(dir / path, std::ios::binary) << text;
    }
    /// A K1 on Creality's firmware, whose script does @p script.
    void creality(const std::string& script = "exit 0") const {
        write("etc/init.d/S99start_app", "");
        write("usr/bin/master-server", "");
        write("install/scripts/k1-creality-services.sh", script);
    }
    void run_server(const std::string& name) const {
        write("proc/123/cmdline", "/usr/bin/" + name + std::string(1, '\0') + "-x");
    }
    std::string title() const {
        const auto section = maker_settings::section_for(host);
        return section ? section->title : "";
    }
};

} // namespace

TEST_CASE("maker settings: each firmware offers its own, and only on the machine itself",
          "[maker_settings]") {
    ::unsetenv(u1::kRestoreTriggerEnv);
    FakeHost k1(Board::K1);
    CHECK(k1.title().empty()); // Simple AF: no Creality start script or servers
    k1.creality();
    CHECK(k1.title() == "CREALITY");

    // A tablet or desktop showing that printer, and another maker's board.
    for (Board other : {Board::Generic, Board::Ad5x, Board::SnapmakerU1}) {
        k1.host.board = other;
        CHECK(k1.title().empty());
    }

    // Stock U1 firmware is what names the trigger file.
    FakeHost u1(Board::SnapmakerU1);
    ::setenv(u1::kRestoreTriggerEnv, (u1.dir / "trigger").c_str(), 1);
    const auto section = maker_settings::section_for(u1.host);
    ::unsetenv(u1::kRestoreTriggerEnv);
    REQUIRE(section);
    CHECK(section->title == "SNAPMAKER");
    REQUIRE(section->settings.size() == 1);
    CHECK(section->settings[0].action.type == printer::ActionType::BUTTON);
    CHECK(section->settings[0].confirm.has_value());
}

TEST_CASE("maker settings: the K1 switch believes the machine, not the request",
          "[maker_settings]") {
    const auto quiet = [](const std::string&) {};
    FakeHost k1(Board::K1);
    k1.creality("[ \"$1\" = on ] || [ \"$1\" = off ]");
    auto section = maker_settings::section_for(k1.host);
    REQUIRE(section);
    const auto& services = section->settings.at(0);

    CHECK_FALSE(services.read());
    CHECK_FALSE(services.apply(true, quiet).empty()); // the script is content, nothing runs
    CHECK(services.apply(false, quiet).empty());

    k1.run_server("web-server");
    CHECK(services.read());
    CHECK(services.apply(true, quiet).empty());
    CHECK_FALSE(services.apply(false, quiet).empty());

    k1.creality("exit 1");
    const std::string failed = services.apply(true, quiet);
    CHECK_FALSE(failed.empty());
    // The servers run, but the script could not save the choice: said, and said differently.
    k1.creality("exit 3");
    const std::string unsaved = services.apply(true, quiet);
    CHECK_FALSE(unsaved.empty());
    CHECK(unsaved != failed);

    CHECK_FALSE(services.refusal(true, true).empty());
    CHECK_FALSE(services.refusal(false, false).empty());
    CHECK(services.refusal(true, false).empty());
}

TEST_CASE_METHOD(LVGLUITestFixture, "maker settings: a switch ends where the machine is",
                 "[maker_settings][settings]") {
    http::HttpExecutor::fast().start();
    bool machine_on = false;
    bool changes = true;
    std::string refusal;
    maker_settings::Setting setting;
    setting.action = printer::DeviceAction::toggle("row_test_maker", "Test", "test");
    setting.refusal = [&](bool, bool) { return refusal; };
    setting.read = [&] { return machine_on; };
    setting.apply = [&](bool on, const auto&) {
        machine_on = changes ? on : machine_on;
        return std::string(changes ? "" : "it did not start");
    };
    settings::MakerSettingsSection section;
    std::string language = "en: ";
    section.init([&] {
        auto now = setting;
        now.refusal = [&, prefix = language](bool, bool) {
            return refusal.empty() ? refusal : prefix + refusal;
        };
        return maker_settings::Section{"TEST", {now}};
    });
    settings::MakerSettingsSection::register_callbacks();
    section.build(test_screen());
    lv_obj_t* row = lv_obj_find_by_name(test_screen(), "row_test_maker");
    REQUIRE(row != nullptr);
    lv_obj_t* toggle = lv_obj_find_by_name(row, "toggle");
    REQUIRE(toggle != nullptr);

    helix::test::ToastLog toasts;
    const auto tap = [&](bool on) {
        lv_obj_set_state(toggle, LV_STATE_CHECKED, on);
        lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
        REQUIRE(wait_until([&] { return !lv_obj_has_state(toggle, LV_STATE_DISABLED); }));
        return lv_obj_has_state(toggle, LV_STATE_CHECKED);
    };
    CHECK_FALSE(lv_obj_has_state(toggle, LV_STATE_CHECKED));
    CHECK_FALSE(lv_obj_has_state(row, LV_STATE_DISABLED)); // greyed only while a change runs
    CHECK(tap(true));

    changes = false;
    CHECK(tap(false)); // failed to stop: still on
    CHECK(toasts.shown.back().severity == ToastSeverity::ERROR);
    CHECK(toasts.shown.back().message == "it did not start");

    changes = true;
    refusal = "not while printing";
    language = "de: "; // changed since the page was built
    CHECK(tap(false));
    CHECK(toasts.shown.back().message == "de: " + refusal);
    CHECK(machine_on);
    lv_obj_clean(test_screen());
}
