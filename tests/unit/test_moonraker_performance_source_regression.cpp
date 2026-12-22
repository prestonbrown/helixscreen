// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A new printer.objects.subscribe replaces the previous one, so a subscribe of MCU
// objects alone ends the status updates the whole UI runs on. The source only listens.

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_performance_source.h"
#include "test_helpers/mock_client_subclass.h"

#include <optional>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using helix::perf::MoonrakerPerformanceSource;
using helix::perf::PerfSample;

namespace {

// The mock's 2-argument send only logs; its other senders end in the 7-argument one.
class SubscribeCountingClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;

    int send_jsonrpc(const std::string& method, const json& params) override {
        subscribes += method == "printer.objects.subscribe";
        return MoonrakerClientMock::send_jsonrpc(method, params);
    }
    helix::RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms,
                 bool silent,
                 std::optional<helix::rpc_error_policy::CallerIntent> intent) override {
        subscribes += method == "printer.objects.subscribe";
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    int subscribes = 0;
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "MoonrakerPerformanceSource gets MCU status without subscribing",
                 "[moonraker][performance][regression]") {
    helix::testing::ShutdownFirst<SubscribeCountingClient> client(
        MoonrakerClientMock::PrinterType::VORON_24);
    client.connect("ws://mock/websocket", []() {}, []() {});
    client.stop_temperature_simulation();
    MoonrakerAPI api(client, state());
    MoonrakerPerformanceSource source(&api);
    std::optional<PerfSample> last;
    source.set_callback([&last](const PerfSample& s) { last = s; });

    source.start();
    helix::ui::UpdateQueue::instance().drain_until_empty();

    // The channel that also carries the subscription's initial snapshot
    client.dispatch_status_update(
        {{"mcu", {{"last_stats", {{"mcu_awake", 0.1}, {"bytes_retransmit", 5}}}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(client.subscribes == 0);
    REQUIRE(last.has_value());
    CHECK_FALSE(last->mcus.empty());

    source.stop();
    client.disconnect();
}
