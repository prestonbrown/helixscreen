// SPDX-License-Identifier: GPL-3.0-or-later

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "core/gcode_filename.h"
#include "helix_plugin_features.h"
#include "print_photos.h"
#include "storage_report.h"
#include "storage_report_service.h"

#include <ctime>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::storage;
using nlohmann::json;

namespace {

std::size_t consumer_at(const char* key) {
    const auto i = consumer_index(key);
    REQUIRE(i.has_value());
    return *i;
}

json status_with(const json& entry) {
    return json{{"api", 2}, {"features", {{kStorageFeature, entry}}}};
}

const json kReady = {{"version", 1}, {"available", true}, {"enabled", true}, {"reason", nullptr}};

constexpr uint64_t kMb = 1024ULL * 1024ULL;

} // namespace

// The plugin's report
TEST_CASE("A plugin storage report parses per consumer", "[plugin_storage]") {
    const json result = {
        {"volume", {{"total", 1000 * kMb}, {"used", 600 * kMb}, {"free", 400 * kMb}}},
        {"floor", 100 * kMb},
        {"consumers", json::array({
                          {{"name", "helix_temp"},
                           {"bytes", 300},
                           {"files", 2},
                           {"available", true},
                           {"cleanable", true}},
                          {{"name", "user_gcode"},
                           {"bytes", 5000},
                           {"files", 7},
                           {"available", true},
                           {"cleanable", true}},
                          {{"name", "timelapse"},
                           {"bytes", 0},
                           {"files", 0},
                           {"available", false},
                           {"cleanable", false}},
                          {{"name", "from_a_newer_plugin"}, {"bytes", 9}, {"available", true}},
                      })},
    };
    const auto report = parse_storage_result(result);
    REQUIRE(report.has_value());
    CHECK(report->total == 1000 * kMb);
    CHECK(report->free == 400 * kMb);

    const ConsumerUsage& temp = report->consumers[consumer_at("helix_temp")];
    CHECK(temp.bytes == 300);
    CHECK(temp.files == 2);
    CHECK(temp.available);
    CHECK(temp.cleanable);

    // The app never offers to clean the user's own files, whatever a reply says.
    CHECK_FALSE(report->consumers[consumer_at("user_gcode")].cleanable);
    CHECK(report->consumers[consumer_at("user_gcode")].bytes == 5000);
    CHECK_FALSE(report->consumers[consumer_at("timelapse")].available);
    CHECK_FALSE(report->consumers[consumer_at("plr")].available);
}

TEST_CASE("A reply that is not a storage report is refused", "[plugin_storage]") {
    CHECK_FALSE(parse_storage_result(json::object()).has_value());
    CHECK_FALSE(parse_storage_result(json{{"consumers", "nope"}}).has_value());
    CHECK_FALSE(parse_storage_result(json::array()).has_value());
    const auto no_volume = parse_storage_result(json{{"consumers", json::array()}});
    REQUIRE(no_volume.has_value());
    CHECK_FALSE(no_volume->total.has_value());
}

// File-API fallback
TEST_CASE("The fallback sorts gcodes files into the plugin's consumers", "[plugin_storage]") {
    gcode::set_plugin_link_dir("");
    CHECK(classify_gcodes_path(".helix_temp/x.gcode") == consumer_at("helix_temp"));
    CHECK(classify_gcodes_path("helix_staging/x.gcode") == consumer_at("helix_temp"));
    CHECK(classify_gcodes_path(".helix_print/full/sub/x.gcode") == consumer_at("helix_temp"));
    CHECK(classify_gcodes_path("helix_links/full/x.gcode") == consumer_at("user_gcode"));
    gcode::set_plugin_link_dir("helix_links");
    CHECK(classify_gcodes_path("helix_links/full/x.gcode") == consumer_at("helix_temp"));
    gcode::set_plugin_link_dir("");
    CHECK(classify_gcodes_path(".helix_index/sub/x.gcode.layers.jsonl") ==
          consumer_at("analysis_sidecars"));
    CHECK(classify_gcodes_path(std::string(kPhotosDir) + "/00002A_end.jpg") ==
          consumer_at("photos"));
    CHECK(classify_gcodes_path(".thumbs/x-32x32.png") == consumer_at("thumbnails"));
    CHECK(classify_gcodes_path("deep/er/.thumbs/x-300x300.png") == consumer_at("thumbnails"));
    CHECK(classify_gcodes_path("deep/.thumbsnot/x.png") == consumer_at("user_gcode"));
    CHECK(classify_gcodes_path("sub/.helix_temp/x.gcode") == consumer_at("user_gcode"));
    CHECK(classify_gcodes_path(".helix_temp") == consumer_at("user_gcode"));
    CHECK(classify_gcodes_path("x.thumbs") == consumer_at("user_gcode"));
    CHECK(classify_gcodes_path("benchy.gcode") == consumer_at("user_gcode"));
}

