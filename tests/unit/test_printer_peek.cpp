// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// PrinterPeek against a recording client: how a dashboard printer's reach, job and
// camera follow what its watch connection reports.

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "printer_peek.h"

#include <ctime>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ConnectionState;
using helix::PeerTarget;
using helix::PrinterPeek;
using helix::PrintJobState;
using helix::dashboard::Reach;
using helix::test::FakeMoonrakerClient;
using nlohmann::json;

namespace {

constexpr const char* kSubscribe = "printer.objects.subscribe";

struct PeekRig {
    FakeMoonrakerClient* client = nullptr;
    std::unique_ptr<PrinterPeek> peek;
    int changes = 0;

    PeekRig() {
        auto owned = std::make_unique<FakeMoonrakerClient>();
        client = owned.get();
        peek = std::make_unique<PrinterPeek>(
            PeerTarget{"voron", "ws://10.0.0.5:7125/websocket", "http://10.0.0.5:7125"},
            std::move(owned), [this]() { ++changes; });
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Connect and answer the subscription with @p status.
    void come_online(const json& status) {
        peek->start(0);
        REQUIRE(client->fire_connected());
        drain();
        REQUIRE(client->reply_to_last(kSubscribe, json{{"result", {{"status", status}}}}));
        drain();
    }

    void push(const json& objects) {
        REQUIRE(client->fire_notification(
            "notify_status_update",
            json{{"method", "notify_status_update"}, {"params", json::array({objects, 1.0})}}));
        drain();
    }
};

json ready() {
    return json{{"webhooks", {{"state", "ready"}}}};
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "PrinterPeek is online once its subscription answers",
                 "[printer-peek]") {
    PeekRig rig;
    CHECK(rig.peek->status().reach == Reach::Connecting);
    json status = ready();
    status["print_stats"] = {
        {"state", "printing"}, {"filename", "a.gcode"}, {"print_duration", 60}};
    status["virtual_sdcard"] = {{"progress", 0.5}};
    rig.come_online(status);

    CHECK(rig.peek->status().reach == Reach::Online);
    CHECK(rig.peek->status().job == PrintJobState::PRINTING);
    CHECK(rig.changes > 0);
    // A running job's slicer estimate is asked for, and gives a time left.
    const auto* metadata = rig.client->last_rpc("server.files.metadata");
    REQUIRE(metadata != nullptr);
    CHECK(metadata->params.value("filename", "") == "a.gcode");
    REQUIRE(rig.client->reply_to_last("server.files.metadata",
                                      json{{"result", {{"estimated_time", 200.0}}}}));
    rig.drain();
    CHECK(rig.peek->time_left_s() > 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "PrinterPeek asks for a job's estimate again after a failure",
                 "[printer-peek]") {
    PeekRig rig;
    json status = ready();
    status["print_stats"] = {{"state", "printing"}, {"filename", "a.gcode"}};
    rig.come_online(status);
    REQUIRE(rig.client->fail_last("server.files.metadata", MoonrakerError{}));
    rig.drain();
    rig.push(json{{"print_stats", {{"print_duration", 30}}}});
    CHECK(rig.client->rpc_count("server.files.metadata") == 1);
    rig.peek->poll(PrinterPeek::kMetadataRetryMs);
    rig.push(json{{"print_stats", {{"print_duration", 31}}}});
    CHECK(rig.client->rpc_count("server.files.metadata") == 2);
}

TEST_CASE_METHOD(LVGLTestFixture, "PrinterPeek gives a printer the grace period to answer",
                 "[printer-peek]") {
    PeekRig rig;
    rig.client->connection_state = ConnectionState::CONNECTING;
    rig.peek->start(1000);
    CHECK_FALSE(rig.peek->poll(1000 + PrinterPeek::kConnectGraceMs - 1));
    CHECK(rig.peek->status().reach == Reach::Connecting);
    CHECK(rig.peek->poll(1000 + PrinterPeek::kConnectGraceMs));
    CHECK(rig.peek->status().reach == Reach::Offline);
}

TEST_CASE_METHOD(LVGLTestFixture, "PrinterPeek shows a dropped connection as offline",
                 "[printer-peek]") {
    SECTION("the client reports it reconnecting") {
        PeekRig rig;
        rig.come_online(ready());
        rig.client->connection_state = ConnectionState::RECONNECTING;
        CHECK(rig.peek->poll(5000));
        CHECK(rig.peek->status().reach == Reach::Offline);
    }
    SECTION("the socket closes") {
        PeekRig rig;
        rig.come_online(ready());
        rig.client->connection_state = ConnectionState::RECONNECTING;
        REQUIRE(rig.client->fire_disconnected());
        rig.drain();
        CHECK(rig.peek->status().reach == Reach::Offline);
    }
    SECTION("no client at all") {
        PrinterPeek peek(PeerTarget{"gone", "", ""}, nullptr, nullptr);
        peek.start(0);
        CHECK(peek.status().reach == Reach::Offline);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "PrinterPeek reads a Klipper restart as not ready, not offline",
                 "[printer-peek]") {
    PeekRig rig;
    rig.come_online(ready());
    // Moonraker still answers: only Klipper went away.
    rig.client->connection_state = ConnectionState::CONNECTED;
    REQUIRE(rig.client->fire_disconnected());
    rig.drain();
    CHECK(rig.peek->status().reach == Reach::Online);
    CHECK(rig.peek->status().klippy_state != "ready");
    rig.peek->poll(PrinterPeek::kResubscribeMs);
    CHECK(rig.client->rpc_count(kSubscribe) == 2);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PrinterPeek forgets a ready Klipper when a reconnect's subscribe fails",
                 "[printer-peek]") {
    PeekRig rig;
    rig.come_online(ready());
    REQUIRE(rig.client->fire_connected());
    rig.drain();
    REQUIRE(rig.client->fail_last(kSubscribe, MoonrakerError{}));
    rig.drain();
    CHECK(rig.peek->status().klippy_state != "ready");
    rig.peek->poll(PrinterPeek::kResubscribeMs);
    CHECK(rig.client->rpc_count(kSubscribe) == 3);
}

TEST_CASE_METHOD(LVGLTestFixture, "PrinterPeek asks again until Klipper is ready",
                 "[printer-peek]") {
    PeekRig rig;
    rig.peek->start(0);
    REQUIRE(rig.client->fire_connected());
    rig.drain();
    REQUIRE(rig.client->fail_last(kSubscribe, MoonrakerError{}));
    rig.drain();
    CHECK(rig.peek->status().reach == Reach::Online);
    CHECK(rig.peek->status().klippy_state != "ready");

    rig.peek->poll(PrinterPeek::kResubscribeMs - 1);
    CHECK(rig.client->rpc_count(kSubscribe) == 1);
    rig.peek->poll(PrinterPeek::kResubscribeMs);
    REQUIRE(rig.client->rpc_count(kSubscribe) == 2);

    REQUIRE(rig.client->reply_to_last(kSubscribe, json{{"result", {{"status", ready()}}}}));
    rig.drain();
    rig.peek->poll(3 * PrinterPeek::kResubscribeMs);
    CHECK(rig.client->rpc_count(kSubscribe) == 2);

    // A restart drops the subscription: shutdown is asked about again.
    rig.push(json{{"webhooks", {{"state", "shutdown"}}}});
    rig.peek->poll(5 * PrinterPeek::kResubscribeMs);
    CHECK(rig.client->rpc_count(kSubscribe) == 3);
}

TEST_CASE_METHOD(LVGLTestFixture, "PrinterPeek learns when the last job ended", "[printer-peek]") {
    SECTION("seen ending: now") {
        PeekRig rig;
        json status = ready();
        status["print_stats"] = {{"state", "printing"}, {"filename", "a.gcode"}};
        rig.come_online(status);
        const double before = static_cast<double>(std::time(nullptr));
        rig.push(json{{"print_stats", {{"state", "complete"}}}});
        CHECK(rig.peek->status().job_end_time >= before);
        CHECK(rig.client->rpc_count("server.history.list") == 0);
    }
    SECTION("already over on connect: the history says") {
        PeekRig rig;
        json status = ready();
        status["print_stats"] = {{"state", "complete"}, {"filename", "a.gcode"}};
        rig.come_online(status);
        REQUIRE(rig.client->reply_to_last(
            "server.history.list",
            json{{"result", {{"jobs", json::array({{{"end_time", 1234.5}}})}}}}));
        rig.drain();
        CHECK(rig.peek->status().job_end_time == 1234.5);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "PrinterPeek picks a camera with absolute URLs",
                 "[printer-peek]") {
    PeekRig rig;
    rig.come_online(ready());
    REQUIRE(rig.client->reply_to_last(
        "server.webcams.list",
        json{{"result",
              {{"webcams", json::array({{{"name", "cam"},
                                         {"enabled", true},
                                         {"service", "mjpegstreamer"},
                                         {"stream_url", "/webcam/?action=stream"},
                                         {"snapshot_url", "/webcam/?action=snapshot"}}})}}}}));
    rig.drain();
    REQUIRE(rig.peek->camera().has_value());
    CHECK(rig.peek->camera()->stream_url == "http://10.0.0.5/webcam/?action=stream");
    CHECK(rig.peek->camera()->snapshot_url == "http://10.0.0.5/webcam/?action=snapshot");
}
