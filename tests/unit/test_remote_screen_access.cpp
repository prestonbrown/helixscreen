// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_panel_settings.h"
#include "ui_settings_screen_sharing.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "config.h"
#include "core/update_queue.h"
#include "host_identity.h"
#include "json_utils.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "remote_screen_control.h"
#include "remote_screen_manager.h"
#include "remote_screen_settings_manager.h"
#include "remote_screen_sink.h"
#include "remote_screen_webcam.h"
#include "screen_secrets.h"
#include "settings_manager.h"
#include "webcam_selection.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace std::chrono_literals;
using json = nlohmann::json;
using helix::ui::screen_secret_state;

// Remote control's pure rules: touch parsing, the request gate, pairing and
//        the stale-press guard.

namespace {

struct FakeClock {
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::time_point{} + 1h;
    PairingStore::Clock fn() {
        return [this] { return now; };
    }
};

struct Saved {
    std::string code;
    std::vector<std::string> tokens;
    int code_saves = 0;
    PairingStore::Persist persist() {
        return {[this](const std::string& c) {
                    code = c;
                    ++code_saves;
                },
                [this](const std::vector<std::string>& t) { tokens = t; }};
    }
};

} // namespace

TEST_CASE("parse_touch_body accepts the three types and rejects bad input",
          "[remote_screen][control]") {
    auto down = parse_touch_body(R"({"type":"down","x":10,"y":20})", 800, 480);
    REQUIRE(down.has_value());
    CHECK(down->type == TouchEvent::Type::Down);
    CHECK(down->x == 10);
    CHECK(down->y == 20);
    CHECK(parse_touch_body(R"({"type":"move","x":0,"y":0})", 800, 480)->type ==
          TouchEvent::Type::Move);
    CHECK(parse_touch_body(R"({"type":"up","x":799,"y":479})", 800, 480)->type ==
          TouchEvent::Type::Up);

    CHECK_FALSE(parse_touch_body(R"({"type":"tap","x":1,"y":1})", 800, 480));
    CHECK_FALSE(parse_touch_body(R"({"type":"down","y":1})", 800, 480));
    CHECK_FALSE(parse_touch_body(R"({"type":"down","x":"1","y":1})", 800, 480));
    CHECK_FALSE(parse_touch_body(R"({"type":"down","x":1.5,"y":1})", 800, 480));
    CHECK_FALSE(parse_touch_body(R"({"type":"down","x":800,"y":1})", 800, 480));
    CHECK_FALSE(parse_touch_body(R"({"type":"down","x":-1,"y":1})", 800, 480));
    CHECK_FALSE(parse_touch_body("not json", 800, 480));
    CHECK_FALSE(parse_touch_body(R"({"type":"down","x":1,"y":1})", 0, 0));
}

TEST_CASE("check_touch_request gates control, CSRF, origin and pairing",
          "[remote_screen][control]") {
    const std::string json = "application/json";
    const std::string host = "192.168.1.9:7130";
    CHECK(check_touch_request(false, false, json, "1", "", host, "", TouchPairing::NotPaired) ==
          TouchGate::ControlOff);
    CHECK(check_touch_request(true, false, "text/plain", "1", "", host, "",
                              TouchPairing::NotPaired) == TouchGate::BadContentType);
    CHECK(check_touch_request(true, false, json, "", "", host, "", TouchPairing::NotPaired) ==
          TouchGate::MissingHeader);
    CHECK(check_touch_request(true, false, json, "1", "http://evil.example", host, "",
                              TouchPairing::NotPaired) == TouchGate::OriginMismatch);
    CHECK(check_touch_request(true, true, json, "1", "http://" + host, host, "",
                              TouchPairing::NotPaired) == TouchGate::NotPaired);
    CHECK(check_touch_request(true, true, json, "1", "http://" + host, host, "",
                              TouchPairing::Paired) == TouchGate::Allowed);
    // Behind nginx, auth_request already decided: no cookie needed.
    CHECK(check_touch_request(true, false, json, "1", "", host, "", TouchPairing::NotPaired) ==
          TouchGate::Allowed);
    // A charset parameter on the content type is still JSON.
    CHECK(check_touch_request(true, false, "application/json; charset=utf-8", "1", "", host, "",
                              TouchPairing::NotPaired) == TouchGate::Allowed);
    // A rebound page is same-origin and may set any header: only the Host gives it away.
    CHECK(check_touch_request(true, true, json, "1", "http://evil.example:7130",
                              "evil.example:7130", "",
                              TouchPairing::HostNotAllowed) == TouchGate::HostNotAllowed);
}