TEST_CASE("The fallback deletes only names its consumer owns, old enough", "[plugin_storage]") {
    const double now = 100000.0;
    const std::size_t timelapse = consumer_at("timelapse");
    CHECK_FALSE(fallback_removes(timelapse, {"benchy.mp4", 5, now - 10}, now, 60.0));
    CHECK(fallback_removes(timelapse, {"benchy.MP4", 5, 0.0}, now, 0.0));
    CHECK(fallback_removes(timelapse, {"benchy.jpg", 5, 0.0}, now, 0.0));
    CHECK_FALSE(fallback_removes(timelapse, {"stray.gcode", 5, 0.0}, now, 0.0));
    CHECK_FALSE(fallback_removes(timelapse, {"printer.cfg", 5, 0.0}, now, 0.0));
    CHECK_FALSE(
        fallback_removes(timelapse, {"rendering.mp4", 5, now - kFallbackMinAgeS + 1}, now, 0.0));
}

TEST_CASE("The app cleans nothing while the plugin refuses this printer's directories",
          "[plugin_storage]") {
    json unavailable = kReady;
    unavailable["available"] = false;
    unavailable["reason"] = "unsafe_root: /home/pi/printer_data/gcodes";
    CHECK_FALSE(fallback_may_clean(true, parse_plugin_features(status_with(unavailable))));
    CHECK(fallback_may_clean(false, parse_plugin_features(status_with(unavailable))));
    CHECK(fallback_may_clean(true, PluginFeatureMap{}));
    CHECK(fallback_may_clean(true, parse_plugin_features(status_with(kReady))));
}

TEST_CASE("Timelapse is cleaned only from a root of its own", "[plugin_storage]") {
    const auto roots = [](const char* timelapse) {
        json r = json::array({{{"name", "gcodes"}, {"path", "/home/pi/printer_data/gcodes"}},
                              {{"name", "config"}, {"path", "/home/pi/printer_data/config/"}}});
        if (timelapse != nullptr) {
            r.push_back({{"name", "timelapse"}, {"path", timelapse}});
        }
        return r;
    };
    CHECK(timelapse_root_safe(roots("/home/pi/timelapse")));
    CHECK(timelapse_root_safe(roots("/home/pi/printer_data/gcodes/timelapse")));
    CHECK(timelapse_root_safe(roots("/home/pi/printer_data/gcodesx")));
    CHECK_FALSE(timelapse_root_safe(roots("/home/pi/printer_data/gcodes")));
    CHECK_FALSE(timelapse_root_safe(roots("/home/pi/printer_data/gcodes/")));
    CHECK_FALSE(timelapse_root_safe(roots("/home/pi/printer_data/config")));
    CHECK_FALSE(timelapse_root_safe(roots("/home/pi/printer_data")));
    CHECK_FALSE(timelapse_root_safe(roots("/home/pi")));
    CHECK_FALSE(timelapse_root_safe(roots("/")));
    CHECK_FALSE(timelapse_root_safe(roots(nullptr)));
    CHECK_FALSE(timelapse_root_safe(json::object()));
    CHECK_FALSE(timelapse_root_safe(
        json::array({{{"name", "timelapse"}, {"path", "/home/pi/timelapse"}}})));
}

