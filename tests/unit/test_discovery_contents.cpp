// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/failing_discovery_client.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "printer_capabilities_state.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/mock_client_subclass.h"
#include "webcam_selection.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

// The vendor model string in machine.system_info must reach detection
//
// `printer.info.hostname` is whatever the rootfs was imaged with, and several
// vendors ship a stock distro default there, a QIDI Q2 reports `linaro-alip`,
// which names neither the vendor nor the model. The same printer's
// `machine.system_info` reply carries `system_info.machine_name` = `QIDI@Q2`,
// the strongest identification signal the machine offers.
//
// PrinterDetector::auto_detect() reads exactly one identity string out of
// PrinterDiscovery, `hostname()` (printer_detector.cpp, auto_detect), so the
// model string has to arrive there or it cannot influence detection at all.
//
// These drive the REAL discovery sequence against scripted replies.

using json = nlohmann::json;

namespace {

using Client = helix::testing::ShutdownFirst<helix::test::FailingDiscoveryClient>;

/// Scripts the two replies that name the machine; an empty string is a key left out.
void script_identity(Client& client, const std::string& hostname,
                     const std::string& machine_name = "", const std::string& os_codename = "",
                     const std::string& app = "Klipper", const json& software_version = "v0.12.0") {
    client.replies["printer.info"] = {{"state", "ready"},
                                      {"state_message", "Printer is ready"},
                                      {"hostname", hostname},
                                      {"app", app},
                                      {"software_version", software_version}};
    json system_info = {{"cpu_info", {{"cpu_count", 4}, {"processor", "aarch64"}}},
                        {"distribution", {{"name", "Ubuntu 20.04.6 LTS"}, {"id", "ubuntu"}}}};
    if (!machine_name.empty()) {
        system_info["machine_name"] = machine_name;
    }
    if (!os_codename.empty()) {
        system_info["distribution"]["codename"] = os_codename;
    }
    client.replies["machine.system_info"] = {{"system_info", system_info}};
}

void discover(Client& client) {
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.discover([]() {}, [](const std::string&) {});
}

/**
 * @brief Mock transport whose machine.system_info reply arrives only when the
 *        test releases it, carrying a Z-Mod codename
 *
 * Every other method answers at once from the mock persona, so without an
 * ordering guarantee the pass would complete before the reply is released.
 */
class LateSystemInfoClient : public helix::testing::MockClientSubclass {
  public:
    explicit LateSystemInfoClient(PrinterType type) : MockClientSubclass(type) {}

    using MoonrakerClientMock::send_jsonrpc;

    void discover_printer_real(std::function<void()> on_complete) {
        MoonrakerClient::discover_printer(std::move(on_complete), [](const std::string&) {});
    }

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == "machine.system_info") {
            held_ = std::move(success_cb);
            return 0;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    bool holding() const {
        return static_cast<bool>(held_);
    }

    void release_system_info(const std::string& codename) {
        auto cb = std::move(held_);
        held_ = nullptr;
        json system_info = {{"cpu_info", {{"cpu_count", 2}, {"processor", "mips"}}},
                            {"distribution", {{"name", "zmod 1.7.5"}, {"codename", codename}}}};
        cb(json{{"jsonrpc", "2.0"}, {"result", {{"system_info", system_info}}}});
    }

  private:
    helix::SharedCallback<void(const json&)> held_;
};

} // namespace

TEST_CASE("Discovery carries the model string and codename into detection's hardware",
          "[discovery][detector][qidi][q2][creator5][1881]") {
    LVGLTestFixture fixture;
    struct Row {
        const char* name;
        const char* hostname;
        const char* machine_name;
        const char* os_codename;
        const char* identity; // what PrinterDetector scores as hostname()
    };
    const Row rows[] = {
        // A stock Q2's hostname names neither the vendor nor the model.
        {"vendor model string", "linaro-alip", "QIDI@Q2", "", "QIDI@Q2"},
        {"no model string", "voron-trident-300", "", "", "voron-trident-300"},
        // Z-Mod writes the stock model there, all that separates a Creator 5 from a Pro.
        {"distribution codename", "flashforge", "", "Creator5 2.0.0", "flashforge"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        Client client;
        script_identity(client, row.hostname, row.machine_name, row.os_codename);
        discover(client);

        CHECK(client.hardware().hostname().find(row.identity) != std::string::npos);
        CHECK(client.hardware().os_codename() == row.os_codename);
    }
}

TEST_CASE("Discovery waits for a late machine.system_info before it completes",
          "[discovery][detector][creator5][1881]") {
    // Detection runs on the pass's completed snapshot. A codename that lands
    // after completion names nothing, and a rooted non-Pro is called a Pro.
    LVGLTestFixture fixture;

    helix::testing::ShutdownFirst<LateSystemInfoClient> client(
        helix::mock::PrinterType::FLASHFORGE_CREATOR5_ZMOD);
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);

    bool completed = false;
    std::string detected_at_completion;
    client.discover_printer_real([&]() {
        completed = true;
        detected_at_completion = PrinterDetector::auto_detect(client.hardware()).type_name;
    });

    REQUIRE(client.holding());
    CHECK_FALSE(completed);

    client.release_system_info("Creator5 2.0.0");

    REQUIRE(completed);
    CHECK(detected_at_completion == "FlashForge Creator 5");
}