TEST_CASE("a forwarded host counts for the origin check only behind nginx",
          "[remote_screen][control]") {
    const std::string json = "application/json";
    // A reverse proxy at https://proxy.example/printer/ in front of the printer's nginx:
    // the browser's Origin names the proxy, Host names the printer.
    const std::string origin = "https://proxy.example";
    const std::string host = "printer.local";

    SECTION("X-Forwarded-Host: the first entry is the one the browser addressed") {
        CHECK(trusted_forwarded_host(true, "proxy.example", "") == "proxy.example");
        CHECK(trusted_forwarded_host(true, "proxy.example, inner.lan", "") == "proxy.example");
        CHECK(trusted_forwarded_host(true, " proxy.example:8443 ", "") == "proxy.example:8443");
    }
    SECTION("Forwarded: host= of the first element, quoted or not") {
        CHECK(trusted_forwarded_host(true, "", "for=10.0.0.2;host=proxy.example;proto=https") ==
              "proxy.example");
        CHECK(trusted_forwarded_host(true, "",
                                     R"(proto=https;Host="proxy.example:8443", )"
                                     R"(host=inner.lan)") == "proxy.example:8443");
        CHECK(trusted_forwarded_host(true, "", "for=10.0.0.2;proto=https").empty());
        CHECK(trusted_forwarded_host(true, "proxy.example", "host=other.example") ==
              "proxy.example");
    }
    SECTION("a server facing the LAN ignores both headers") {
        CHECK(trusted_forwarded_host(false, "proxy.example", "").empty());
        CHECK(trusted_forwarded_host(false, "", "host=proxy.example").empty());
    }
    SECTION("through nginx, an Origin naming the forwarded host is accepted") {
        const std::string fwd = trusted_forwarded_host(true, "proxy.example", "");
        CHECK(check_touch_request(true, false, json, "1", origin, host, fwd,
                                  TouchPairing::NotPaired) == TouchGate::Allowed);
        // Any other origin is still refused.
        CHECK(check_touch_request(true, false, json, "1", "https://evil.example", host, fwd,
                                  TouchPairing::NotPaired) == TouchGate::OriginMismatch);
    }
    SECTION("a direct request with a mismatched Origin is refused whatever it forwards") {
        const std::string fwd = trusted_forwarded_host(false, "proxy.example", "");
        CHECK(check_touch_request(true, true, json, "1", origin, host, fwd, TouchPairing::Paired) ==
              TouchGate::OriginMismatch);
    }
    SECTION("through nginx without forwarding headers the mismatch is still refused") {
        CHECK(check_touch_request(true, false, json, "1", origin, host, "",
                                  TouchPairing::NotPaired) == TouchGate::OriginMismatch);
    }
    SECTION("an accepted forwarded origin on the LAN still needs pairing") {
        CHECK(check_touch_request(true, true, json, "1", origin, host, "proxy.example",
                                  TouchPairing::NotPaired) == TouchGate::NotPaired);
    }
}