TEST_CASE("A cleanup says what it freed and what failed", "[plugin_storage]") {
    CHECK(cleanup_message({100, 0, false}) == CleanupMessage::Freed);
    CHECK(cleanup_message({100, 2, false}) == CleanupMessage::FreedPartly);
    CHECK(cleanup_message({0, 2, false}) == CleanupMessage::NothingFreed);
    CHECK(cleanup_message({0, 0, true}) == CleanupMessage::NothingFreed);
    CHECK(cleanup_message({0, 0, false}) == CleanupMessage::NothingToFree);
}

TEST_CASE("Low storage is announced once per level", "[plugin_storage]") {
    constexpr auto Ok = SpaceLevel::Ok, Low = SpaceLevel::Low, Full = SpaceLevel::Critical;
    constexpr int kAuto = kLowSpaceAutomatic;
    struct Row {
        int64_t free_mb; // negative: unreadable
        uint64_t total_mb;
        int setting;
        SpaceLevel before;
        bool printing;
        SpaceLevel announce, after;
    };
    for (const Row& r : std::initializer_list<Row>{
             {500, 8000, kAuto, Ok, false, Ok, Ok},       {499, 8000, kAuto, Ok, false, Low, Low},
             {205, 2048, kAuto, Ok, false, Ok, Ok},       {204, 2048, kAuto, Ok, false, Low, Low},
             {249, 8000, 250, Ok, false, Low, Low},       {5000, 30000, 5120, Ok, false, Low, Low},
             {400, 8000, kAuto, Low, false, Ok, Low},     {99, 8000, kAuto, Low, false, Full, Full},
             {99, 8000, kAuto, Full, false, Ok, Full},    {549, 8000, kAuto, Low, false, Ok, Low},
             {550, 8000, kAuto, Low, false, Ok, Ok},      {109, 8000, kAuto, Full, false, Ok, Full},
             {110, 8000, kAuto, Full, false, Ok, Low},    {400, 8000, kAuto, Ok, true, Ok, Ok},
             {50, 8000, kAuto, Low, true, Ok, Low},       {-1, 8000, kAuto, Low, false, Ok, Low},
             {50, 8000, kLowSpaceOff, Ok, false, Ok, Ok}, {101, 600, kAuto, Ok, false, Ok, Ok},
             {99, 600, kAuto, Ok, false, Full, Full},
         }) {
        CAPTURE(r.free_mb, r.total_mb, r.setting, static_cast<int>(r.before), r.printing);
        std::optional<uint64_t> free;
        if (r.free_mb >= 0)
            free = static_cast<uint64_t>(r.free_mb) * kMb;
        const SpaceNotice got =
            judge_free_space(free, r.total_mb * kMb, r.setting, r.before, r.printing);
        CHECK(got.announce == r.announce);
        CHECK(got.announced == r.after);
    }
}

// The service

