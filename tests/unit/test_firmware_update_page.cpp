// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_firmware_update.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "board_identity.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "firmware_update_check.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_client_mock.h"
#include "test_helpers/mock_client_subclass.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The Firmware Update page's start path, on a stock U1 with a temp directory as the USB stick
// and a fake runner as the flasher: nothing here runs a vendor script.

using helix::settings::FirmwareUpdateOverlay;
using json = nlohmann::json;

namespace {

/// Answers print_stats queries with a chosen state, now or when released, and
/// serves everything else through the mock's real handlers.
class PrintStateClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == "printer.objects.query" && params.contains("objects") &&
            params["objects"].contains("print_stats")) {
            ++queries;
            if (hold) {
                held.push_back(success_cb);
            } else if (success_cb) {
                success_cb(answer());
            }
            return 1;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    json answer() const {
        return json{{"jsonrpc", "2.0"},
                    {"result", {{"status", {{"print_stats", {{"state", state}}}}}}}};
    }

    void release() {
        for (auto& cb : held) {
            if (cb) {
                cb(answer());
            }
        }
        held.clear();
    }

    std::string state = "standby";
    bool hold = false;
    int queries = 0;
    std::vector<helix::SharedCallback<void(const json&)>> held;
};

struct PageFx : LVGLUITestFixture {
    ScopedEnv flag{"HELIX_FWUPDATE_UNVERIFIED_APPLY", "1"};
    helix::testing::ShutdownFirst<PrintStateClient> client{
        MoonrakerClientMock::PrinterType::VORON_24};
    helix::IMoonrakerClient* previous_client = nullptr;
    std::filesystem::path usb;
    std::atomic<int> launches{0};
    FirmwareUpdateOverlay page;

    PageFx() {
        helix::board::set_current_override(helix::board::Board::SnapmakerU1);
        previous_client = get_moonraker_client();
        set_moonraker_client(&client);
        usb = std::filesystem::temp_directory_path() /
              ("helix_fwupdate_page_" + std::to_string(::getpid()));
        std::filesystem::remove_all(usb);
        std::filesystem::create_directories(usb);
        std::ofstream(usb / "U1_1.2.3.bin", std::ios::binary).put('x');
        std::filesystem::resize_file(usb / "U1_1.2.3.bin", 64ull * 1024 * 1024);

        page.ensure_subjects();
        page.set_image_roots([this] { return std::vector<std::string>{usb.string()}; });
        // The launcher's stand-in: counts the start and records itself as the
        // running flasher, as the real launcher's pid file would.
        page.set_process_runner([this](const std::vector<std::string>& argv, int) {
            ++launches;
            std::ofstream(argv.back(), std::ios::trunc) << ::getpid() << "\n";
            return helix::CommandResult{true, false, 0, "", ""};
        });
        page.refresh(false);
        drain();
    }

    ~PageFx() override {
        drain();
        set_moonraker_client(previous_client);
        helix::board::set_current_override(std::nullopt);
        std::filesystem::remove_all(usb);
    }

    static void drain() {
        for (int i = 0; i < 20; ++i) {
            helix::ui::UpdateQueue::instance().drain();
        }
    }

    /// Every start handed to the worker pool has run and reported back.
    void settle() {
        REQUIRE(wait_until([] { return helix::http::HttpExecutor::fast().inflight() == 0; }));
        drain();
    }

    static int subject_int(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }
};

} // namespace

TEST_CASE_METHOD(PageFx, "Firmware page: a fresh print_stats of printing starts nothing",
                 "[fwupdate][fwupdate_page]") {
    REQUIRE(subject_int("fwupdate_image_count") == 1);
    client.state = "printing";

    page.request_image_install(0);
    helix::test::answer_top_modal("btn_primary");
    settle();

    CHECK(client.queries == 1);
    CHECK(launches.load() == 0);
    CHECK(subject_int("fwupdate_view") == FirmwareUpdateOverlay::kViewList);
}

TEST_CASE_METHOD(PageFx, "Firmware page: two confirmed installs start one flash",
                 "[fwupdate][fwupdate_page]") {
    REQUIRE(subject_int("fwupdate_image_count") == 1);
    client.hold = true;

    // Both dialogs open before either is answered, as two quick taps make them.
    page.request_image_install(0);
    page.request_image_install(0);
    helix::test::answer_top_modal("btn_primary");
    helix::test::answer_top_modal("btn_primary");
    client.release();
    settle();

    CHECK(launches.load() == 1);
    CHECK(subject_int("fwupdate_view") == FirmwareUpdateOverlay::kViewProgress);
    CHECK(subject_int("fwupdate_run_state") == FirmwareUpdateOverlay::kRunRunning);
}