TEST_CASE("host_addresses_device: the printer's own addresses only",
          "[remote_screen][control][pairing_off]") {
    const std::string own = "voron";
    SECTION("IP literals, localhost and the device's .local name, port or not") {
        for (const char* host : {"192.168.1.9", "192.168.1.9:7130", "10.0.0.2:80", "[fe80::1]",
                                 "[::1]:7130", "[2001:db8::5]:8080", "localhost", "LOCALHOST:7130",
                                 "voron.local", "VORON.LOCAL:7130", "voron.local.", "localhost."}) {
            CAPTURE(host);
            CHECK(host_addresses_device(host, own));
        }
    }
    SECTION("a domain name, which a DNS-rebinding page sends, is refused") {
        for (const char* host :
             {"evil.example", "evil.example:7130", "192.168.1.9.evil.example", "voron.evil.example",
              "voron.local.evil.example", "evilvoron.local", "voron.lan", "printer.home.arpa",
              "localhost.evil.example", "other.local"}) {
            CAPTURE(host);
            CHECK_FALSE(host_addresses_device(host, own));
        }
    }
    SECTION("malformed Host values are refused") {
        for (const char* host :
             {"", "   ", ":7130", "[::1", "[::1]x", "[::1]:", "[not-ip]", "fe80::1",
              "192.168.1.9:port", "192.168.1.9:123456", "192.168.1.9:7130:1", "1.2.3"}) {
            CAPTURE(host);
            CHECK_FALSE(host_addresses_device(host, own));
        }
    }
    SECTION("the bare host name is refused: search domains, LLMNR and NBNS resolve it") {
        CHECK_FALSE(host_addresses_device("voron", own));
        CHECK_FALSE(host_addresses_device("Voron:7130", own));
        CHECK_FALSE(host_addresses_device("raspberrypi", "raspberrypi"));
    }
    SECTION("a fully qualified device name answers only to its first label .local") {
        CHECK_FALSE(host_addresses_device("voron.lan", "voron.lan"));
        CHECK(host_addresses_device("voron.local", "voron.lan"));
        CHECK_FALSE(host_addresses_device("lan.local", "voron.lan"));
    }
    SECTION("without a device name only addresses and localhost pass") {
        CHECK(host_addresses_device("192.168.1.9", ""));
        CHECK(host_addresses_device("localhost", ""));
        CHECK_FALSE(host_addresses_device(".local", ""));
        CHECK_FALSE(host_addresses_device("voron", ""));
        // A trailing dot is stripped first, so a name of only a dot is no name.
        CHECK_FALSE(host_addresses_device(".local", "."));
    }
}

TEST_CASE("touch_pairing: a token always counts; without one, pairing off needs the device's "
          "own address",
          "[remote_screen][control][pairing_off]") {
    CHECK(touch_pairing(true, true, "evil.example", "voron") == TouchPairing::Paired);
    CHECK(touch_pairing(false, true, "evil.example", "voron") == TouchPairing::Paired);
    CHECK(touch_pairing(true, false, "192.168.1.9", "voron") == TouchPairing::NotPaired);
    CHECK(touch_pairing(false, false, "192.168.1.9:7130", "voron") == TouchPairing::Paired);
    CHECK(touch_pairing(false, false, "voron.local", "voron") == TouchPairing::Paired);
    CHECK(touch_pairing(false, false, "evil.example:7130", "voron") ==
          TouchPairing::HostNotAllowed);
}

TEST_CASE("pairing: 6th wrong code inside 60s is RateLimited, a right code later pairs",
          "[remote_screen][control]") {
    FakeClock clock;
    Saved saved;
    PairingStore store("123456", {}, saved.persist(), clock.fn());
    std::string token;
    for (int i = 0; i < kPairAttemptsPerWindow; ++i) {
        CHECK(store.try_pair("000000", token) == PairingStore::PairResult::WrongCode);
    }
    CHECK(store.try_pair("123456", token) == PairingStore::PairResult::RateLimited);
    CHECK(store.retry_after_seconds() > 0);
    clock.now += std::chrono::milliseconds(kPairWindowMs + 1000);
    CHECK(store.retry_after_seconds() == 0);
    CHECK(store.try_pair("123456", token) == PairingStore::PairResult::Paired);
}

TEST_CASE("pairing: 50 cumulative failures rotate the code", "[remote_screen][control]") {
    FakeClock clock;
    Saved saved;
    PairingStore store("123456", {}, saved.persist(), clock.fn());
    std::string token;
    for (int i = 0; i < kPairFailuresBeforeRotate; ++i) {
        store.try_pair("000000", token);
        clock.now += std::chrono::milliseconds(kPairWindowMs / kPairAttemptsPerWindow + 1000);
    }
    CHECK(store.code() != "123456");
    CHECK(saved.code == store.code());
    CHECK(store.try_pair("123456", token) == PairingStore::PairResult::WrongCode);
}