namespace {

/// The first call to @p method still waiting for its reply, removed.
test::FakeMoonrakerClient::RpcCall take_call(test::FakeMoonrakerClient& client,
                                             const std::string& method) {
    for (auto it = client.rpc_calls.begin(); it != client.rpc_calls.end(); ++it) {
        if (it->method == method) {
            auto call = *it;
            client.rpc_calls.erase(it);
            return call;
        }
    }
    FAIL("no " << method << " call");
    return {};
}

json listing(json files, json dirs = json::array()) {
    return json{{"result", {{"files", std::move(files)}, {"dirs", std::move(dirs)}}}};
}

/// Answer the fallback's server.files.roots with the timelapse root at @p path.
void answer_roots(test::FakeMoonrakerClient& client, const char* path) {
    take_call(client, "server.files.roots")
        .success_cb(json{{"result", json::array({{{"name", "gcodes"}, {"path", "/pd/gcodes"}},
                                                 {{"name", "config"}, {"path", "/pd/config"}},
                                                 {{"name", "timelapse"}, {"path", path}}})}});
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "The fallback lists the known roots and sums them",
                 "[plugin_storage]") {
    test::FakeMoonrakerClient client;
    StorageReportService service(&client);
    std::optional<StorageReport> got;
    std::optional<ReportSource> from;
    service.fetch(ReportSource::FileApi, true, [&](ReportSource s, std::optional<StorageReport> r) {
        from = s;
        got = r;
    });
    const auto pump = [] { helix::ui::UpdateQueue::instance().drain(); };
    answer_roots(client, "/home/pi/timelapse");

    // gcodes root: one file, two folders; the volume rides along.
    auto root = take_call(client, "server.files.get_directory");
    CHECK(root.params == json{{"path", "gcodes"}});
    json root_reply = listing(json::array({{{"filename", "benchy.gcode"}, {"size", 1000}}}),
                              json::array({{{"dirname", ".helix_temp"}}, {{"dirname", "sub"}}}));
    root_reply["result"]["disk_usage"] = {{"total", 9000}, {"free", 4000}};
    root.success_cb(root_reply);
    pump();

    auto timelapse = take_call(client, "server.files.get_directory");
    CHECK(timelapse.params == json{{"path", "timelapse"}});
    timelapse.error_cb(MoonrakerError::unknown("Not Found", "server.files.get_directory"));
    pump();

    auto logs = take_call(client, "server.files.get_directory");
    CHECK(logs.params == json{{"path", "logs"}});
    logs.success_cb(listing(json::array({{{"filename", "klippy.log"}, {"size", 50}},
                                         {{"filename", "klippy.log.1"}, {"size", 5}}})));
    pump();

    auto temp = take_call(client, "server.files.get_directory");
    CHECK(temp.params == json{{"path", "gcodes/.helix_temp"}});
    temp.success_cb(listing(json::array({{{"filename", "mod.gcode"}, {"size", 300}}})));
    pump();

    auto sub = take_call(client, "server.files.get_directory");
    CHECK(sub.params == json{{"path", "gcodes/sub"}});
    sub.success_cb(listing(json::array({{{"filename", "part.gcode"}, {"size", 20}}}),
                           json::array({{{"dirname", ".thumbs"}}})));
    pump();

    auto thumbs = take_call(client, "server.files.get_directory");
    CHECK(thumbs.params == json{{"path", "gcodes/sub/.thumbs"}});
    thumbs.success_cb(listing(json::array({{{"filename", "part-32x32.png"}, {"size", 2}}})));
    pump();

    REQUIRE(got.has_value());
    CHECK(from == ReportSource::FileApi);
    CHECK(got->free == 4000u);
    CHECK(got->total == 9000u);
    CHECK(got->consumers[consumer_at("user_gcode")].bytes == 1020);
    CHECK(got->consumers[consumer_at("user_gcode")].files == 2);
    CHECK(got->consumers[consumer_at("helix_temp")].bytes == 300);
    CHECK_FALSE(got->consumers[consumer_at("helix_temp")].cleanable);
    CHECK_FALSE(got->consumers[consumer_at("logs")].cleanable);
    CHECK(got->consumers[consumer_at("thumbnails")].bytes == 2);
    CHECK(got->consumers[consumer_at("logs")].bytes == 55);
    CHECK_FALSE(got->consumers[consumer_at("timelapse")].available);
    CHECK_FALSE(got->consumers[consumer_at("3mf_outputs")].available);
    CHECK_FALSE(got->consumers[consumer_at("plr")].available);
    CHECK_FALSE(got->partial);
}

namespace {

/// A FileApi fetch whose timelapse root is at @p timelapse_path and holds
/// @p files; gcodes and logs are empty.
std::optional<StorageReport> fallback_fetch(test::FakeMoonrakerClient& client,
                                            StorageReportService& service, bool may_clean,
                                            const char* timelapse_path, json files) {
    std::optional<StorageReport> got;
    service.fetch(ReportSource::FileApi, may_clean,
                  [&](ReportSource, std::optional<StorageReport> r) { got = r; });
    if (may_clean) {
        answer_roots(client, timelapse_path);
    }
    take_call(client, "server.files.get_directory").success_cb(listing(json::array()));
    helix::ui::UpdateQueue::instance().drain();
    take_call(client, "server.files.get_directory").success_cb(listing(std::move(files)));
    helix::ui::UpdateQueue::instance().drain();
    take_call(client, "server.files.get_directory").success_cb(listing(json::array()));
    helix::ui::UpdateQueue::instance().drain();
    return got;
}

const json kOldVideos = json::array({{{"filename", "benchy.mp4"}, {"size", 5}}});

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "The fallback cleanup deletes only old timelapse renders",
                 "[plugin_storage]") {
    const bool fails = GENERATE(false, true);
    CAPTURE(fails);
    test::FakeMoonrakerClient client;
    StorageReportService service(&client);
    const auto got = fallback_fetch(client, service, true, "/home/pi/timelapse", kOldVideos);
    REQUIRE(got.has_value());
    CHECK(got->consumers[consumer_at("timelapse")].cleanable);
    std::optional<CleanupOutcome> outcome;
    service.cleanup(ReportSource::FileApi, consumer_at("timelapse"),
                    [&](const CleanupOutcome& o) { outcome = o; });
    auto del = take_call(client, "server.files.delete_file");
    CHECK(del.params == json{{"path", "timelapse/benchy.mp4"}});
    CHECK(del.timeout_ms == kCleanupRpcTimeoutMs);
    if (fails)
        del.error_cb(MoonrakerError::unknown("Method Not Allowed", "server.files.delete_file"));
    else
        del.success_cb(json{{"result", json::object()}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(client.rpc_calls.empty());
    REQUIRE(outcome.has_value());
    CHECK(outcome->freed == (fails ? 0u : 5u));
    CHECK(outcome->errors == (fails ? 1u : 0u));
    CHECK(cleanup_message(*outcome) ==
          (fails ? CleanupMessage::NothingFreed : CleanupMessage::Freed));
}

TEST_CASE_METHOD(LVGLTestFixture, "Without the plugin print copies and old logs are never deleted",
                 "[plugin_storage]") {
    // Each consumer with one file of its own for the fetch to find.
    const bool logs = GENERATE(false, true);
    CAPTURE(logs);
    test::FakeMoonrakerClient client;
    StorageReportService service(&client);
    const auto pump = [] { helix::ui::UpdateQueue::instance().drain(); };
    const auto reply = [&](json files, json dirs) {
        take_call(client, "server.files.get_directory")
            .success_cb(listing(std::move(files), std::move(dirs)));
        pump();
    };
    const auto one_file = [](const char* name) {
        return json::array({{{"filename", name}, {"size", 9}}});
    };
    service.fetch(ReportSource::FileApi, true, [](ReportSource, std::optional<StorageReport>) {});
    answer_roots(client, "/home/pi/timelapse");
    reply(json::array(),
          logs ? json::array() : json::array({{{"dirname", ".helix_temp"}}}));      // gcodes
    reply(json::array(), json::array());                                            // timelapse
    reply(logs ? one_file("klippy.log.2024-01-01") : json::array(), json::array()); // logs
    if (!logs)
        reply(one_file("mod.gcode"), json::array());

    std::optional<CleanupOutcome> outcome;
    service.cleanup(ReportSource::FileApi, consumer_at(logs ? "logs" : "helix_temp"),
                    [&](const CleanupOutcome& o) { outcome = o; });
    pump();
    CHECK(client.rpc_calls.empty());
    REQUIRE(outcome.has_value());
    CHECK(outcome->refused);
}

TEST_CASE_METHOD(LVGLTestFixture, "The plugin path asks the plugin and cleans through it",
                 "[plugin_storage]") {
    test::FakeMoonrakerClient client;
    StorageReportService service(&client);
    const auto pump = [] { helix::ui::UpdateQueue::instance().drain(); };

    service.cleanup(ReportSource::Plugin, consumer_at("user_gcode"),
                    [](const CleanupOutcome& o) { CHECK(o.refused); });
    CHECK(client.rpc_calls.empty());

    std::optional<CleanupOutcome> outcome;
    service.cleanup(ReportSource::Plugin, consumer_at("timelapse"),
                    [&](const CleanupOutcome& o) { outcome = o; });
    auto call = take_call(client, "server.helix.storage_cleanup");
    CHECK(call.params == json{{"consumer", "timelapse"}, {"older_than", 0}});
    // A reply that never comes ends in the tracker's timeout, which clears the page.
    CHECK(call.timeout_ms == kCleanupRpcTimeoutMs);
    call.success_cb(json{{"result", {{"freed", 77}, {"errors", 3}}}});
    pump();
    REQUIRE(outcome.has_value());
    CHECK(outcome->freed == 77u);
    CHECK(outcome->errors == 3u);

    service.cleanup(ReportSource::Plugin, consumer_at("logs"),
                    [&](const CleanupOutcome& o) { outcome = o; });
    take_call(client, "server.helix.storage_cleanup")
        .error_cb(MoonrakerError::unknown("unsafe logs root", "server.helix.storage_cleanup"));
    pump();
    CHECK(outcome->refused);
}

TEST_CASE_METHOD(LVGLTestFixture, "A page refresh does not cancel a cleanup in flight",
                 "[plugin_storage]") {
    test::FakeMoonrakerClient client;
    StorageReportService service(&client);
    std::optional<CleanupOutcome> outcome;
    service.cleanup(ReportSource::Plugin, consumer_at("timelapse"),
                    [&](const CleanupOutcome& o) { outcome = o; });
    auto call = take_call(client, "server.helix.storage_cleanup");
    service.fetch(ReportSource::Plugin, true, [](ReportSource, std::optional<StorageReport>) {});
    call.success_cb(json{{"result", {{"freed", 5}}}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(outcome.has_value());
    CHECK(outcome->freed == 5u);
}

TEST_CASE_METHOD(LVGLTestFixture, "An upload check falls back to the root for a new directory",
                 "[plugin_storage]") {
    test::FakeMoonrakerClient client;
    AsyncLifetimeGuard guard;
    std::optional<UploadSpace> verdict;
    check_upload_space(&client, "usb_prints", 50, guard.token(),
                       [&](UploadSpace s) { verdict = s; });
    take_call(client, "server.files.get_directory")
        .error_cb(MoonrakerError::unknown("Not Found", "server.files.get_directory"));
    helix::ui::UpdateQueue::instance().drain();
    auto root = take_call(client, "server.files.get_directory");
    CHECK(root.params == json{{"path", "gcodes"}});
    json reply = listing(json::array());
    reply["result"]["disk_usage"] = {{"total", 10 * kFreeSpaceFloorBytes},
                                     {"free", 5 * kFreeSpaceFloorBytes}};
    root.success_cb(reply);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(verdict == UploadSpace::Ok);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "The fallback never cleans a timelapse root that is not its own, or when refused",
                 "[plugin_storage]") {
    const json gcodes_files = json::array(
        {{{"filename", "benchy.gcode"}, {"size", 9}}, {{"filename", "benchy.png"}, {"size", 1}}});
    struct Row {
        const char* what;
        bool may_clean; // false: the plugin refused, and no roots are read
        const char* path;
        json files;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"the root is gcodes", true, "/pd/gcodes", kOldVideos},
        // Two different strings for one directory: only its contents give it away.
        {"gcodes under another spelling", true, "/home/pi/pd-link/gcodes", gcodes_files},
        {"the plugin refused", false, "/home/pi/timelapse", kOldVideos},
    }));
    CAPTURE(row.what);
    test::FakeMoonrakerClient client;
    StorageReportService service(&client);
    const auto got = fallback_fetch(client, service, row.may_clean, row.path, row.files);
    REQUIRE(got.has_value());
    CHECK(got->consumers[consumer_at("timelapse")].available);
    for (std::size_t i = 0; i < kConsumerCount; ++i) {
        CAPTURE(kConsumers[i].key);
        CHECK_FALSE(got->consumers[i].cleanable);
    }
    std::optional<CleanupOutcome> outcome;
    service.cleanup(ReportSource::FileApi, consumer_at("timelapse"),
                    [&](const CleanupOutcome& o) { outcome = o; });
    CHECK(client.rpc_calls.empty());
    REQUIRE(outcome.has_value());
    CHECK(outcome->refused);
}
