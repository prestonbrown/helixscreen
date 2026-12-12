// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A test client that overrides MoonrakerClientMock must still exist for as long
// as the mock's own threads deliver into it (prestonbrown/helixscreen#2299).

#include "../helix_test_fixture.h"
#include "moonraker_client_mock.h"
#include "test_helpers/mock_client_subclass.h"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;

namespace {

/// What happened, in order, across the test thread and the mock's restart thread.
class Timeline {
  public:
    void add(const std::string& event) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            events_.push_back(event);
        }
        cv_.notify_all();
    }

    bool wait_for(const std::string& event, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [&] {
            for (const auto& e : events_) {
                if (e == event) {
                    return true;
                }
            }
            return false;
        });
    }

    std::vector<std::string> events() {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

  private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::string> events_;
};

/// Holds the restart thread inside its "ready" delivery until this part of the
/// object is destroyed, or 50 ms pass, and notes when that destruction happens.
class SlowDeliveryClient : public helix::testing::MockClientSubclass {
  public:
    explicit SlowDeliveryClient(std::shared_ptr<Timeline> timeline)
        : MockClientSubclass(PrinterType::VORON_24, 1000.0), timeline_(std::move(timeline)) {}

    ~SlowDeliveryClient() override {
        timeline_->add("subclass destroyed");
    }

  protected:
    void on_status_delivered(const json& notification) override {
        if (notification.dump().find("Printer is ready") != std::string::npos) {
            // A copy: the delivery must not read this object's members after the wait.
            auto timeline = timeline_;
            timeline->add("delivery begins");
            // Wakes the moment this part is destroyed while the delivery is still in it.
            timeline->wait_for("subclass destroyed", std::chrono::milliseconds(50));
            timeline->add("delivery ends");
        }
        MoonrakerClientMock::on_status_delivered(notification);
    }

  private:
    std::shared_ptr<Timeline> timeline_;
};

} // namespace

TEST_CASE("A mock subclass is destroyed only after the restart thread's delivery into it ends",
          "[2299][mock]") {
    // Outlives the client: drains what the restart's klippy notifications queue.
    HelixTestFixture fixture;
    auto timeline = std::make_shared<Timeline>();
    {
        helix::testing::ShutdownFirst<SlowDeliveryClient> client(timeline);
        client.gcode_script("RESTART");
        REQUIRE(timeline->wait_for("delivery begins", std::chrono::seconds(2)));
    }
    CHECK(timeline->events() ==
          std::vector<std::string>{"delivery begins", "delivery ends", "subclass destroyed"});
}