TEST_CASE("pairing: 9th token evicts the least recently used", "[remote_screen][control]") {
    FakeClock clock;
    Saved saved;
    PairingStore store("123456", {}, saved.persist(), clock.fn());
    std::vector<std::string> tokens;
    for (size_t i = 0; i < kMaxPairedBrowsers; ++i) {
        std::string t;
        REQUIRE(store.try_pair("123456", t) == PairingStore::PairResult::Paired);
        tokens.push_back(t);
    }
    // Using the first one makes the second the least recently used.
    CHECK(store.is_paired(tokens[0]));
    std::string ninth;
    REQUIRE(store.try_pair("123456", ninth) == PairingStore::PairResult::Paired);
    CHECK(store.is_paired(tokens[0]));
    CHECK_FALSE(store.is_paired(tokens[1]));
    CHECK(store.is_paired(ninth));
    CHECK(saved.tokens.size() == kMaxPairedBrowsers);
}

TEST_CASE("pairing: forget_all clears tokens and changes the code", "[remote_screen][control]") {
    Saved saved;
    PairingStore store("123456", {"aaaa"}, saved.persist());
    CHECK(store.is_paired("aaaa"));
    store.forget_all();
    CHECK_FALSE(store.is_paired("aaaa"));
    CHECK(store.code() != "123456");
    CHECK(saved.tokens.empty());
    CHECK(saved.code == store.code());
}

TEST_CASE("pairing: an empty stored code becomes six random digits and is saved",
          "[remote_screen][control]") {
    Saved saved;
    PairingStore store("", {}, saved.persist());
    CHECK(saved.code == store.code());
    std::set<std::string> draws{store.code()};
    for (int i = 0; i < 3; ++i) {
        draws.insert(PairingStore::generate_code());
    }
    CHECK(draws.size() > 1);
    for (const std::string& c : draws) {
        CAPTURE(c);
        CHECK(c.size() == 6);
        CHECK(std::all_of(c.begin(), c.end(), [](char ch) { return ch >= '0' && ch <= '9'; }));
    }
}

TEST_CASE("pairing: revoke forgets the one browser it names and nothing else",
          "[remote_screen][control]") {
    FakeClock clock;
    Saved saved;
    PairingStore store("123456", {}, saved.persist(), clock.fn());
    std::string first;
    std::string second;
    REQUIRE(store.try_pair("123456", first) == PairingStore::PairResult::Paired);
    REQUIRE(store.try_pair("123456", second) == PairingStore::PairResult::Paired);

    CHECK_FALSE(store.revoke("0123456789abcdef0123456789abcdef"));
    CHECK_FALSE(store.revoke(""));
    CHECK(saved.tokens.size() == 2);

    CHECK(store.revoke(first));
    CHECK_FALSE(store.is_paired(first));
    CHECK(store.is_paired(second));
    CHECK(saved.tokens == std::vector<std::string>{second});
}

namespace {

// Records routing behavior. wants_frames() == (wants_ && started_) so a sink
// whose start() left it unstarted never receives frames.
class FakeSink : public RemoteScreenSink {
  public:
    bool start_returns_ = true; // what start() reports
    bool wants_ = true;         // "enabled" flag
    bool started_ = false;

    int on_frame_count_ = 0;
    RemoteScreenFrame last_frame_{};

    bool start() override {
        started_ = start_returns_;
        return start_returns_;
    }

    void stop() override {
        started_ = false;
    }

    bool wants_frames() const override {
        return wants_ && started_;
    }

    void on_frame(const RemoteScreenFrame& frame) override {
        ++on_frame_count_;
        last_frame_ = frame;
    }

    const char* name() const override {
        return "FakeSink";
    }
};

RemoteScreenFrame make_frame() {
    RemoteScreenFrame f;
    static const uint8_t px = 0xAB;
    f.px_map = &px;
    f.x1 = 10;
    f.y1 = 20;
    f.x2 = 41;
    f.y2 = 51;
    f.disp_w = 480;
    f.disp_h = 320;
    f.color_format = 16; // arbitrary lv_color_format_t value
    f.src_stride = 128;
    return f;
}

} // namespace

TEST_CASE("RemoteScreenManager: only a willing, started sink receives frames", "[remote_screen]") {
    RemoteScreenManager mgr;
    REQUIRE_FALSE(mgr.any_active());
    mgr.on_frame(make_frame()); // no sinks: safe

    auto willing = std::make_unique<FakeSink>();
    auto quiet = std::make_unique<FakeSink>();
    quiet->wants_ = false;
    auto failed = std::make_unique<FakeSink>();
    failed->start_returns_ = false;
    auto* willing_r = willing.get();
    auto* quiet_r = quiet.get();
    auto* failed_r = failed.get();
    mgr.add_sink(std::move(willing));
    mgr.add_sink(std::move(quiet));
    mgr.add_sink(std::move(failed));
    mgr.start();

    REQUIRE(mgr.any_active());
    const RemoteScreenFrame f = make_frame();
    mgr.on_frame(f);

    CHECK(willing_r->on_frame_count_ == 1);
    CHECK(willing_r->last_frame_.px_map == f.px_map);
    CHECK(quiet_r->on_frame_count_ == 0);
    CHECK(failed_r->on_frame_count_ == 0);
}