TEST_CASE("Discovery reads the firmware, its version and [respond]",
          "[discovery][printer_discovery][versions][first_layer_coach]") {
    LVGLTestFixture fixture;
    Client client;
    script_identity(client, "voron-trident-300", "", "", "Kalico", "v2026.07.00-0-g30c65e09");
    discover(client);

    CHECK(client.hardware().software_version() == "v2026.07.00-0-g30c65e09");
    CHECK(client.hardware().is_kalico());
    CHECK(std::string(client.hardware().firmware_name()) == "Kalico");
    // The mock printer loads [respond], as Mainsail's and Fluidd's configs do.
    REQUIRE(client.hardware().has_respond());
    CHECK(*client.hardware().has_respond());

    SECTION("a later discovery of a Klipper printer drops the Kalico marker") {
        script_identity(client, "voron-trident-300", "", "", "Klipper", "v0.13.0-100-gabcdef12");
        discover(client);

        CHECK(client.hardware().software_version() == "v0.13.0-100-gabcdef12");
        CHECK_FALSE(client.hardware().is_kalico());
        CHECK(std::string(client.hardware().firmware_name()) == "Klipper");
    }

    SECTION("a version that is not a string reads as unknown") {
        script_identity(client, "voron-trident-300", "", "", "Klipper", 42);
        discover(client);

        CHECK(client.hardware().software_version() == "unknown");
        CHECK_FALSE(client.hardware().is_kalico());
    }

    SECTION("[respond] is false without the section, and forgotten on clear") {
        helix::PrinterDiscovery hw;
        hw.parse_respond(json{{"printer", json::object()}});
        REQUIRE(hw.has_respond());
        CHECK_FALSE(*hw.has_respond());
        hw.parse_respond(json{{"respond", json::object()}});
        CHECK(*hw.has_respond());
        hw.clear();
        CHECK_FALSE(hw.has_respond());
    }
}

// Discovery must not flap the Spoolman capability flag
//
// Rediscovery reruns on every notify_klippy_ready and reconnect. A falling edge
// on the flag makes SpoolmanManager drop its poll timer and identity cache, and
// nothing re-verifies afterwards, so the edges matter and not only the end state.

TEST_CASE_METHOD(LVGLTestFixture,
                 "Discovery drops Spoolman availability only when the component is gone",
                 "[discovery][spoolman]") {
    const bool present = GENERATE(true, false);
    CAPTURE(present);

    helix::testing::ShutdownFirst<helix::test::FailingDiscoveryClient> client;
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.set_mock_spoolman_enabled(present);

    // The flag lands through AsyncLifetimeGuard::defer(), a later tick.
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };
    get_printer_state().init_subjects(false);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    drain();
    REQUIRE(get_printer_state().is_spoolman_available());

    std::vector<int> values; // every value the subject takes, the current one first
    auto* subject =
        get_printer_state().capabilities_state().subject(helix::Capability::HasSpoolman);
    REQUIRE(subject != nullptr);
    lv_observer_t* obs = lv_subject_add_observer(
        subject,
        [](lv_observer_t* o, lv_subject_t* s) {
            static_cast<std::vector<int>*>(lv_observer_get_user_data(o))
                ->push_back(lv_subject_get_int(s));
        },
        &values);
    REQUIRE(obs != nullptr);

    client.discover([]() {});
    drain();

    CHECK(get_printer_state().is_spoolman_available() == present);
    if (present) {
        CHECK(std::find(values.begin(), values.end(), 0) == values.end());
    }
    lv_observer_delete(obs);
}

// Discovery publishes the WHOLE enabled webcam list, not just its pick.
//
// A camera widget can be configured to show one camera by name, so every
// enabled entry Moonraker lists has to reach PrinterState with the health
// verdicts discovery attaches (service down, absolute URL unreachable). The
// auto-pick is derived from that list, so the two can never disagree.
//
// Drives the REAL discovery sequence against a scripted server.webcams.list.