using namespace helix::fwupdate;

namespace {

// A vendor answer shaped like the ones the research found: the release under a
// "data" wrapper, numbers where the vendor sends numbers.
constexpr const char* kFixture = R"({
  "code": 0,
  "data": {
    "version": "1.2.3.4",
    "url": "https://cdn.example.invalid/fw/U1_1.2.3.4.bin",
    "size": 268435456,
    "digest": {"sha256": "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"}
  }
})";

constexpr CheckSource kSource = {"https://updates.example.invalid/latest",
                                 "/data/version",
                                 "/data/url",
                                 "/data/size",
                                 "/data/digest/sha256",
                                 nullptr};

} // namespace

TEST_CASE("Firmware check: a vendor answer is read through the row's field paths",
          "[fwupdate][fwupdate_check]") {
    const auto fw = parse_check_response(kSource, kFixture);
    REQUIRE(fw.has_value());
    CHECK(fw->version == "1.2.3.4");
    CHECK(fw->download_url == "https://cdn.example.invalid/fw/U1_1.2.3.4.bin");
    CHECK(fw->size == 268435456u);
    CHECK(fw->sha256 == "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08");

    const CheckSource in_array = {"u", "/releases/1/v", nullptr, nullptr, nullptr, nullptr};
    const auto second = parse_check_response(in_array, R"({"releases":[{"v":"a"},{"v":"b"}]})");
    REQUIRE(second.has_value());
    CHECK(second->version == "b");
    CHECK(second->size == 0u);
    CHECK_FALSE(parse_check_response(in_array, R"({"releases":[{"v":"a"}]})").has_value());

    CHECK_FALSE(parse_check_response(kSource, "not json").has_value());
    CHECK_FALSE(parse_check_response(kSource, R"({"data":{"url":"x"}})").has_value());
}

TEST_CASE("Firmware check: failures back off, a job or suppressed checks skip",
          "[fwupdate][fwupdate_check]") {
    CHECK(backoff_ticks(2) == 1);
    CHECK(backoff_ticks(40) == 6);

    CheckState s;
    CHECK_FALSE(should_check(s, /*suppressed=*/true, false, true));
    CHECK_FALSE(should_check(s, false, false, /*has_source=*/false));
    CHECK(should_check(s, false, false, true));
    CHECK_FALSE(should_check(s, false, /*job=*/true, true));

    record_check(s, false);
    record_check(s, false);
    REQUIRE(s.consecutive_failures == 2);
    CHECK_FALSE(should_check(s, false, false, true)); // one tick of backoff
    CHECK(should_check(s, false, false, true));
    record_check(s, true);
    CHECK(s.consecutive_failures == 0);
    CHECK(should_check(s, false, false, true));
}

TEST_CASE("Firmware check: a check fetches the row's URL as is and compares versions",
          "[fwupdate][fwupdate_check]") {
    std::vector<std::string> urls;
    auto answer = [&](int status, std::string body) {
        return [&urls, status, body](const std::string& url) {
            urls.push_back(url);
            return std::make_pair(status, body);
        };
    };

    auto newer = run_firmware_check(kSource, "1.2.3.3", answer(200, kFixture));
    CHECK(newer.succeeded);
    REQUIRE(newer.update.has_value());
    CHECK(newer.update->version == "1.2.3.4");
    REQUIRE(urls.size() == 1);
    CHECK(urls[0] == "https://updates.example.invalid/latest");

    auto same = run_firmware_check(kSource, "1.2.3.4", answer(200, kFixture));
    CHECK(same.succeeded);
    CHECK_FALSE(same.update.has_value());

    CHECK_FALSE(run_firmware_check(kSource, "1", answer(503, kFixture)).succeeded);
    CHECK_FALSE(run_firmware_check(kSource, "1", answer(0, "")).succeeded);
    CHECK_FALSE(run_firmware_check(kSource, "1", answer(200, "<html>")).succeeded);

    const CheckSource unconfigured = {nullptr, "/v", nullptr, nullptr, nullptr, nullptr};
    urls.clear();
    CHECK_FALSE(run_firmware_check(unconfigured, "1", answer(200, R"({"v":"2"})")).succeeded);
    CHECK(urls.empty());
}