// The webcam entry the screen server registers in Moonraker, and the round
//        trip through the mock's registry.

TEST_CASE("select_lan_ipv4 skips 127.x, 169.254.x and IPv6", "[remote_screen][webcam]") {
    CHECK(select_lan_ipv4({"127.0.0.1", "::1", "fe80::1", "169.254.3.4", "192.168.1.9",
                           "10.0.0.2"}) == "192.168.1.9");
    CHECK(select_lan_ipv4({"127.0.0.1", "fe80::1"}).empty());
    CHECK(select_lan_ipv4({}).empty());
}

namespace {

/// The screen's webcam entry tracked across reconciles, against the mock's registry.
struct WebcamReconcileHarness {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
    std::string uid;
    int stores = 0;

    WebcamReconcileHarness() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPI>(client, state);
    }

    std::optional<json> item(const std::string& lan_ip = "192.168.1.40") const {
        return remote_screen_webcam_item(kRemoteScreenWebcamName, true, false, "", lan_ip, 7130,
                                         800, 480);
    }

    void reconcile(const std::optional<json>& want) {
        reconcile_remote_screen_webcam(*api, want, kRemoteScreenWebcamName, uid,
                                       [this](const std::string& u) {
                                           uid = u;
                                           ++stores;
                                       });
    }

    std::vector<WebcamInfo> screens() {
        std::vector<WebcamInfo> out;
        api->timelapse().get_webcam_list(
            [&](const std::vector<WebcamInfo>& cams) {
                for (const auto& c : cams)
                    if (webcam::is_own_screen_webcam(c))
                        out.push_back(c);
            },
            [](const MoonrakerError&) {});
        return out;
    }

    /// What Moonraker stored for the tracked entry, aspect_ratio included.
    json stored() {
        auto& posted = client.impl().posted_webcams();
        std::lock_guard<std::mutex> lock(posted.mutex);
        for (const auto& e : posted.items) {
            if (json_util::safe_string(e, "uid", "") == uid) {
                return e;
            }
        }
        return json();
    }
    /// What the user does when the screen tile looks wrong: pick another aspect ratio.
    void set_aspect(const std::string& ratio) {
        api->timelapse().post_webcam(
            json{{"uid", uid}, {"aspect_ratio", ratio}}, [](const WebcamInfo&) {},
            [](const MoonrakerError&) {});
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "screen webcam: with no uid remembered, an entry showing our snapshot is adopted",
                 "[remote_screen][webcam]") {
    WebcamReconcileHarness h;
    // An entry the user renamed and reshaped, with no uid stored for it.
    json legacy = *h.item();
    legacy["name"] = "Printer screen";
    legacy["aspect_ratio"] = "4:3";
    std::string legacy_uid;
    h.api->timelapse().post_webcam(
        legacy, [&](const WebcamInfo& cam) { legacy_uid = cam.uid; }, [](const MoonrakerError&) {});
    REQUIRE_FALSE(legacy_uid.empty());

    h.reconcile(h.item());
    const auto screens = h.screens();
    REQUIRE(screens.size() == 1);
    CHECK(screens[0].name == "Printer screen");
    CHECK(h.uid == legacy_uid);
    CHECK(json_util::safe_string(h.stored(), "aspect_ratio", "") == "4:3");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "screen webcam: the aspect ratio is set on create and the user's choice is kept",
                 "[remote_screen][webcam]") {
    WebcamReconcileHarness h;
    h.reconcile(h.item());
    REQUIRE_FALSE(h.uid.empty());
    CHECK(json_util::safe_string(h.stored(), "aspect_ratio", "") == "5:3");

    h.set_aspect("16:9");
    // Later connects refresh the entry by uid, and a screen that reports another size
    // still leaves the user's ratio alone.
    h.reconcile(h.item("192.168.1.77"));
    h.reconcile(remote_screen_webcam_item(kRemoteScreenWebcamName, true, false, "", "192.168.1.77",
                                          7130, 1024, 600));
    CHECK(json_util::safe_string(h.stored(), "aspect_ratio", "") == "16:9");
    CHECK(json_util::safe_string(h.stored(), "snapshot_url", "") ==
          "http://192.168.1.77:7130/snapshot.jpg");
}

// screen_secret_state() decides, for every flushed frame, whether the remote screen
// may serve it. It must say Shown exactly while a marked widget can be drawn: the
// Screen Sharing page's pairing code row, open and unhidden.

namespace {

/// The state as the flush hook reads it: LVGL lays the screen out before it renders.
ScreenSecret state_after_layout() {
    lv_obj_update_layout(lv_screen_active());
    return screen_secret_state();
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "screen secret: a marked widget counts only while it can be drawn",
                 "[remote_screen][secret]") {
    lv_obj_t* parent = lv_obj_create(test_screen());
    lv_obj_set_size(parent, 200, 100);
    lv_obj_t* secret = lv_obj_create(parent);
    lv_obj_set_size(secret, 50, 20);
    process_lvgl(5);
    CHECK(state_after_layout() == ScreenSecret::Absent);

    helix::ui::mark_screen_secret(secret);
    CHECK(state_after_layout() == ScreenSecret::Shown);

    lv_obj_set_hidden(parent, true);
    CHECK(state_after_layout() == ScreenSecret::Absent);
    lv_obj_set_hidden(parent, false);
    CHECK(state_after_layout() == ScreenSecret::Shown);

    // Deleted: forgotten, never read again.
    lv_obj_delete(parent);
    CHECK(state_after_layout() == ScreenSecret::Absent);
}

namespace {

/// The Screen Sharing page built by the overlay itself, as Settings opens it.
struct ScreenSharingPageFixture : LVGLUITestFixture {
    lv_obj_t* root_ = nullptr;

