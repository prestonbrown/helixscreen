// SPDX-License-Identifier: GPL-3.0-or-later
//
// The copy of local spools into Spoolman: when it is offered, what it shows while it runs and
// after, and the lanes that follow their spools, against the contract's producer
// (LanetagMockProducer, which the contract vectors pin).

#include "local_spool_export.h"
#include "mock/lanetag_mock_producer.h"
#include "spool_source_registry.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::LocalSpoolExport;
using helix::LocalSpoolExportView;
using helix::RegistrySpoolSource;
using nlohmann::json;
namespace st = helix::spool_tags;
using Phase = LocalSpoolExportView::Phase;
using Registry = st::RegistryState;
using helix::mock::LanetagMockProducer;

namespace {

st::RegistryExport copy_state(st::RegistryExport::Phase phase, int done, int total,
                              std::string message = "") {
    st::RegistryExport e;
    e.phase = phase;
    e.done = done;
    e.total = total;
    e.message = std::move(message);
    return e;
}

/// A LocalSpoolExport whose calls reach a producer in the `spoolman` state, with the demo
/// registry's six spools.
struct Rig {
    LanetagMockProducer producer;
    st::ScanState state;
    std::vector<std::string> calls;
    /// Replies held back until deliver() when hold is set.
    std::vector<std::function<void()>> held;
    bool hold = false;
    /// Reads of the spools fail while set.
    bool reads_fail = false;
    /// Lanes: the local spool in each, 0 once it was pointed at a Spoolman one.
    std::map<std::string, int> lanes{{"T0", 1}};
    /// The Spoolman spool each repointed lane holds.
    std::map<std::string, int> repointed;
    /// Lane edits are refused while set.
    bool lanes_refuse = false;
    std::unique_ptr<LocalSpoolExport> copy;
    int changes = 0;

    Rig() {
        producer.seed({{"registry", "spoolman"}, {"contract", "1.1"}});
        producer.seed_registry(LanetagMockProducer::demo_registry());
        refresh();
        build();
    }
    void build() {
        copy = std::make_unique<LocalSpoolExport>(
            send(),
            [this] {
                for (const auto& [lane, local] : lanes) {
                    if (local > 0) {
                        return true;
                    }
                }
                return false;
            },
            [this](const std::map<int, int>& became) {
                for (auto& [lane, local] : lanes) {
                    const auto it = became.find(local);
                    if (local > 0 && it != became.end() && !lanes_refuse) {
                        repointed[lane] = it->second;
                        local = 0;
                    }
                }
            });
        copy->set_on_change([this] { ++changes; });
        copy->state_changed(state);
    }
    RegistrySpoolSource::Send send() {
        return [this](st::Call call, json params, RegistrySpoolSource::Reply ok,
                      std::function<void(const std::string&)> fail) {
            const std::string method = st::method(state, call);
            const std::string endpoint = method.substr(method.rfind('.') + 1);
            calls.push_back(endpoint);
            auto run = [this, endpoint, params, ok, fail] {
                if (endpoint == "spools" && reads_fail) {
                    fail("timed out");
                    return;
                }
                const auto reply = producer.call(endpoint, params);
                reply.ok ? ok(reply.result) : fail(reply.error);
            };
            hold ? held.push_back(run) : run();
        };
    }
    void refresh() {
        st::apply(state, json{{"lanetag_klipper", producer.status()}});
    }
    /// The owner works for @p seconds and the tag source publishes what it did.
    void owner_runs(double seconds) {
        producer.advance(seconds);
        refresh();
        copy->state_changed(state);
    }
    void deliver() {
        auto pending = std::move(held);
        held.clear();
        for (auto& run : pending) {
            run();
        }
    }
    [[nodiscard]] int count(const std::string& endpoint) const {
        int n = 0;
        for (const auto& c : calls) {
            n += c == endpoint;
        }
        return n;
    }
};

} // namespace

TEST_CASE("Local spool export: offered only while Spoolman is configured and spools remain",
          "[local_spools]") {
    const auto view = [](Registry r, std::optional<int> pending,
                         std::optional<st::RegistryExport> copy = std::nullopt,
                         bool started = false) {
        return helix::local_spool_export_view(r, pending, copy, started);
    };
    for (const Registry r :
         {Registry::Off, Registry::Active, Registry::OtherOwner, Registry::Unavailable}) {
        CAPTURE(static_cast<int>(r));
        CHECK(view(r, 5).phase == Phase::Hidden);
        // Not even a running copy shows outside the Spoolman state.
        CHECK(view(r, 5, copy_state(st::RegistryExport::Phase::Running, 1, 5)).phase ==
              Phase::Hidden);
    }
    CHECK(view(Registry::Spoolman, 5).phase == Phase::Offer);
    CHECK(view(Registry::Spoolman, 5).pending == 5);
    // Nothing to copy, or not counted yet: nothing to offer.
    CHECK(view(Registry::Spoolman, 0).phase == Phase::Hidden);
    CHECK(view(Registry::Spoolman, std::nullopt).phase == Phase::Hidden);
}

