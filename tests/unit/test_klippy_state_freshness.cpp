// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_klippy_state_freshness.cpp
 * @brief Klippy state must not be overwritten by a stale webhooks snapshot.
 *
 * Klippy state is fed by two paths that are NOT ordered relative to each other:
 * live `notify_status_update` frames off the WebSocket, and the discovery
 * subscription response — captured on a background thread, carried through the
 * rest of discovery, then replayed through
 * `MoonrakerClient::dispatch_status_update()`. Without a freshness guard the
 * replay is last-write-wins, so a snapshot captured while Klipper was still READY
 * resurrects READY after a SHUTDOWN: nav buttons re-enable, the recovery dialog
 * auto-dismisses, and the gcode guards re-open against a dead printer.
 *
 * Two independent signals gate the write:
 *
 *  - Provenance, STATED not inferred. `dispatch_status_update(status, true)`
 *    stamps kCachedSnapshotMarker on the synthetic notification. A zero eventtime
 *    is NOT a usable proxy: MoonrakerClientMock drives its simulated shutdown and
 *    recovery through the very same untimestamped dispatch, and those are current
 *    truth for their session, not a replay.
 *  - Klipper's eventtime, for genuine out-of-order arrival between the two queues.
 *    It is monotonic-clock derived, so it survives a Klipper restart and only
 *    rewinds on a host reboot — which necessarily drops the WebSocket, hence
 *    reset_klippy_state_freshness() on disconnect.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "i_moonraker_client.h"
#include "klippy_frame_decoder.h"
#include "moonraker_client.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

nlohmann::json webhooks_status(const char* klippy_state, const char* message = nullptr) {
    nlohmann::json webhooks = {{"state", klippy_state}};
    if (message) {
        webhooks["state_message"] = message;
    }
    return nlohmann::json{{"webhooks", webhooks}};
}

/// What MoonrakerManager's drain does with a frame it queued during @p epoch.
void apply_notification(PrinterState& state, const nlohmann::json& notification, uint64_t epoch) {
    if (auto frame = parse_status_notification(notification)) {
        state.update_from_status(*frame->status, frame->eventtime, frame->from_cached_snapshot,
                                 epoch);
    }
}

void apply_notification(PrinterState& state, const nlohmann::json& notification) {
    apply_notification(state, notification, state.network_state().klippy_epoch());
}

class KlippyFreshnessFixture : public LVGLTestFixture {
  public:
    KlippyFreshnessFixture() {
        state.init_subjects(false);
        // Wire the client's fan-out to PrinterState the way MoonrakerManager does,
        // so the cached-snapshot marker is exercised end to end rather than faked.
        client.register_notify_update(
            [this](const nlohmann::json& n) { apply_notification(state, n); });
    }

