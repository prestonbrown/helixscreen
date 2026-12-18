// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The discovery subscription snapshot is replayed at the end of discovery, after
// live frames that arrived while discovery ran. Consumers apply frames in the order
// they are dispatched, so the state they end on is every dispatched frame overlaid
// in order; these cases check that state, not the frames themselves.

#include "../../include/moonraker_client.h"
#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "status_snapshot_freshness.h"
#include "test_helpers/mock_client_subclass.h"

#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

/// Every notify_status_update a client dispatches, overlaid the way the status
/// consumers apply them: each frame replaces the top-level fields it names.
struct AppliedState {
    std::mutex mutex;
    json state = json::object();

    void apply(const json& notification) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!notification.contains("method") || notification["method"] != "notify_status_update")
            return;
        const json& status = notification["params"][0];
        for (auto obj = status.begin(); obj != status.end(); ++obj) {
            if (!obj.value().is_object())
                continue;
            for (auto field = obj.value().begin(); field != obj.value().end(); ++field) {
                state[obj.key()][field.key()] = field.value();
            }
        }
    }
};

json live_frame(const json& status) {
    return json{{"jsonrpc", "2.0"},
                {"method", "notify_status_update"},
                {"params", json::array({status, 1234.5})}};
}

/// The previous job, finished, as the subscribe response reports it.
json finished_job_snapshot() {
    return json{{"print_stats",
                 {{"state", "complete"},
                  {"filename", "previous.gcode"},
                  {"print_duration", 8524.9},
                  {"filament_used", 6478.1}}},
                {"toolhead", {{"homed_axes", "xyz"}}}};
}

/// The next job starting, as the live delta reports it.
json new_job_delta() {
    return json{{"print_stats",
                 {{"state", "printing"}, {"filename", "next.gcode"}, {"print_duration", 0.0}}}};
}

/// Runs the real discovery sequence over the mock transport (the mock's own
/// discover_printer never subscribes).
class DiscoveringClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    bool discover_real() {
        bool done = false;
        MoonrakerClient::discover_printer([&done]() { done = true; }, [](const std::string&) {});
        helix::ui::UpdateQueue::instance().drain();
        return done;
    }
};

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "a print that starts during discovery stays printing after the snapshot replay",
                 "[moonraker][snapshot_replay]") {
    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();
    MoonrakerClient client(loop_thread->loop());
    MoonrakerClientTestAccess::install_ws_callbacks(client);
    REQUIRE(client.onmessage != nullptr);

    auto applied = std::make_shared<AppliedState>();
    client.register_notify_update([applied](const json& n) { applied->apply(n); });

    // Subscribe response lands, the printer starts the next job, then discovery
    // replays the response it captured.
    const uint64_t generation = client.note_status_snapshot_taken();
    client.onmessage(live_frame(new_job_delta()).dump());
    client.replay_status_snapshot(finished_job_snapshot(), generation);

    CHECK(applied->state["print_stats"]["state"] == "printing");
    CHECK(applied->state["print_stats"]["filename"] == "next.gcode");
    CHECK(applied->state["print_stats"]["print_duration"] == 0.0);
    // Fields no live frame wrote still come from the snapshot.
    CHECK(applied->state["print_stats"]["filament_used"] == 6478.1);
    CHECK(applied->state["toolhead"]["homed_axes"] == "xyz");

    loop_thread->stop();
    loop_thread->join();
}

TEST_CASE_METHOD(HelixTestFixture,
                 "a live frame arriving while the replay is delivered lands after it",
                 "[moonraker][snapshot_replay]") {
    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();
    MoonrakerClient client(loop_thread->loop());
    MoonrakerClientTestAccess::install_ws_callbacks(client);

    auto applied = std::make_shared<AppliedState>();
    std::future<void> websocket;
    // The replay's own delivery is where a frame from the WebSocket thread would slip
    // in. It starts one there and gives it time to land before the replay does.
    client.register_notify_update([&, applied](const json& n) {
        if (n.contains(kCachedSnapshotMarker) && !websocket.valid()) {
            websocket = std::async(std::launch::async, [&client]() {
                client.onmessage(live_frame(new_job_delta()).dump());
            });
            websocket.wait_for(std::chrono::milliseconds(200));
        }
        applied->apply(n);
    });

    const uint64_t generation = client.note_status_snapshot_taken();
    client.replay_status_snapshot(finished_job_snapshot(), generation);
    REQUIRE(websocket.valid());
    websocket.wait();

    CHECK(applied->state["print_stats"]["state"] == "printing");
    CHECK(applied->state["print_stats"]["filename"] == "next.gcode");

    loop_thread->stop();
    loop_thread->join();
}