TEST_CASE("Local spool export: a running copy shows its progress; an ended one only to whoever "
          "started it",
          "[local_spools]") {
    using P = st::RegistryExport::Phase;
    const auto running =
        helix::local_spool_export_view(Registry::Spoolman, 0, copy_state(P::Running, 2, 5), false);
    CHECK(running.phase == Phase::Running);
    CHECK(running.done == 2);
    CHECK(running.total == 5);

    const auto done =
        helix::local_spool_export_view(Registry::Spoolman, 0, copy_state(P::Done, 5, 5), true);
    CHECK(done.phase == Phase::Done);
    CHECK(done.done == 5);

    const auto failed = helix::local_spool_export_view(
        Registry::Spoolman, 3, copy_state(P::Failed, 1, 5, "Spoolman is down"), true);
    CHECK(failed.phase == Phase::Failed);
    CHECK(failed.message == "Spoolman is down");

    // The end of a copy from an earlier session is not news; spools left are still offered.
    CHECK(helix::local_spool_export_view(Registry::Spoolman, 0, copy_state(P::Done, 5, 5), false)
              .phase == Phase::Hidden);
    CHECK(helix::local_spool_export_view(Registry::Spoolman, 3, copy_state(P::Failed, 1, 5, "old"),
                                         false)
              .phase == Phase::Offer);
}

TEST_CASE("Local spool export: the count is the spools not copied yet, archived ones too",
          "[local_spools]") {
    Rig rig;
    CHECK(rig.copy->view().phase == Phase::Offer);
    // The demo registry holds six spools, an archived one among them.
    CHECK(rig.copy->view().pending == 6);
    // One read in the Spoolman state, where the registry is readable only.
    CHECK(rig.count("spools") == 1);

    // A spool the owner copied is not counted again.
    rig.producer.call("export_spoolman", json::object());
    rig.owner_runs(1.0);
    CHECK(rig.copy->view().pending == 4);
}

TEST_CASE("Local spool export: starting asks the owner once, progress and lanes follow",
          "[local_spools]") {
    Rig rig;
    rig.lanes = {{"T0", 1}, {"T1", 6}, {"T2", 0}};
    rig.copy->start([](const std::string& m) { FAIL("the copy was refused: " << m); });
    CHECK(rig.count("export_spoolman") == 1);
    rig.refresh();
    rig.copy->state_changed(rig.state);
    REQUIRE(rig.copy->view().phase == Phase::Running);
    CHECK(rig.copy->view().total == 6);
    CHECK(rig.copy->view().done == 0);

    rig.owner_runs(2.0 * LanetagMockProducer::kExportStepS);
    CHECK(rig.copy->view().phase == Phase::Running);
    CHECK(rig.copy->view().done == 2);
    // A lane follows its spool once that is copied, and only that lane.
    CHECK(rig.lanes == std::map<std::string, int>{{"T0", 0}, {"T1", 6}, {"T2", 0}});

    rig.owner_runs(10.0);
    CHECK(rig.copy->view().phase == Phase::Done);
    CHECK(rig.copy->view().done == 6);
    REQUIRE(rig.repointed.size() == 2);
    CHECK(rig.repointed["T0"] > 0);
    CHECK(rig.repointed["T1"] > 0);
    CHECK(rig.repointed["T0"] != rig.repointed["T1"]);

    // Later frames and ticks read nothing more.
    const int reads = rig.count("spools");
    rig.owner_runs(1.0);
    rig.copy->state_changed(rig.state);
    rig.copy->tick();
    CHECK(rig.count("spools") == reads);
    CHECK(rig.count("export_spoolman") == 1);
}

TEST_CASE("Local spool export: a refusal reaches the caller and shows no progress",
          "[local_spools]") {
    Rig rig;
    // The owner has no Spoolman by now.
    rig.producer.seed({{"registry", "active"}, {"contract", "1.1"}});
    std::string refusal;
    rig.copy->start([&](const std::string& m) { refusal = m; });
    CHECK_FALSE(refusal.empty());
    CHECK(rig.copy->view().phase != Phase::Running);
    CHECK(rig.repointed.empty());
}

TEST_CASE("Local spool export: a copy that failed says why, cleaned, and can be started again",
          "[local_spools]") {
    Rig rig;
    rig.copy->start({});
    rig.state.registry_export =
        copy_state(st::RegistryExport::Phase::Failed, 2, 5, st::clean_text("Spoolman said\nno"));
    rig.copy->state_changed(rig.state);
    CHECK(rig.copy->view().phase == Phase::Failed);
    CHECK(rig.copy->view().message == "Spoolman saidno");
    CHECK(rig.repointed.empty());

    rig.copy->start({});
    CHECK(rig.count("export_spoolman") == 2);
}

TEST_CASE("Local spool export: lanes follow a copy that finished while the screen was closed",
          "[local_spools]") {
    Rig rig;
    rig.copy.reset();
    rig.producer.call("export_spoolman", json::object());
    rig.producer.advance(10.0);
    rig.refresh();

    SECTION("lanes known first") {
        rig.build();
    }
    SECTION("spools read before the lanes") {
        rig.lanes.clear();
        rig.build();
        rig.lanes = {{"T0", 1}};
        const int reads = rig.count("spools");
        rig.copy->tick();
        CHECK(rig.count("spools") == reads);
    }
    CHECK(rig.lanes["T0"] == 0);
    CHECK(rig.repointed["T0"] > 0);
}