    ~KlippyFreshnessFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// A live Klipper frame: real eventtime, no replay marker.
    void live(const char* klippy_state, double eventtime, const char* message = nullptr) {
        nlohmann::json notification = {
            {"method", "notify_status_update"},
            {"params", nlohmann::json::array({webhooks_status(klippy_state, message), eventtime})}};
        apply_notification(state, notification);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// The discovery subscription snapshot, replayed at the end of discovery.
    void replay(const char* klippy_state, const char* message = nullptr) {
        client.dispatch_status_update(webhooks_status(klippy_state, message),
                                      /*from_cached_snapshot=*/true);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// A synthetic-but-current dispatch — what MoonrakerClientMock does when it
    /// simulates a shutdown or a recovery. Untimestamped, but NOT a replay.
    void synthetic_live(const char* klippy_state, const char* message = nullptr) {
        client.dispatch_status_update(webhooks_status(klippy_state, message));
        helix::ui::UpdateQueue::instance().drain();
    }

    KlippyState klippy() {
        return static_cast<KlippyState>(
            lv_subject_get_int(state.network_state().get_klippy_state_subject()));
    }

    MoonrakerClient client;
    PrinterState state;
};

} // namespace

TEST_CASE_METHOD(KlippyFreshnessFixture,
                 "Klippy freshness: each report sequence settles on the newest truth",
                 "[core][klippy][freshness]") {
    enum class Via {
        Live,      ///< a Klipper frame: real eventtime, through the real envelope
        Replay,    ///< the discovery snapshot replayed at the end of discovery
        Synthetic, ///< an untimestamped but current dispatch, as the mock's shutdown is
        Direct,    ///< update_from_status(), without the envelope
        Cached,    ///< update_from_status() flagged as a cached snapshot
        SetSync,   ///< notify_klippy_*
        Reset      ///< the link dropped
    };
    struct Step {
        Via via;
        const char* word;
        double eventtime;
        const char* message;
        KlippyState after;
    };
    constexpr auto kSd = KlippyState::SHUTDOWN;
    constexpr auto kRd = KlippyState::READY;
    constexpr auto kEr = KlippyState::ERROR;
    const char* const timer = "MCU 'mcu' shutdown: Timer too close";
    const std::vector<std::vector<Step>> sequences = {
        {{Via::Live, "shutdown", 100, nullptr, kSd}, {Via::Replay, "ready", 0, nullptr, kSd}},
        {{Via::Live, "shutdown", 100, nullptr, kSd}, {Via::Live, "ready", 90, nullptr, kSd}},
        {{Via::Live, "shutdown", 100, nullptr, kSd}, {Via::Live, "ready", 110, nullptr, kRd}},
        // Cold start: the snapshot alone seeds.
        {{Via::Replay, "ready", 0, nullptr, kRd}},
        // A rebooted host restarts Klipper's clock below the old watermark.
        {{Via::Live, "shutdown", 100, nullptr, kSd},
         {Via::Replay, "ready", 0, nullptr, kSd},
         {Via::Reset, nullptr, 0, nullptr, kSd},
         {Via::Live, "ready", 3, nullptr, kRd}},
        // Klippy stayed up over a reconnect: the resubscribe snapshot is the only report.
        {{Via::Live, "shutdown", 100, nullptr, kSd},
         {Via::Replay, "ready", 0, nullptr, kSd},
         {Via::Reset, nullptr, 0, nullptr, kSd},
         {Via::Replay, "ready", 0, nullptr, kRd}},
        {{Via::Live, "shutdown", 100, timer, kSd}, {Via::Replay, "ready", 0, "", kSd}},
        {{Via::SetSync, nullptr, 0, nullptr, kEr}, {Via::Replay, "ready", 0, nullptr, kEr}},
        {{Via::Live, "ready", 100, nullptr, kRd},
         {Via::Synthetic, "shutdown", 0, "Mock shutdown", kSd},
         {Via::Synthetic, "ready", 0, nullptr, kRd}},
        {{Via::Direct, "shutdown", 100, nullptr, kSd},
         {Via::Cached, "ready", 0, nullptr, kSd},
         {Via::Direct, "ready", 90, nullptr, kSd},
         {Via::Direct, "ready", 101, nullptr, kRd}},
        // An unknown word changes nothing and does not move the watermark.
        {{Via::Live, "shutdown", 100, nullptr, kSd},
         {Via::Live, "wedged", 110, nullptr, kSd},
         {Via::Live, "ready", 120, nullptr, kRd}},
    };
    const size_t index = GENERATE_COPY(range(size_t{0}, sequences.size()));
    CAPTURE(index);
    REQUIRE(klippy() == kSd); // the subject's placeholder
    for (size_t i = 0; i < sequences[index].size(); ++i) {
        const Step& step = sequences[index][i];
        CAPTURE(i);
        switch (step.via) {
        case Via::Live:
            live(step.word, step.eventtime, step.message);
            break;
        case Via::Replay:
            replay(step.word, step.message);
            break;
        case Via::Synthetic:
            synthetic_live(step.word, step.message);
            break;
        case Via::Direct:
        case Via::Cached:
            state.update_from_status(webhooks_status(step.word), step.eventtime,
                                     step.via == Via::Cached);
            break;
        case Via::SetSync:
            state.set_klippy_state_sync(step.after);
            break;
        case Via::Reset:
            state.network_state().reset_klippy_state_freshness();
            helix::ui::UpdateQueue::instance().drain();
            break;
        }
        CHECK(klippy() == step.after);
        if (step.via == Via::Synthetic && step.message) {
            CHECK(state.network_state().get_klippy_state_message() == step.message);
        }
    }
    // A stale frame's message is as stale as its state.
    const Step& first = sequences[index].front();
    if (first.message == timer) {
        CHECK(state.network_state().get_klippy_state_message() == timer);
    }
}

TEST_CASE_METHOD(KlippyFreshnessFixture,
                 "Klippy freshness: a reconnect while the UI queue is frozen keeps the new "
                 "session's state",
                 "[core][klippy][freshness]") {
    live("ready", 100.0);
    REQUIRE(klippy() == KlippyState::READY);

    {
        helix::ui::UpdateQueue::ScopedFreeze freeze(helix::ui::UpdateQueue::instance());
        state.network_state().reset_klippy_state_freshness(); // the link drops
        live("shutdown", 5.0);                                // the next session's clock restarted
        CHECK(klippy() == KlippyState::SHUTDOWN);
    }
    helix::ui::UpdateQueue::instance().drain();

    replay("ready");
    CHECK(klippy() == KlippyState::SHUTDOWN);
}

TEST_CASE_METHOD(KlippyFreshnessFixture,
                 "Klippy freshness: notify_klippy_* outranks a snapshot already queued",
                 "[core][klippy][freshness]") {
    helix::ui::UpdateQueue::ScopedFreeze freeze(helix::ui::UpdateQueue::instance());
    state.set_klippy_state(KlippyState::SHUTDOWN); // WebSocket thread
    replay("ready");                               // drained before the UI queue
    CHECK(klippy() != KlippyState::READY);
}

// A frame queued before the link dropped is drained after the reset. Klipper's
// clock restarts on a host reboot, so its eventtime must not become the next
// session's watermark.

TEST_CASE("Klippy freshness: an auto-reconnect leaves a queued old frame behind",
          "[core][klippy][freshness]") {
    // libhv reconnects without connect(), so connection_generation() cannot
    // tell the sessions apart. The close handler's reset has to.
    LVGLTestFixture lvgl;
    PrinterState& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    MoonrakerClient client;
    const auto klippy = [&ps] {
        return static_cast<KlippyState>(
            lv_subject_get_int(ps.network_state().get_klippy_state_subject()));
    };

    apply_notification(ps, {{"method", "notify_status_update"},
                            {"params", nlohmann::json::array({webhooks_status("ready"), 100.0})}});
    const uint64_t old_epoch = ps.network_state().klippy_epoch();
    const nlohmann::json queued = {
        {"method", "notify_status_update"},
        {"params", nlohmann::json::array({webhooks_status("ready"), 150.0})}};

    const uint64_t generation = client.connection_generation();
    MoonrakerClientTestAccess::fire_ws_close(client);
    REQUIRE(client.connection_generation() == generation);

    apply_notification(ps, queued, old_epoch);
    apply_notification(ps, {{"method", "notify_status_update"},
                            {"params", nlohmann::json::array({webhooks_status("shutdown"), 5.0})}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(klippy() == KlippyState::SHUTDOWN);

    PrinterStateTestAccess::reset(ps);
}

// A status frame's fan-out runs observers synchronously. One that calls back into
// PrinterState must not wedge the frame that notified it.

TEST_CASE_METHOD(KlippyFreshnessFixture,
                 "Klippy freshness: an observer may call back into PrinterState mid-frame",
                 "[core][klippy][freshness]") {
    auto callback = [](lv_observer_t* observer, lv_subject_t*) {
        auto* self = static_cast<KlippyFreshnessFixture*>(lv_observer_get_user_data(observer));
        self->state.network_state().reset_klippy_state_freshness();
        self->state.set_klippy_state_sync(KlippyState::SHUTDOWN);
    };
    lv_observer_t* observer =
        lv_subject_add_observer(state.network_state().get_klippy_state_subject(), callback, this);

    live("ready", 100.0);
    CHECK(klippy() == KlippyState::SHUTDOWN);

    lv_observer_delete(observer);
}

TEST_CASE_METHOD(KlippyFreshnessFixture, "Klippy freshness: printer.info seeds but never overrides",
                 "[core][klippy][freshness]") {
    state.set_klippy_state_if_unseeded(KlippyState::ERROR, "key298: rpi MCU is shutdown");
    helix::ui::UpdateQueue::instance().drain();
    CHECK(klippy() == KlippyState::ERROR);
    CHECK(state.network_state().get_klippy_fault_message() == "key298: rpi MCU is shutdown");

    live("shutdown", 100.0);
    const std::string live_reason = state.network_state().get_klippy_state_message();
    state.set_klippy_state_if_unseeded(KlippyState::READY, "stale reason");
    helix::ui::UpdateQueue::instance().drain();
    CHECK(klippy() == KlippyState::SHUTDOWN);
    CHECK(state.network_state().get_klippy_state_message() == live_reason);
}

TEST_CASE_METHOD(KlippyFreshnessFixture, "Klippy freshness: null webhooks.state never throws",
                 "[core][klippy][freshness]") {
    nlohmann::json webhooks = nlohmann::json::object();
    webhooks["state"] = nullptr;
    webhooks["state_message"] = nullptr;
    const nlohmann::json null_frame{{"webhooks", webhooks}};
    // update_from_status() directly: a throw inside a queued dispatch is swallowed by the queue.
    live("shutdown", 100.0);
    REQUIRE(klippy() == KlippyState::SHUTDOWN);
    REQUIRE_NOTHROW(state.update_from_status(null_frame, 0.0, /*from_cached_snapshot=*/true));
    CHECK(klippy() == KlippyState::SHUTDOWN);
    REQUIRE_NOTHROW(state.update_from_status(null_frame, 110.0, false)); // skipped, not guessed
    CHECK(klippy() == KlippyState::SHUTDOWN);
}

namespace {

// TEST_MIRROR_OK: collect() gathers decoder output; it shares only its name with Diagnostics
// collect()
std::vector<std::string> collect(helix::KlippyFrameDecoder& d, const std::string& chunk) {
    std::vector<std::string> out;
    d.feed(chunk.data(), chunk.size(), [&out](std::string_view f) { out.emplace_back(f); });
    return out;
}

} // namespace

TEST_CASE("decoder bounds what it buffers, and reset recovers", "[belt][decoder]") {
    // A peer that never sends a terminator must not exhaust a 512 MB printer board.
    helix::KlippyFrameDecoder d;
    const std::string junk(1024 * 1024, 'x');
    for (int i = 0; i < 8; ++i) {
        collect(d, junk);
    }
    REQUIRE(d.overflowed());
    CHECK(d.pending_bytes() <= helix::KlippyFrameDecoder::kMaxPendingBytes);

    d.reset();
    CHECK(d.pending_bytes() == 0);
    CHECK_FALSE(d.overflowed());
    CHECK(collect(d, std::string("fresh") + '\x03') == std::vector<std::string>{"fresh"});
}
