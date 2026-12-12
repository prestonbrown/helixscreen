// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/update_queue.h"
#include "mdns_discovery.h"
#include "multicast_receive.h"

#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Records every change the platform would be told, and restores its sink after.
struct SinkRecorder {
    std::vector<bool> changes;
    SinkRecorder() {
        helix::set_multicast_receive_sink_for_test(
            [this](bool wanted) { changes.push_back(wanted); });
    }
    ~SinkRecorder() {
        helix::set_multicast_receive_sink_for_test(nullptr);
    }
};

} // namespace

TEST_CASE("Multicast receive: asked for by the first hold, released by the last",
          "[network][multicast]") {
    SinkRecorder sink;
    {
        auto first = std::make_unique<helix::MulticastReceiveHold>();
        CHECK(sink.changes == std::vector<bool>{true});
        {
            helix::MulticastReceiveHold second;
            CHECK(sink.changes == std::vector<bool>{true});
        }
        // One hold is still live.
        CHECK(sink.changes == std::vector<bool>{true});
        first.reset();
        CHECK(sink.changes == std::vector<bool>{true, false});
    }
    helix::MulticastReceiveHold again;
    CHECK(sink.changes == std::vector<bool>{true, false, true});
}

TEST_CASE("Multicast receive: an mDNS browse holds it from start to stop",
          "[network][multicast][mdns]") {
    SinkRecorder sink;
    helix::MdnsDiscovery mdns("_helix-multicast-test._tcp.local");
    mdns.start_discovery([](const std::vector<helix::DiscoveredPrinter>&) {});
    CHECK(sink.changes == std::vector<bool>{true});
    // A second start while browsing takes no second hold.
    mdns.start_discovery([](const std::vector<helix::DiscoveredPrinter>&) {});
    mdns.stop_discovery();
    CHECK(sink.changes == std::vector<bool>{true, false});
    // A stop with nothing running releases nothing more.
    mdns.stop_discovery();
    CHECK(sink.changes == std::vector<bool>{true, false});
    helix::ui::UpdateQueue::instance().drain();
}