    ScreenSharingPageFixture() {
        setup_printer_data(*Config::get_instance(), json::object());
        SettingsManager::instance().init_subjects();
        auto& m = RemoteScreenSettingsManager::instance();
        m.deinit_subjects();
        m.init_subjects();
        get_global_settings_panel().init_subjects();
        auto& overlay = settings::get_screen_sharing_settings_overlay();
        overlay.register_callbacks();
        root_ = overlay.create(test_screen());
        REQUIRE(root_ != nullptr);
        process_lvgl(5);
    }

    ~ScreenSharingPageFixture() override {
        settings::get_screen_sharing_settings_overlay().destroy_overlay_ui(root_);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        get_global_settings_panel().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
        setup_printer_data(*Config::get_instance(), json::object());
        RemoteScreenSettingsManager::instance().on_printer_changed();
    }

    void open() {
        lv_obj_set_hidden(root_, false);
        process_lvgl(5);
    }
};

} // namespace

TEST_CASE_METHOD(ScreenSharingPageFixture,
                 "screen secret: the pairing code row is Shown only while the page shows it",
                 "[remote_screen][secret]") {
    auto& m = RemoteScreenSettingsManager::instance();
    m.set_enabled(true);
    m.set_lan_mode(true);
    m.set_control(true);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(5);

    // Built but not yet pushed: hidden, nothing on the display.
    CHECK(state_after_layout() == ScreenSecret::Absent);

    open();
    CHECK(state_after_layout() == ScreenSecret::Shown);

    // Control off: pairing still works (Web Setup needs it), so the code row stays.
    m.set_control(false);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(5);
    CHECK(state_after_layout() == ScreenSecret::Shown);

    // Behind nginx too: Web Setup pairs in every mode.
    m.set_control(true);
    m.set_lan_mode(false);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(5);
    CHECK(state_after_layout() == ScreenSecret::Shown);

    // Sharing off: no pairing, no code on the page.
    m.set_enabled(false);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(5);
    CHECK(state_after_layout() == ScreenSecret::Absent);

    m.set_enabled(true);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(5);
    REQUIRE(state_after_layout() == ScreenSecret::Shown);

    // Closed: the overlay is hidden again.
    lv_obj_set_hidden(root_, true);
    CHECK(state_after_layout() == ScreenSecret::Absent);
}
