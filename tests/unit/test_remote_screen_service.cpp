// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_remote_screen_service.cpp
 * @brief The screen server's settings and the service that starts and stops it.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/display_manager_test_access.h"
#include "../test_helpers/raw_http_client.h"
#include "../test_helpers/unique_temp_dir.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "display_manager.h"
#include "display_wake_request.h"
#include "lock_manager.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_cache_registry.h"
#include "printer_state.h"
#include "remote_pointer.h"
#include "remote_screen_control.h"
#include "remote_screen_http_server.h"
#include "remote_screen_server_sink.h"
#include "remote_screen_service.h"
#include "remote_screen_settings_manager.h"
#include "remote_screen_webcam.h"
#include "screen_secrets.h"
#include "system/debug_bundle_collector.h"
#include "webcam_selection.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

constexpr const char* kPrinter = "default";
constexpr const char* kOtherPrinter = "other";

/// One printer, active, with no screen-sharing keys anywhere.
void erase_sharing_config() {
    setup_printer_data(*Config::get_instance(), json::object());
}

/// Fresh settings with the server on an ephemeral port, restored on exit.
struct RemoteScreenFixture : LVGLTestFixture {
    RemoteScreenFixture() {
        ::unsetenv("HELIX_REMOTE_SCREEN");
        ::unsetenv("HELIX_REMOTE_SCREEN_FB0");
        erase_sharing_config();
        Config::get_instance()->set<int>("/remote_screen/port", 0);
        auto& m = RemoteScreenSettingsManager::instance();
        m.set_available(false);
        m.set_lan_mode(false);
        m.set_control_active(false);
        m.deinit_subjects();
        m.init_subjects();
    }
    ~RemoteScreenFixture() override {
        RemoteScreenService::instance().shutdown();
        ::unsetenv("HELIX_REMOTE_SCREEN");
        ::unsetenv("HELIX_REMOTE_SCREEN_FB0");
        erase_sharing_config();
        RemoteScreenSettingsManager::instance().on_printer_changed();
    }