TEST_CASE("Local spool export: lanes follow a copy another screen started", "[local_spools]") {
    Rig rig;
    REQUIRE(rig.count("spools") == 1);
    rig.producer.call("export_spoolman", json::object());
    rig.owner_runs(10.0);
    CHECK(rig.copy->view().phase == Phase::Hidden);
    CHECK(rig.repointed["T0"] > 0);
}

TEST_CASE("Local spool export: a copy that stopped partway moves the lanes of the spools it copied",
          "[local_spools]") {
    Rig rig;
    rig.lanes = {{"T0", 1}, {"T1", 6}};
    rig.producer.call("export_spoolman", json::object());
    rig.reads_fail = true;
    rig.owner_runs(2.0 * LanetagMockProducer::kExportStepS);
    REQUIRE(rig.repointed.empty());
    rig.reads_fail = false;
    rig.state.registry_export =
        copy_state(st::RegistryExport::Phase::Failed, 2, 6, "Spoolman is down");
    rig.copy->state_changed(rig.state);
    CHECK(rig.lanes == std::map<std::string, int>{{"T0", 0}, {"T1", 6}});
}

TEST_CASE("Local spool export: a read that failed after the copy goes again, once, on the tick",
          "[local_spools]") {
    Rig rig;
    rig.reads_fail = true;
    rig.producer.call("export_spoolman", json::object());
    rig.owner_runs(10.0);
    REQUIRE(rig.repointed.empty());
    // Status frames that say nothing new do not repeat it.
    const int reads = rig.count("spools");
    for (int i = 0; i < 5; ++i) {
        rig.copy->state_changed(rig.state);
    }
    CHECK(rig.count("spools") == reads);

    rig.reads_fail = false;
    rig.copy->tick();
    CHECK(rig.repointed["T0"] > 0);
    rig.copy->tick();
    CHECK(rig.count("spools") == reads + 1);
}

TEST_CASE("Local spool export: a copy that ends while a read is out is read again",
          "[local_spools]") {
    Rig rig;
    rig.hold = true;
    rig.producer.call("export_spoolman", json::object());
    rig.owner_runs(LanetagMockProducer::kExportStepS);
    REQUIRE(rig.held.size() == 1);
    rig.owner_runs(10.0);
    // One read at a time.
    REQUIRE(rig.held.size() == 1);
    const int reads = rig.count("spools");
    rig.deliver();
    CHECK(rig.count("spools") == reads + 1);
    rig.deliver();
    CHECK(rig.repointed["T0"] > 0);
    CHECK(rig.held.empty());
}

TEST_CASE("Local spool export: a lane that refused its new spool is asked again on the tick",
          "[local_spools]") {
    Rig rig;
    rig.lanes_refuse = true;
    rig.producer.call("export_spoolman", json::object());
    rig.owner_runs(10.0);
    REQUIRE(rig.lanes["T0"] == 1);
    const int reads = rig.count("spools");
    rig.lanes_refuse = false;
    rig.copy->tick();
    CHECK(rig.lanes["T0"] == 0);
    CHECK(rig.count("spools") == reads);
    // A person's later link is another matter: nothing is written to the lane again.
    rig.repointed.clear();
    rig.copy->tick();
    CHECK(rig.repointed.empty());
}

TEST_CASE("Local spool export: lanes follow only what the latest read says was copied",
          "[local_spools]") {
    Rig rig;
    rig.lanes_refuse = true;
    rig.producer.call("export_spoolman", json::object());
    rig.owner_runs(10.0);
    REQUIRE(rig.lanes["T0"] == 1);

    SECTION("the registry was put back to before the copy") {
        rig.producer.seed_registry(LanetagMockProducer::demo_registry());
        rig.refresh();
        rig.copy->state_changed(rig.state);
        REQUIRE(rig.copy->view().phase == Phase::Offer);
    }
    SECTION("Spoolman went away and came back, and the read failed") {
        rig.producer.set_registry_mode(LanetagMockProducer::RegistryMode::Active);
        rig.refresh();
        rig.copy->state_changed(rig.state);
        rig.reads_fail = true;
        rig.producer.set_registry_mode(LanetagMockProducer::RegistryMode::Spoolman);
        rig.refresh();
        rig.copy->state_changed(rig.state);
    }
    rig.lanes_refuse = false;
    rig.copy->tick();
    CHECK(rig.lanes["T0"] == 1);
    CHECK(rig.repointed.empty());
}

TEST_CASE("Local spool export: closing the screen while a call is out does nothing later",
          "[local_spools]") {
    Rig rig;
    rig.hold = true;
    rig.copy->start({});
    REQUIRE_FALSE(rig.held.empty());
    rig.copy.reset();
    rig.deliver();
    CHECK(rig.repointed.empty());
}