namespace {

json cam(const std::string& name, const std::string& service, const std::string& stream,
         const std::string& snapshot, bool enabled = true) {
    return json{{"name", name},         {"service", service},
                {"stream_url", stream}, {"snapshot_url", snapshot},
                {"enabled", enabled},   {"target_fps", 15}};
}

struct DiscoveryRun {
    explicit DiscoveryRun(const json& webcams) {
        client.replies["server.webcams.list"] = {{"webcams", webcams}};
        client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
        client.discover([]() {}, [](const std::string&) {});
        // The reachability probes run on an HTTP worker, which hands the list to
        // the update queue; publishing it there defers once more. Wait for the
        // worker, then drain both hops.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (helix::http::HttpExecutor::fast().inflight() != 0 &&
               std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        helix::ui::UpdateQueue::instance().drain();
        helix::ui::UpdateQueue::instance().drain();
    }
    ~DiscoveryRun() {
        // The global PrinterState outlives this test; leave it as "no webcam".
        get_printer_state().capabilities_state().set_webcam_available(false);
        helix::ui::UpdateQueue::instance().drain();
    }
    helix::testing::ShutdownFirst<helix::test::FailingDiscoveryClient> client;
};

} // namespace

TEST_CASE("Discovery keeps every enabled webcam and derives the auto-pick from the list",
          "[discovery][webcam][camera]") {
    LVGLTestFixture fixture;
    DiscoveryRun run(json::array({
        cam("Chamber", "webrtc-go2rtc", "/webrtc/stream.html", "/webrtc/frame.jpeg"),
        cam("Nozzle", "mjpegstreamer", "/webcam/?action=stream", "/webcam/?action=snapshot"),
        cam("Old", "mjpegstreamer", "/old/?action=stream", "/old/?action=snapshot",
            /*enabled=*/false),
        cam("Bed", "ustreamer", "/bed/?action=stream", "/bed/?action=snapshot"),
    }));

    auto& ps = get_printer_state();
    const auto& cams = ps.capabilities_state().get_webcams();
    REQUIRE(cams.size() == 3); // the disabled one is not offered at all
    CHECK(cams[0].name == "Chamber");
    CHECK(cams[1].name == "Nozzle");
    CHECK(cams[2].name == "Bed");
    CHECK(cams[2].service == "ustreamer");
    CHECK(cams[0].unavailable_reason.empty());

    // Auto-pick: the first MJPEG-family entry, not the first entry. (The
    // subjects behind has_webcam()/webcam_count are pinned on a standalone
    // PrinterCapabilitiesState in test_printer_state_parts.cpp; the global
    // PrinterState's subjects are not initialized under this fixture.)
    CHECK(ps.capabilities_state().get_webcam_stream_url() == "/webcam/?action=stream");
    CHECK(ps.capabilities_state().get_webcam_snapshot_url() == "/webcam/?action=snapshot");
}

TEST_CASE("webcam discovery skips HelixScreen's own screen entry",
          "[discovery][webcam][remote_screen]") {
    LVGLTestFixture fixture;
    SECTION("with a real camera beside it, the real camera is picked") {
        DiscoveryRun run(json::array({
            cam(helix::kRemoteScreenWebcamName, "mjpegstreamer-adaptive",
                "/helixscreen/screen/snapshot.jpg", "/helixscreen/screen/snapshot.jpg"),
            cam("Nozzle", "mjpegstreamer", "/webcam/?action=stream", "/webcam/?action=snapshot"),
        }));
        auto& caps = get_printer_state().capabilities_state();
        REQUIRE(caps.get_webcams().size() == 1);
        CHECK(caps.get_webcams()[0].name == "Nozzle");
        CHECK(caps.get_webcam_snapshot_url() == "/webcam/?action=snapshot");
    }
    SECTION("alone, no camera is offered") {
        DiscoveryRun run(json::array({
            cam(helix::kRemoteScreenWebcamName, "mjpegstreamer-adaptive",
                "/helixscreen/screen/snapshot.jpg", "/helixscreen/screen/snapshot.jpg"),
        }));
        auto& caps = get_printer_state().capabilities_state();
        CHECK(caps.get_webcams().empty());
        CHECK(caps.get_webcam_snapshot_url() != "/helixscreen/screen/snapshot.jpg");
    }
}

TEST_CASE("Discovery marks an unreachable absolute snapshot URL and moves on",
          "[discovery][webcam][camera]") {
    LVGLTestFixture fixture;
    // Port 9 answers nothing on any host: the probe is refused immediately.
    DiscoveryRun run(json::array({
        cam("Stale", "mjpegstreamer", "http://127.0.0.1:9/?action=stream",
            "http://127.0.0.1:9/?action=snapshot"),
        cam("Nozzle", "mjpegstreamer", "/webcam/?action=stream", "/webcam/?action=snapshot"),
    }));

    auto& ps = get_printer_state();
    const auto& cams = ps.capabilities_state().get_webcams();
    REQUIRE(cams.size() == 2);
    // Still listed (a picker can show it as unavailable), but ruled out.
    CHECK(cams[0].name == "Stale");
    CHECK(cams[0].unavailable_reason.rfind("unreachable", 0) == 0);
    CHECK(cams[1].unavailable_reason.empty());
    CHECK(ps.capabilities_state().get_webcam_stream_url() == "/webcam/?action=stream");
}