    /// Make @p id the active printer the way a printer switch does.
    void switch_to(const std::string& id) {
        auto& data = ConfigTestAccess::data(*Config::get_instance());
        if (!data["printers"].contains(id)) {
            data["printers"][id] = json::object();
        }
        REQUIRE(Config::get_instance()->set_active_printer(id));
        REQUIRE(PrinterCacheRegistry::instance().invalidate_one("RemoteScreenSettingsManager"));
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "settings: defaults are off, port 7130",
                 "[remote_screen][settings]") {
    erase_sharing_config();
    auto& m = RemoteScreenSettingsManager::instance();
    m.deinit_subjects();
    m.init_subjects();
    CHECK_FALSE(m.get_enabled());
    CHECK_FALSE(m.get_control());
    CHECK_FALSE(m.get_pairing_required());
    CHECK(m.get_port() == 7130);
}

TEST_CASE_METHOD(RemoteScreenFixture,
                 "settings: pairing belongs to the printer it was turned on for",
                 "[remote_screen][settings][pairing_off]") {
    auto& m = RemoteScreenSettingsManager::instance();
    m.set_pairing_required(true);
    Config* config = Config::get_instance();
    CHECK(config->get<bool>(config->df() + "remote_screen/pairing_required", false));
    switch_to(kOtherPrinter);
    CHECK_FALSE(m.get_pairing_required());
    switch_to(kPrinter);
    CHECK(m.get_pairing_required());
}

TEST_CASE_METHOD(RemoteScreenFixture,
                 "service: turning pairing on and off reaches the running server, tokens kept",
                 "[remote_screen][settings][pairing_off]") {
    auto& svc = RemoteScreenService::instance();
    auto& m = RemoteScreenSettingsManager::instance();
    const std::string kept = "0123456789abcdef0123456789abcdef";
    Config::get_instance()->set<nlohmann::json>("/remote_screen/paired_tokens",
                                                nlohmann::json::array({kept}));
    svc.init(nullptr);
    m.set_enabled(true);
    m.set_control(true);
    REQUIRE(svc.running());
    helix::ui::UpdateQueue::instance().drain();
    auto paired = [&](const std::string& token) {
        std::vector<std::pair<std::string, std::string>> h;
        if (!token.empty()) {
            h.push_back({"X-Helix-Pair", token});
        }
        auto r = helix::test::raw_http(svc.port(), "GET", "/info", h);
        return nlohmann::json::parse(r.body, nullptr, false).value("paired", false);
    };
    REQUIRE(paired(""));
    REQUIRE(paired(kept));

    m.set_pairing_required(true);
    CHECK_FALSE(paired(""));
    m.set_pairing_required(false);
    CHECK(paired(""));
    m.set_pairing_required(true);
    // The browser paired before still is.
    CHECK(paired(kept));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(m.get_paired_tokens() == std::vector<std::string>{kept});
}

TEST_CASE_METHOD(RemoteScreenFixture, "service: no request to the screen server turns pairing off",
                 "[remote_screen][settings][pairing_off]") {
    auto& svc = RemoteScreenService::instance();
    auto& m = RemoteScreenSettingsManager::instance();
    svc.init(nullptr);
    m.set_enabled(true);
    m.set_control(true);
    m.set_pairing_required(true);
    REQUIRE(svc.running());
    const std::vector<std::pair<std::string, std::string>> h = {
        {"Content-Type", "application/json"}, {"X-Helix-Touch", "1"}};
    const std::string body =
        R"({"pairing_required":false,"remote_screen/pairing_required":false,"code":"000000"})";
    for (const char* path : {"/", "/info", "/pair", "/touch", "/settings", "/pairing_required",
                             "/remote_screen/pairing_required", "/setup/api/settings"}) {
        CAPTURE(path);
        for (const char* method : {"GET", "POST", "PUT"}) {
            helix::test::raw_http(svc.port(), method, path, h, body);
        }
    }
    helix::ui::UpdateQueue::instance().drain();
    CHECK(m.get_pairing_required());
}

TEST_CASE_METHOD(RemoteScreenFixture, "settings: control cannot be on while view is off",
                 "[remote_screen][settings]") {
    auto& m = RemoteScreenSettingsManager::instance();
    m.set_control(true);
    CHECK_FALSE(m.get_control());

    m.set_enabled(true);
    m.set_control(true);
    CHECK(m.get_control());

    m.set_enabled(false);
    CHECK_FALSE(m.get_control());
    CHECK(lv_subject_get_int(m.subject_control()) == 0);
}

TEST_CASE_METHOD(RemoteScreenFixture, "settings: a new pairing code reaches its subject",
                 "[remote_screen][settings]") {
    auto& m = RemoteScreenSettingsManager::instance();
    lv_subject_t* code = lv_xml_get_subject(nullptr, "remote_screen_pair_code");
    REQUIRE(code != nullptr);
    const std::string before = m.get_pair_code();
    m.set_pair_code("482913");
    CHECK(std::string(lv_subject_get_string(code)) == "482913");
    m.set_pair_code(before);
    CHECK(std::string(lv_subject_get_string(code)) == before);
}

TEST_CASE_METHOD(RemoteScreenFixture,
                 "settings: a hand-edited config with control but no view loads off",
                 "[remote_screen][settings]") {
    Config* config = Config::get_instance();
    config->set<bool>(config->df() + "remote_screen/enabled", false);
    config->set<bool>(config->df() + "remote_screen/control", true);
    auto& m = RemoteScreenSettingsManager::instance();
    m.deinit_subjects();
    m.init_subjects();
    CHECK_FALSE(m.get_control());
}

TEST_CASE_METHOD(RemoteScreenFixture, "settings: the webcam entry defaults on and stands alone",
                 "[remote_screen][settings]") {
    auto& m = RemoteScreenSettingsManager::instance();
    CHECK(m.get_webcam());
    m.set_webcam(false);
    CHECK_FALSE(m.get_webcam());
    CHECK_FALSE(m.get_enabled());
    m.set_enabled(true);
    CHECK_FALSE(m.get_webcam());
}

// Sharing one printer's screen must never list it among another printer's webcams.
TEST_CASE_METHOD(RemoteScreenFixture,
                 "settings: sharing belongs to the printer it was turned on for",
                 "[remote_screen][settings]") {
    auto& svc = RemoteScreenService::instance();
    auto& m = RemoteScreenSettingsManager::instance();
    svc.init(nullptr);
    m.set_enabled(true);
    m.set_control(true);
    m.set_webcam(false);
    REQUIRE(svc.running());

    switch_to(kOtherPrinter);
    CHECK_FALSE(m.get_enabled());
    CHECK_FALSE(m.get_control());
    CHECK(m.get_webcam());
    CHECK(lv_subject_get_int(m.subject_enabled()) == 0);
    // Before the next printer connects, so the screen is never served under its name.
    CHECK_FALSE(svc.running());

    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(client, state);
    sync_remote_screen_webcam(api, MoonrakerLocality::Remote);
    bool listed = false;
    api.timelapse().get_webcam_list(
        [&](const std::vector<WebcamInfo>& cams) {
            for (const auto& c : cams) {
                listed = listed || webcam::is_own_screen_webcam(c);
            }
        },
        [](const MoonrakerError&) {});
    CHECK_FALSE(listed);

    switch_to(kPrinter);
    CHECK(m.get_enabled());
    CHECK(m.get_control());
    CHECK_FALSE(m.get_webcam());
    CHECK(svc.running());
}

// The service decides these once per process and binds the control indicator to
// them once, so a printer switch must leave the subjects and their observers alone.
TEST_CASE_METHOD(
    RemoteScreenFixture,
    "settings: the screen sharing subjects and their observers outlive a printer switch",
    "[remote_screen][settings]") {
    auto& m = RemoteScreenSettingsManager::instance();
    m.set_available(true);
    m.set_lan_mode(true);
    lv_subject_t* active = lv_xml_get_subject(nullptr, "remote_screen_control_active");
    REQUIRE(active != nullptr);
    int seen = -1;
    lv_observer_t* observer = lv_subject_add_observer(
        active,
        [](lv_observer_t* o, lv_subject_t* subj) {
            *static_cast<int*>(lv_observer_get_user_data(o)) = lv_subject_get_int(subj);
        },
        &seen);

    REQUIRE(StaticSubjectRegistry::instance().deinit_one(
        "RemoteScreenSettingsManager", StaticSubjectRegistry::Scope::PrinterSwitch));
    m.init_subjects(); // the rebuild path runs it again

    const auto value = [](const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    };
    CHECK(value("remote_screen_available") == 1);
    CHECK(value("remote_screen_lan_mode") == 1);
    m.set_control_active(true);
    CHECK(seen == 1);
    lv_observer_delete(observer);
}

// A switch rebuilds the print subjects; the next connect's apply_settings() must
// observe the new ones, or the frame rate cap never sees another print.
TEST_CASE_METHOD(RemoteScreenFixture, "service: print tracking survives a printer switch",
                 "[remote_screen][settings]") {
    auto& svc = RemoteScreenService::instance();
    auto& ps = get_printer_state();
    ps.init_subjects(false);
    svc.watch_print_state();

    ps.deinit_subjects();
    ps.init_subjects(false);
    svc.apply_settings();

    lv_subject_set_int(ps.print_state().get_print_active_subject(), 1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(svc.printing());
    lv_subject_set_int(ps.print_state().get_print_active_subject(), 0);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(svc.printing());
}

TEST_CASE("route: missing, blank and present route files", "[remote_screen][settings]") {
    helix::test::ScopedTempDir dir("helix_remote_screen_route_test");
    const std::string path = dir.file("route");
    CHECK(remote_screen_route(path).empty());
    { std::ofstream(path) << "  \n"; }
    CHECK(remote_screen_route(path).empty());
    { std::ofstream(path) << "/helixscreen/screen/\n"; }
    CHECK(remote_screen_route(path) == "/helixscreen/screen/");
}

TEST_CASE("firmware_provides: both env spellings", "[remote_screen][settings]") {
    ::unsetenv("HELIX_REMOTE_SCREEN");
    ::unsetenv("HELIX_REMOTE_SCREEN_FB0");
    CHECK_FALSE(remote_screen_firmware_provides());
    ::setenv("HELIX_REMOTE_SCREEN", "firmware", 1);
    CHECK(remote_screen_firmware_provides());
    ::setenv("HELIX_REMOTE_SCREEN", "builtin", 1);
    CHECK_FALSE(remote_screen_firmware_provides());
    ::unsetenv("HELIX_REMOTE_SCREEN");
    ::setenv("HELIX_REMOTE_SCREEN_FB0", "/dev/fb0", 1);
    CHECK(remote_screen_firmware_provides());
    ::unsetenv("HELIX_REMOTE_SCREEN_FB0");
}

TEST_CASE_METHOD(RemoteScreenFixture, "service: enabling view starts the server live",
                 "[remote_screen][settings]") {
    auto& svc = RemoteScreenService::instance();
    svc.init(nullptr);
    CHECK_FALSE(svc.running());

    // The settings change alone starts it: the toggle's callback knows no server.
    RemoteScreenSettingsManager::instance().set_enabled(true);
    REQUIRE(svc.running());
    REQUIRE(svc.port() > 0);
    auto r = helix::test::raw_http(svc.port(), "GET", "/info");
    CHECK(r.status == 200);
}

TEST_CASE_METHOD(RemoteScreenFixture,
                 "service: disabling view frees the store and stops the server",
                 "[remote_screen][settings]") {
    auto& svc = RemoteScreenService::instance();
    RemoteScreenSettingsManager::instance().set_enabled(true);
    svc.init(nullptr);
    REQUIRE(svc.running());

    // A viewer has been served a frame.
    std::vector<uint8_t> px(16 * 16 * 4, 0x33);
    RemoteScreenFrame f;
    f.px_map = px.data();
    f.px_map_len = px.size();
    f.x2 = 15;
    f.y2 = 15;
    f.disp_w = 16;
    f.disp_h = 16;
    f.src_stride = 64;
    f.src_format = RemoteScreenPixelFormat::BGRA8888;
    svc.store()->note_request();
    svc.store()->on_frame(f);
    REQUIRE(svc.store()->snapshot(false, {5, 2}).has_value());

    RemoteScreenSettingsManager::instance().set_enabled(false);
    CHECK_FALSE(svc.running());
    CHECK(svc.port() == 0);
    CHECK_FALSE(svc.store()->snapshot(false, {5, 2}).has_value());
    CHECK_FALSE(svc.store()->wants_frames());
}

TEST_CASE_METHOD(RemoteScreenFixture, "service: only the viewer page's poll makes a viewer active",
                 "[remote_screen][settings][remote_viewer]") {
    auto& svc = RemoteScreenService::instance();
    RemoteScreenSettingsManager::instance().set_enabled(true);
    svc.init(nullptr);
    REQUIRE(svc.running());
    CHECK_FALSE(svc.viewer_active());

    // The page's info poll keeps running in a hidden tab.
    REQUIRE(helix::test::raw_http(svc.port(), "GET", "/info").status == 200);
    CHECK_FALSE(svc.viewer_active());

    // A webcam integration polling the snapshot. Nothing captured yet answers 503.
    int status = helix::test::raw_http(svc.port(), "GET", "/snapshot.jpg").status;
    REQUIRE((status == 200 || status == 503));
    REQUIRE(svc.store()->wants_frames());
    CHECK_FALSE(svc.viewer_active());

    status = helix::test::raw_http(svc.port(), "GET",
                                   std::string("/snapshot.jpg?") + kViewerPageParam + "=1")
                 .status;
    REQUIRE((status == 200 || status == 503));
    CHECK(svc.viewer_active());

    // A stopped server has no viewer, however recent the last poll.
    RemoteScreenSettingsManager::instance().set_enabled(false);
    CHECK_FALSE(svc.viewer_active());
}

TEST_CASE_METHOD(RemoteScreenFixture,
                 "service: the housekeeping tick tells the UI someone is watching",
                 "[remote_screen][settings][remote_viewer]") {
    auto& svc = RemoteScreenService::instance();
    auto& m = RemoteScreenSettingsManager::instance();
    m.set_enabled(true);
    svc.init(nullptr);
    REQUIRE(svc.running());
    const auto now = std::chrono::steady_clock::now();

    svc.housekeeping_tick(now);
    CHECK_FALSE(m.viewer_watching());

    svc.store()->note_page_view();
    REQUIRE(svc.viewer_active());
    CHECK_FALSE(m.viewer_watching()); // published by the tick, not by the poll
    svc.housekeeping_tick(now);
    CHECK(m.viewer_watching());

    // Stopping the server ends the watch at once, with no tick to wait for, and the
    // readings are sent round again so held readouts catch up.
    int notifies = 0;
    lv_subject_t* bed = get_printer_state().temperature_state().get_bed_temp_subject();
    lv_observer_t* counter = lv_subject_add_observer(
        bed,
        [](lv_observer_t* o, lv_subject_t*) { ++*static_cast<int*>(lv_observer_get_user_data(o)); },
        &notifies);
    notifies = 0; // adding an observer notifies it once
    m.set_enabled(false);
    CHECK_FALSE(m.viewer_watching());
    CHECK(notifies == 1);
    lv_observer_delete(counter);
}

TEST_CASE_METHOD(RemoteScreenFixture, "service: firmware-provided screen never starts",
                 "[remote_screen][settings]") {
    ::setenv("HELIX_REMOTE_SCREEN", "firmware", 1);
    RemoteScreenSettingsManager::instance().set_enabled(true);
    auto& svc = RemoteScreenService::instance();
    CHECK_FALSE(svc.available());
    svc.init(nullptr);
    svc.apply_settings();
    CHECK_FALSE(svc.running());
}

// ---------------------------------------------------------------------------
// Remote touches reach LVGL's input pipeline
// ---------------------------------------------------------------------------

namespace {

/// Pairs a browser with the running service the way the page does, with the code on the
/// display; the new token.
std::string pair_browser() {
    auto& svc = RemoteScreenService::instance();
    const std::string code = RemoteScreenSettingsManager::instance().get_pair_code();
    REQUIRE(code.size() == 6);
    // A code pairs only while it is on the display: stand in for the Screen
    // Sharing page's code row, and let the housekeeping tick see it.
    lv_obj_t* code_row = lv_obj_create(lv_screen_active());
    lv_obj_set_size(code_row, 40, 20);
    lv_obj_update_layout(code_row);
    helix::ui::mark_screen_secret(code_row);
    svc.housekeeping_tick(std::chrono::steady_clock::now());
    auto r = helix::test::raw_http(svc.port(), "POST", "/pair",
                                   {{"Content-Type", "application/json"}, {"X-Helix-Touch", "1"}},
                                   "{\"code\":\"" + code + "\"}");
    lv_obj_delete(code_row);
    svc.housekeeping_tick(std::chrono::steady_clock::now());
    REQUIRE(r.status == 200);
    const std::string token = nlohmann::json::parse(r.body, nullptr, false).value("token", "");
    REQUIRE(token.size() == 32);
    return token;
}

/// The service with sharing and control on, facing the LAN, a browser paired, and
/// the store holding a frame the size of the test display.
struct TouchFixture : RemoteScreenFixture {
    std::string token;
    std::vector<uint8_t> px;

    TouchFixture() {
        auto& svc = RemoteScreenService::instance();
        svc.init(nullptr);
        auto& m = RemoteScreenSettingsManager::instance();
        m.set_enabled(true);
        m.set_control(true);
        REQUIRE(svc.running());
        helix::ui::UpdateQueue::instance().drain(); // the generated code reaches config

        px.assign(static_cast<size_t>(kTestDisplayWidth) * kTestDisplayHeight * 4, 0);
        RemoteScreenFrame f;
        f.px_map = px.data();
        f.px_map_len = px.size();
        f.x2 = kTestDisplayWidth - 1;
        f.y2 = kTestDisplayHeight - 1;
        f.disp_w = kTestDisplayWidth;
        f.disp_h = kTestDisplayHeight;
        f.src_stride = kTestDisplayWidth * 4;
        f.src_format = RemoteScreenPixelFormat::BGRA8888;
        svc.store()->note_request();
        svc.store()->on_frame(f);

        token = pair_browser();
    }

    static std::vector<std::pair<std::string, std::string>> json_headers() {
        return {{"Content-Type", "application/json"}, {"X-Helix-Touch", "1"}};
    }

    /// POST one touch from a client thread while this thread plays LVGL's main loop:
    /// the queued update runs, then the indevs are read until the request returns.
    /// Unpaired sends no token; @p host replaces raw_http's own `127.0.0.1:<port>`.
    int touch(const char* type, int x, int y, bool paired = true, const std::string& host = "",
              std::string* reply_body = nullptr) {
        auto headers = json_headers();
        if (paired) {
            headers.push_back({"X-Helix-Pair", token});
        }
        if (!host.empty()) {
            headers.push_back({"Host", host});
            headers.push_back({"Origin", "http://" + host});
        }
        const std::string body = std::string("{\"type\":\"") + type +
                                 "\",\"x\":" + std::to_string(x) + ",\"y\":" + std::to_string(y) +
                                 "}";
        std::atomic<int> status{0};
        std::string reply;
        const int port = RemoteScreenService::instance().port();
        std::thread client([&] {
            auto r = helix::test::raw_http(port, "POST", "/touch", headers, body);
            reply = r.body;
            status = r.status;
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (status.load() == 0 && std::chrono::steady_clock::now() < deadline) {
            helix::ui::UpdateQueue::instance().drain();
            // An idle tick can run after the HTTP update but before the next
            // indev sample. A transport must not wake the display ahead of its gate.
            if (auto* dm = DisplayManager::instance()) {
                dm->check_display_sleep();
            }
            for (lv_indev_t* i = lv_indev_get_next(nullptr); i; i = lv_indev_get_next(i)) {
                lv_indev_read(i);
            }
            if (auto* dm = DisplayManager::instance()) {
                dm->check_display_sleep();
            }
            lv_tick_inc(5);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        client.join();
        if (reply_body) {
            *reply_body = reply;
        }
        return status.load();
    }
};

std::atomic<int> g_clicks{0};

struct WakeTouchFixture : TouchFixture {
    DisplayManager* previous = DisplayManager::instance();
    DisplayManager display;

    WakeTouchFixture() {
        DisplayManagerTestAccess::set_active_instance(&display);
        display.set_dim_timeout(600);
    }
    ~WakeTouchFixture() override {
        DisplayManagerTestAccess::set_display_sleeping(display, false);
        DisplayManagerTestAccess::set_display_dimmed(display, false);
        DisplayManagerTestAccess::set_active_instance(previous);
    }

    void go_idle(bool dimmed) {
        lv_display_trigger_activity(nullptr);
        lv_tick_inc(5000);
        DisplayManagerTestAccess::set_display_sleeping(display, !dimmed);
        DisplayManagerTestAccess::set_display_dimmed(display, dimmed);
        display.check_display_sleep();
        REQUIRE((display.is_display_sleeping() || display.is_display_dimmed()));
    }

    void settle_release() {
        // Let the same debounce window as the physical touchscreen elapse.
        lv_tick_inc(WakeTouchLatch::kRearmMs + 1);
        for (lv_indev_t* i = lv_indev_get_next(nullptr); i; i = lv_indev_get_next(i)) {
            lv_indev_read(i);
        }
    }
};

} // namespace

TEST_CASE_METHOD(WakeTouchFixture, "a wake request reaches the active display",
                 "[remote_screen][wake]") {
    go_idle(/*dimmed=*/false);
    helix::request_display_wake();
    CHECK_FALSE(display.is_display_sleeping());
}

TEST_CASE_METHOD(WakeTouchFixture, "remote wake gesture never reaches the button underneath",
                 "[remote_screen][control][wake]") {
    const bool dimmed = GENERATE(false, true);
    const bool held = GENERATE(false, true);
    CAPTURE(dimmed, held);
    lv_obj_t* btn = lv_button_create(lv_screen_active());
    lv_obj_set_pos(btn, 100, 100);
    lv_obj_set_size(btn, 80, 60);
    lv_obj_update_layout(btn);
    int pressed = 0, clicked = 0, long_pressed = 0;
    lv_obj_add_event_cb(
        btn, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_PRESSED, &pressed);
    lv_obj_add_event_cb(
        btn, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_CLICKED, &clicked);
    lv_obj_add_event_cb(
        btn, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_LONG_PRESSED, &long_pressed);
    go_idle(dimmed);

    REQUIRE(touch("down", 140, 130) == 204);
    CHECK_FALSE(display.is_display_sleeping());
    CHECK_FALSE(display.is_display_dimmed());
    CHECK(pressed == 0);
    if (held) {
        // Holding past the debounce window cannot turn the same wake into a press.
        lv_tick_inc(1000);
        REQUIRE(touch("move", 145, 135) == 204);
    }
    REQUIRE(touch("up", 145, 135) == 204);
    CHECK(pressed == 0);
    CHECK(clicked == 0);
    CHECK(long_pressed == 0);

    settle_release();
    REQUIRE(touch("down", 140, 130) == 204);
    REQUIRE(touch("up", 140, 130) == 204);
    CHECK(pressed == 1);
    CHECK(clicked == 1);
    lv_obj_delete(btn);
}

TEST_CASE_METHOD(
    TouchFixture,
    "service: by default an unpaired browser controls the screen from the device's address only",
    "[remote_screen][control][pairing_off]") {
    // Nothing stored: the fixture turned on sharing and control only.
    REQUIRE_FALSE(RemoteScreenSettingsManager::instance().get_pairing_required());
    CHECK(touch("down", 10, 10, false) == 204);
    CHECK(touch("up", 10, 10, false) == 204);

    std::string body;
    CHECK(touch("down", 10, 10, false, "evil.example:7130", &body) == 403);
    CHECK(nlohmann::json::parse(body, nullptr, false).value("reason", "") == "host_not_allowed");
    CHECK_FALSE(helix::remote::RemotePointer::instance().pressed());

    // Web Setup asks for the token itself, from the device's own address too.
    const int port = RemoteScreenService::instance().port();
    CHECK(helix::test::raw_http(port, "GET", "/setup/api/settings").status == 401);
    CHECK(helix::test::raw_http(port, "POST", "/setup/api/layout", json_headers(), "{}").status ==
          401);

    SECTION("with pairing on, an unpaired browser is refused and a paired one is not") {
        RemoteScreenSettingsManager::instance().set_pairing_required(true);
        CHECK(touch("down", 10, 10, false) == 401);
        CHECK(touch("down", 10, 10) == 204);
        CHECK(touch("up", 10, 10) == 204);
    }
}

TEST_CASE_METHOD(TouchFixture, "touch through LVGL: down/up at a button center fires CLICKED",
                 "[remote_screen][control]") {
    lv_obj_t* btn = lv_button_create(lv_screen_active());
    lv_obj_set_pos(btn, 100, 100);
    lv_obj_set_size(btn, 80, 60);
    lv_obj_update_layout(btn);
    g_clicks = 0;
    lv_obj_add_event_cb(btn, [](lv_event_t*) { g_clicks.fetch_add(1); }, LV_EVENT_CLICKED, nullptr);

    CHECK(touch("down", 140, 130) == 204);
    CHECK(touch("up", 140, 130) == 204);
    CHECK(g_clicks.load() == 1);
    lv_obj_delete(btn);
}

TEST_CASE_METHOD(TouchFixture,
                 "touch through LVGL: a drag across a list scrolls it and clicks nothing",
                 "[remote_screen][control][slow]") {
    lv_obj_t* list = lv_obj_create(lv_screen_active());
    lv_obj_set_pos(list, 0, 0);
    lv_obj_set_size(list, 300, 300);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    g_clicks = 0;
    for (int i = 0; i < 20; ++i) {
        lv_obj_t* item = lv_button_create(list);
        lv_obj_set_size(item, 260, 60);
        lv_obj_add_event_cb(
            item, [](lv_event_t*) { g_clicks.fetch_add(1); }, LV_EVENT_CLICKED, nullptr);
    }
    lv_obj_update_layout(list);
    REQUIRE(lv_obj_get_scroll_y(list) == 0);

    CHECK(touch("down", 150, 250) == 204);
    for (int y = 240; y >= 60; y -= 20) {
        CHECK(touch("move", 150, y) == 204);
    }
    CHECK(touch("up", 150, 60) == 204);

    CHECK(lv_obj_get_scroll_y(list) > 0);
    CHECK(g_clicks.load() == 0);
    lv_obj_delete(list);
}

TEST_CASE_METHOD(TouchFixture,
                 "service: once the code row is gone and housekeeping ran, the right code pairs "
                 "nothing",
                 "[remote_screen][http][control]") {
    // The fixture paired with the row up, then deleted it and ticked housekeeping.
    const std::string code = RemoteScreenSettingsManager::instance().get_pair_code();
    auto r = helix::test::raw_http(RemoteScreenService::instance().port(), "POST", "/pair",
                                   json_headers(), "{\"code\":\"" + code + "\"}");
    CHECK(r.status == 403);
    CHECK(r.body.find("code_not_shown") != std::string::npos);
}

TEST_CASE_METHOD(TouchFixture, "the remote-control indicator follows accepted touches",
                 "[remote_screen][control]") {
    auto& svc = RemoteScreenService::instance();
    lv_subject_t* active = lv_xml_get_subject(nullptr, "remote_screen_control_active");
    REQUIRE(active != nullptr);
    const auto now = std::chrono::steady_clock::now();
    svc.housekeeping_tick(now);
    CHECK(lv_subject_get_int(active) == 0);

    REQUIRE(touch("down", 10, 10) == 204);
    REQUIRE(touch("up", 10, 10) == 204);
    svc.housekeeping_tick(std::chrono::steady_clock::now());
    CHECK(lv_subject_get_int(active) == 1);

    svc.housekeeping_tick(std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kRemoteControlActiveMs + 100));
    CHECK(lv_subject_get_int(active) == 0);
}

TEST_CASE_METHOD(RemoteScreenFixture, "pairing secrets never reach a debug bundle",
                 "[remote_screen][settings]") {
    // A shared bundle that carried a browser token would let anyone on that LAN drive
    // the screen, so whatever keys the manager writes must be ones the sanitizer redacts.
    auto& m = RemoteScreenSettingsManager::instance();
    m.set_pair_code("123456");
    m.set_paired_tokens({"0123456789abcdef0123456789abcdef"});
    const auto& data = ConfigTestAccess::data(*Config::get_instance());
    REQUIRE(data.contains("remote_screen"));
    const std::string bundled =
        helix::DebugBundleCollector::sanitize_json(data["remote_screen"]).dump();
    CHECK(bundled.find("123456") == std::string::npos);
    CHECK(bundled.find("0123456789abcdef0123456789abcdef") == std::string::npos);
    CHECK(m.get_pair_code() == "123456");
    CHECK(m.get_paired_tokens() == std::vector<std::string>{"0123456789abcdef0123456789abcdef"});
}

TEST_CASE_METHOD(TouchFixture,
                 "turning sharing off mid-touch neither strands a press nor stalls the UI",
                 "[remote_screen][control][slow]") {
    auto& svc = RemoteScreenService::instance();
    auto headers = json_headers();
    headers.push_back({"X-Helix-Pair", token});
    const int port = svc.port();
    // A press arrives and is queued for the UI thread, which is busy (nothing pumps it).
    std::thread client([&] {
        (void)helix::test::raw_http(port, "POST", "/touch", headers,
                                    R"({"type":"down","x":10,"y":10})");
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // The person at the printer turns sharing off in that moment.
    const auto start = std::chrono::steady_clock::now();
    RemoteScreenSettingsManager::instance().set_enabled(false);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(300));
    client.join();

    // The queued press now runs, after the server is gone: it must not press anything.
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(helix::remote::RemotePointer::instance().pressed());
}

TEST_CASE_METHOD(TouchFixture, "a press nobody finished is released by the housekeeping tick",
                 "[remote_screen][control]") {
    auto& svc = RemoteScreenService::instance();
    REQUIRE(touch("down", 10, 10) == 204);
    REQUIRE(helix::remote::RemotePointer::instance().pressed());
    svc.housekeeping_tick(std::chrono::steady_clock::now());
    CHECK(helix::remote::RemotePointer::instance().pressed());
    svc.housekeeping_tick(std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kTouchStaleMs + 100));
    CHECK_FALSE(helix::remote::RemotePointer::instance().pressed());
}

TEST_CASE_METHOD(RemoteScreenFixture,
                 "webcam sync waits for the locality verdict, then names the entry by it",
                 "[remote_screen][webcam]") {
    auto& svc = RemoteScreenService::instance();
    svc.init(nullptr);
    RemoteScreenSettingsManager::instance().set_enabled(true);
    REQUIRE(svc.running());

    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(client, state);
    auto screen_entries = [&] {
        std::vector<std::string> names;
        api.timelapse().get_webcam_list(
            [&](const std::vector<WebcamInfo>& cams) {
                for (const auto& c : cams) {
                    if (webcam::is_own_screen_webcam(c)) {
                        names.push_back(c.name);
                    }
                }
            },
            [](const MoonrakerError&) {});
        return names;
    };

    // Before the connection says where Moonraker is, a guess would post the wrong entry.
    sync_remote_screen_webcam(api, MoonrakerLocality::Unknown);
    CHECK(screen_entries().empty());

    sync_remote_screen_webcam(api, MoonrakerLocality::Remote);
    auto remote = screen_entries();
    REQUIRE(remote.size() == 1);
    CHECK(remote[0].rfind(std::string(kRemoteScreenWebcamName) + " (", 0) == 0);
}

TEST_CASE_METHOD(RemoteScreenFixture,
                 "webcam sync: with the webcam entry off the screen is shared but not listed",
                 "[remote_screen][webcam]") {
    auto& svc = RemoteScreenService::instance();
    auto& m = RemoteScreenSettingsManager::instance();
    svc.init(nullptr);
    m.set_enabled(true);
    REQUIRE(svc.running());

    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(client, state);
    auto listed = [&] {
        size_t n = 0;
        api.timelapse().get_webcam_list(
            [&](const std::vector<WebcamInfo>& cams) {
                for (const auto& c : cams) {
                    n += webcam::is_own_screen_webcam(c) ? 1 : 0;
                }
            },
            [](const MoonrakerError&) {});
        return n;
    };

    sync_remote_screen_webcam(api, MoonrakerLocality::Remote);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(listed() == 1);
    REQUIRE_FALSE(m.get_webcam_uid().empty());

    m.set_webcam(false);
    sync_remote_screen_webcam(api, MoonrakerLocality::Remote);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(svc.running());
    CHECK(listed() == 0);
    CHECK(m.get_webcam_uid().empty());

    m.set_webcam(true);
    sync_remote_screen_webcam(api, MoonrakerLocality::Remote);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(listed() == 1);
}

// ---------------------------------------------------------------------------
// Web Setup's lock PIN across the service's own lifecycle
// ---------------------------------------------------------------------------

namespace {

/// A Web Setup API request from a client thread while this thread runs the UI thread's
/// queue, which answers it; the status and the body's reason.
std::pair<int, std::string> setup_request(const char* method, const std::string& path,
                                          const std::string& token, const std::string& body = "") {
    std::vector<std::pair<std::string, std::string>> h = {{"X-Helix-Pair", token}};
    if (std::string(method) == "POST") {
        h.push_back({"Content-Type", "application/json"});
        h.push_back({"X-Helix-Touch", "1"});
    }
    std::atomic<bool> done{false};
    helix::test::RawHttpReply reply;
    const int port = RemoteScreenService::instance().port();
    std::thread client([&] {
        reply = helix::test::raw_http(port, method, path, h, body);
        done = true;
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done.load() && std::chrono::steady_clock::now() < deadline) {
        helix::ui::UpdateQueue::instance().drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    client.join();
    const auto j = nlohmann::json::parse(reply.body, nullptr, false);
    return {reply.status, j.is_object() ? j.value("reason", "") : ""};
}

/// A lock PIN set for the case, removed after it.
struct LockPin {
    explicit LockPin(const std::string& pin) {
        REQUIRE(LockManager::instance().set_pin(pin));
    }
    ~LockPin() {
        LockManager::instance().remove_pin();
    }
};

} // namespace

TEST_CASE_METHOD(RemoteScreenFixture,
                 "service: a server stop and Forget Paired Browsers end Web Setup's PIN unlocks",
                 "[remote_screen][web_setup][web_pin]") {
    auto& svc = RemoteScreenService::instance();
    auto& m = RemoteScreenSettingsManager::instance();
    const std::vector<std::string> tokens{std::string(32, 'a')};
    Config::get_instance()->set<nlohmann::json>("/remote_screen/paired_tokens", tokens);
    svc.init(nullptr);
    m.set_enabled(true);
    REQUIRE(svc.running());
    helix::ui::UpdateQueue::instance().drain();
    LockPin pin("2468");
    const std::string right = R"({"pin":"2468"})";

    CHECK(setup_request("GET", "/setup/api/layout", tokens[0]) ==
          std::make_pair(401, std::string("pin_required")));
    REQUIRE(setup_request("POST", "/setup/api/unlock", tokens[0], right).first == 200);
    REQUIRE(setup_request("GET", "/setup/api/layout", tokens[0]).first == 200);

    SECTION("a server stop") {
        m.set_enabled(false);
        m.set_enabled(true);
        REQUIRE(svc.running());
        // Still paired, no longer unlocked.
        CHECK(setup_request("GET", "/setup/api/layout", tokens[0]) ==
              std::make_pair(401, std::string("pin_required")));
    }
    SECTION("Forget Paired Browsers") {
        m.forget_paired_browsers();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(setup_request("GET", "/setup/api/layout", tokens[0]).first == 401);
        // A browser paired after it starts over: no unlock until it gives the PIN.
        const std::string fresh = pair_browser();
        CHECK(setup_request("GET", "/setup/api/layout", fresh) ==
              std::make_pair(401, std::string("pin_required")));
        CHECK(setup_request("POST", "/setup/api/unlock", fresh, right).first == 200);
    }
}

TEST_CASE_METHOD(RemoteScreenFixture,
                 "service: every Web Setup route but the unlock asks for the lock PIN",
                 "[remote_screen][web_setup][web_pin]") {
    auto& svc = RemoteScreenService::instance();
    const std::string token = std::string(32, 'b');
    Config::get_instance()->set<nlohmann::json>("/remote_screen/paired_tokens",
                                                nlohmann::json::array({token}));
    svc.init(nullptr);
    RemoteScreenSettingsManager::instance().set_enabled(true);
    REQUIRE(svc.running());
    LockPin pin("2468");

    // Every route there is, so a new one that skips the gate fails here.
    for (int i = 0; i < static_cast<int>(SetupRoute::Count); ++i) {
        const auto route = static_cast<SetupRoute>(i);
        if (route == SetupRoute::Unlock) {
            continue;
        }
        INFO("route " << i);
        const SetupReply r = svc.answer_web_setup(route, "{}", token);
        CHECK(r.status == 401);
        CHECK(nlohmann::json::parse(r.body, nullptr, false).value("reason", "") == "pin_required");
    }
    CHECK(svc.answer_web_setup(SetupRoute::Unlock, R"({"pin":"2468"})", token).status == 200);
    CHECK(svc.answer_web_setup(SetupRoute::GetLayout, "", token).status == 200);
}

TEST_CASE_METHOD(RemoteScreenFixture, "service: a started server answers the Settings routes",
                 "[remote_screen][web_setup][web_settings]") {
    auto& svc = RemoteScreenService::instance();
    const std::string token = std::string(32, 'c');
    Config::get_instance()->set<nlohmann::json>("/remote_screen/paired_tokens",
                                                nlohmann::json::array({token}));
    svc.init(nullptr);
    RemoteScreenSettingsManager::instance().set_enabled(true);
    REQUIRE(svc.running());

    CHECK(svc.answer_web_setup(SetupRoute::GetSettings, "", token).status == 200);
    CHECK(svc.answer_web_setup(SetupRoute::GetLayout, "", token).status == 200);
}