TEST_CASE("a new snapshot forgets the fields written before it", "[moonraker][snapshot_replay]") {
    StatusSnapshotFreshness freshness;
    freshness.start();
    freshness.note_live(new_job_delta());
    const uint64_t second = freshness.start();

    json delivered;
    freshness.deliver_replay(second, finished_job_snapshot(),
                             [&](const json& fresh) { delivered = fresh; });

    CHECK(delivered == finished_job_snapshot());
}

TEST_CASE("a superseded snapshot's replay is dropped and leaves the current one's record",
          "[moonraker][snapshot_replay]") {
    StatusSnapshotFreshness freshness;
    const uint64_t first = freshness.start();
    const uint64_t second = freshness.start();
    freshness.note_live(new_job_delta());

    int deliveries = 0;
    freshness.deliver_replay(first, finished_job_snapshot(), [&](const json&) { ++deliveries; });
    CHECK(deliveries == 0);

    json delivered;
    freshness.deliver_replay(second, finished_job_snapshot(), [&](const json& fresh) {
        ++deliveries;
        delivered = fresh;
    });
    REQUIRE(deliveries == 1);
    CHECK_FALSE(delivered["print_stats"].contains("state"));
    CHECK(delivered["print_stats"]["filament_used"] == 6478.1);
}

TEST_CASE("the discovery sequence marks its subscribe response as the snapshot",
          "[moonraker][snapshot_replay]") {
    LVGLTestFixture fixture;
    helix::testing::ShutdownFirst<DiscoveringClient> client(
        MoonrakerClientMock::PrinterType::VORON_24);
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);

    auto captured = std::make_shared<json>();
    uint64_t generation = 0;
    client.set_on_discovery_complete(
        [&, captured](const PrinterDiscovery&, const json& status, uint64_t status_generation) {
            *captured = status;
            generation = status_generation;
        });
    REQUIRE(client.discover_real());
    REQUIRE(generation != 0);
    REQUIRE(captured->contains("print_stats"));
    REQUIRE((*captured)["print_stats"].value("state", "") != "printing");

    auto applied = std::make_shared<AppliedState>();
    client.register_notify_update([applied](const json& n) { applied->apply(n); });

    // A live frame after the subscribe response, then the replay discovery queues.
    client.dispatch_status_update(json{{"print_stats", {{"state", "printing"}}}});
    client.replay_status_snapshot(*captured, generation);

    CHECK(applied->state["print_stats"]["state"] == "printing");
}

TEST_CASE("a snapshot is replayed once", "[moonraker][snapshot_replay]") {
    StatusSnapshotFreshness freshness;
    const uint64_t generation = freshness.start();

    int deliveries = 0;
    freshness.deliver_replay(generation, finished_job_snapshot(),
                             [&](const json&) { ++deliveries; });
    REQUIRE(deliveries == 1);
    freshness.deliver_replay(generation, finished_job_snapshot(),
                             [&](const json&) { ++deliveries; });
    CHECK(deliveries == 1);
}

TEST_CASE("a snapshot no client generation tracks is replayed whole",
          "[moonraker][snapshot_replay]") {
    StatusSnapshotFreshness freshness;
    freshness.start();
    freshness.note_live(new_job_delta());

    json delivered;
    freshness.deliver_replay(0, finished_job_snapshot(),
                             [&](const json& fresh) { delivered = fresh; });
    CHECK(delivered == finished_job_snapshot());
}

TEST_CASE_METHOD(HelixTestFixture, "a closed connection stops recording for its replay",
                 "[moonraker][snapshot_replay]") {
    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();
    MoonrakerClient client(loop_thread->loop());
    MoonrakerClientTestAccess::install_ws_callbacks(client);

    auto applied = std::make_shared<AppliedState>();
    client.register_notify_update([applied](const json& n) { applied->apply(n); });

    const uint64_t generation = client.note_status_snapshot_taken();
    MoonrakerClientTestAccess::fire_ws_close(client);
    client.replay_status_snapshot(finished_job_snapshot(), generation);

    CHECK(applied->state.empty());

    loop_thread->stop();
    loop_thread->join();
}
