// SPDX-License-Identifier: GPL-3.0-or-later
//
// Where a printer's spools live: which source the printer gets, and the registry source
// against the contract's producer (LanetagMockProducer, which the contract vectors pin).

#include "../test_helpers/golden_json.h"
#include "core/update_queue.h"
#include "mock/lanetag_mock_producer.h"
#include "spool_source.h"
#include "spool_source_registry.h"
#include "spool_tag_controller.h"

#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;
namespace st = helix::spool_tags;
using helix::RegistrySpoolSource;
using helix::SpoolListing;
using helix::SpoolSourceKind;

namespace {

/// spool_3 of a contract vector: a 1000 g PLA Basic with 100 g used.
json base_record() {
    std::ifstream in(helix::test::golden_path("lanetag/1.x", "registry-edit-merges"));
    const json v = json::parse(in, nullptr, false);
    return v["registry_before"]["spool_3"];
}

/// The registry of three spools: #3 (900 g left), #4 archived, #5 of no stated weight.
json seeded_registry() {
    json db = {{"meta",
                {{"format", "1.0"}, {"owner", "lanetag-klipper"}, {"next_id", 6}, {"revision", 7}}},
               {"lanes", json::object()}};
    db["spool_3"] = base_record();
    json archived = base_record();
    archived["id"] = "4";
    archived["archived"] = true;
    db["spool_4"] = archived;
    json unweighed = base_record();
    unweighed["id"] = "5";
    unweighed["initial_weight"] = nullptr;
    unweighed["used_weight"] = 0;
    unweighed["filament"]["weight"] = nullptr;
    db["spool_5"] = unweighed;
    return db;
}

/// A RegistrySpoolSource whose calls reach a producer holding seeded_registry().
struct Rig {
    helix::mock::LanetagMockProducer producer;
    st::ScanState state;
    /// {method, params} of each call sent.
    std::vector<json> calls;
    /// Replies held back until deliver() when hold is set.
    std::vector<std::function<void()>> held;
    bool hold = false;
    /// The next reply to land is a failure.
    bool fail_held = false;
    std::unique_ptr<RegistrySpoolSource> source;

    Rig() {
        producer.seed({{"registry", "active"}, {"contract", "1.1"}});
        producer.seed_registry(seeded_registry());
        refresh_state();
        source = std::make_unique<RegistrySpoolSource>(
            [this](st::Call call, json params, RegistrySpoolSource::Reply ok,
                   std::function<void(const std::string&)> fail) {
                const std::string method = st::method(state, call);
                calls.push_back({{"method", method}, {"params", params}});
                // Answered as the registry stands now, whenever the reply lands.
                const auto reply = producer.call(method.substr(method.rfind('.') + 1), params);
                auto run = [this, reply, ok, fail] {
                    if (std::exchange(fail_held, false)) {
                        fail("timed out");
                    } else if (reply.ok) {
                        ok(reply.result);
                    } else {
                        fail(reply.error);
                    }
                };
                if (hold) {
                    held.push_back(run);
                } else {
                    run();
                }
            });
    }

    void refresh_state() {
        st::apply(state, json{{"lanetag_klipper", producer.status()}});
    }
    void deliver() {
        auto pending = std::move(held);
        held.clear();
        for (auto& run : pending) {
            run();
        }
    }
    /// What the tag source would publish after the producer's records changed.
    void publish() {
        refresh_state();
        source->revision_changed(state.registry_revision);
    }
    /// The calls of one endpoint, in order.
    std::vector<json> calls_to(const std::string& endpoint) const {
        std::vector<json> out;
        for (const auto& c : calls) {
            const std::string method = c["method"].get<std::string>();
            if (method.substr(method.rfind('.') + 1) == endpoint) {
                out.push_back(c["params"]);
            }
        }
        return out;
    }
    /// Read the spools once.
    SpoolListing read() {
        SpoolListing got;
        bool done = false;
        source->list(
            [&](SpoolListing l) {
                got = std::move(l);
                done = true;
            },
            [](const std::string&) { FAIL("the read should succeed"); });
        REQUIRE(done);
        return got;
    }
};

SpoolInfo listed(const SpoolListing& l, int id) {
    for (const SpoolInfo& s : l.spools) {
        if (s.id == id) {
            return s;
        }
    }
    FAIL("spool #" << id << " is not listed");
    return {};
}

} // namespace

TEST_CASE("Spool source: Spoolman wins, else an active registry, else none", "[spool_source]") {
    using R = st::RegistryState;
    for (const R registry : {R::Off, R::Active, R::Spoolman, R::OtherOwner, R::Unavailable}) {
        CAPTURE(static_cast<int>(registry));
        CHECK(helix::select_spool_source(true, registry) == SpoolSourceKind::Spoolman);
        CHECK(helix::select_spool_source(false, registry) ==
              (registry == R::Active ? SpoolSourceKind::Registry : SpoolSourceKind::None));
    }
}

TEST_CASE("Spool source: a registry edit sends only what changed, a weight as what is left",
          "[spool_source]") {
    SpoolInfo was;
    was.id = 3;
    was.remaining_weight_g = 900;
    was.spool_weight_g = 200;
    was.location = "Shelf 2";
    was.color_hex = "1E88E5";
    was.price = 20;

    SpoolInfo edited = was;
    CHECK(helix::registry_edit_fields(was, edited).empty());

    edited.remaining_weight_g = 640;
    edited.location = "Dry box";
    // The price has no place in a record.
    edited.price = 30;
    const json set = helix::registry_edit_fields(was, edited);
    CHECK(set == json{{"remaining_weight", 640.0}, {"location", "Dry box"}});
    CHECK_FALSE(set.contains("used_weight"));

    edited = was;
    edited.color_hex = "#FF0000";
    CHECK(helix::registry_edit_fields(was, edited) ==
          json{{"filament", {{"color_hex", "FF0000"}}}});

    // One color picked for a multi-color filament drops its list.
    was.multi_color_hexes = "FF0000,00FF00";
    edited = was;
    edited.color_hex = "#0000FF";
    edited.multi_color_hexes.clear();
    CHECK(helix::registry_edit_fields(was, edited) == json{{"filament",
                                                            {{"color_hex", "0000FF"},
                                                             {"multi_color_hexes", nullptr},
                                                             {"multi_color_direction", nullptr}}}});
}

TEST_CASE("Spool source: a filament identity edit sends material, maker and name",
          "[spool_source][local_spools]") {
    SpoolInfo was;
    was.id = 3;
    was.material = "PLA";
    was.vendor = "Polymaker";
    was.filament_name = "PolyTerra";
    was.remaining_weight_g = 900;

    SpoolInfo edited = was;
    edited.material = "PETG";
    CHECK(helix::registry_edit_fields(was, edited) == json{{"filament", {{"material", "PETG"}}}});

    edited = was;
    edited.vendor = "Prusament";
    edited.filament_name = "Azure";
    CHECK(helix::registry_edit_fields(was, edited) ==
          json{{"filament", {{"vendor", {{"name", "Prusament"}}}, {"name", "Azure"}}}});

    // Taking the maker away clears it; a material cannot be blanked by an unset form.
    edited = was;
    edited.vendor.clear();
    edited.material.clear();
    CHECK(helix::registry_edit_fields(was, edited) == json{{"filament", {{"vendor", nullptr}}}});
}

TEST_CASE("Spool source: a weight the record does not state is never sent as a weight",
          "[spool_source]") {
    SpoolInfo was;
    was.id = 5;
    was.remaining_weight_g = SpoolInfo::kRemainingUnknown;
    SpoolInfo edited = was;
    edited.comment = "Found it in a drawer";
    CHECK(helix::registry_edit_fields(was, edited) == json{{"comment", "Found it in a drawer"}});

    edited.remaining_weight_g = 350;
    CHECK(helix::registry_edit_fields(was, edited).at("remaining_weight") == 350.0);
}

TEST_CASE("Spool source: the registry lists spools that are not archived, one list per session",
          "[spool_source]") {
    Rig rig;
    const SpoolListing listing = rig.read();
    REQUIRE(listing.spools.size() == 2);
    CHECK(listing.active_id == -1);
    CHECK(listed(listing, 3).remaining_weight_g == 900.0);
    // The first read asks for everything; the archived ones are not asked for.
    REQUIRE(rig.calls_to("spools").size() == 1);
    CHECK_FALSE(rig.calls_to("spools")[0].contains("since"));

    // A second read asks only for what changed after the first.
    rig.read();
    REQUIRE(rig.calls_to("spools").size() == 2);
    CHECK(rig.calls_to("spools")[1].at("since") == 7);
}

TEST_CASE("Spool source: a spool of no stated weight reads as unknown, not as empty",
          "[spool_source]") {
    Rig rig;
    const SpoolInfo spool = listed(rig.read(), 5);
    CHECK_FALSE(spool.remaining_known());
    CHECK(spool.remaining_weight_g == SpoolInfo::kRemainingUnknown);
    CHECK_FALSE(spool.is_low());
    CHECK(spool.remaining_percent() == 0.0);
}

TEST_CASE("Spool source: a filament weight alone gives a percent of the spool", "[spool_source]") {
    Rig rig;
    json db = seeded_registry();
    db["spool_3"]["initial_weight"] = nullptr;
    rig.producer.seed_registry(db);
    const SpoolInfo spool = listed(rig.read(), 3);
    CHECK(spool.remaining_weight_g == 900.0);
    CHECK(spool.remaining_percent() == Catch::Approx(90.0));
}

TEST_CASE("Spool source: a revision change refetches what changed and tells the listener",
          "[spool_source]") {
    Rig rig;
    rig.read();
    int told = 0;
    rig.source->set_on_change([&] { ++told; });

    // Another client edits spool #3.
    rig.producer.call("spool_set", {{"id", "3"}, {"set", {{"location", "Shelf 9"}}}});
    rig.publish();

    REQUIRE(rig.calls_to("spools").size() == 2);
    CHECK(rig.calls_to("spools")[1].at("since") == 7);
    CHECK(told == 1);
    CHECK(rig.source->held().find(3)->info.location == "Shelf 9");
    // The same revision again fetches nothing.
    rig.publish();
    CHECK(rig.calls_to("spools").size() == 2);
}

TEST_CASE("Spool source: a registry put back to an older state is read whole", "[spool_source]") {
    Rig rig;
    rig.read();
    int told = 0;
    rig.source->set_on_change([&] { ++told; });
    rig.producer.call("spool_set", {{"id", "3"}, {"set", {{"location", "Shelf 9"}}}});
    rig.publish();
    REQUIRE(rig.calls_to("spools").size() == 2);

    // A restored database: a lower revision, another set of spools.
    json older = seeded_registry();
    older["meta"]["revision"] = 2;
    older.erase("spool_5");
    rig.producer.seed_registry(older);
    const int told_before = told;

    SECTION("at once") {
        rig.publish();
    }
    SECTION("while a read is out") {
        rig.hold = true;
        rig.source->refresh();
        rig.publish();
        rig.hold = false;
        rig.deliver();
    }
    const auto reads = rig.calls_to("spools");
    CHECK_FALSE(reads.back().contains("since"));
    CHECK(told > told_before);
    CHECK(rig.source->held().find(5) == nullptr);
    CHECK(rig.source->held().find(3)->info.location != "Shelf 9");
    // Settled: the same status again reads nothing.
    rig.publish();
    CHECK(rig.calls_to("spools").size() == reads.size());
}

TEST_CASE("Spool source: a status older than the list held reads nothing", "[spool_source]") {
    Rig rig;
    rig.source->set_on_change([] {});
    rig.publish();
    rig.read();
    const std::size_t reads = rig.calls_to("spools").size();
    // The list runs ahead of the status by an edit of this screen's own.
    rig.producer.call("spool_set", {{"id", "3"}, {"set", {{"location", "A"}}}});
    rig.refresh_state();
    const std::optional<int> between = rig.state.registry_revision;
    rig.producer.call("spool_set", {{"id", "3"}, {"set", {{"location", "B"}}}});
    rig.source->refresh();
    REQUIRE(rig.calls_to("spools").size() == reads + 1);
    rig.source->revision_changed(between);
    CHECK(rig.calls_to("spools").size() == reads + 1);
}

TEST_CASE("Spool source: a change made while a read is out is read even when that read fails",
          "[spool_source]") {
    Rig rig;
    rig.read();
    const SpoolInfo was = listed(rig.read(), 3);
    rig.source->set_on_change([] {});
    rig.hold = true;
    rig.source->refresh();
    REQUIRE(rig.held.size() == 1);
    rig.hold = false;
    SpoolInfo edited = was;
    edited.location = "Shelf 9";
    rig.source->edit(was, edited, [] {}, [](const std::string& m) { FAIL(m); });
    SECTION("it lands") {
        rig.deliver();
    }
    SECTION("it fails") {
        rig.fail_held = true;
        rig.deliver();
    }
    CHECK(rig.source->held().find(3)->info.location == "Shelf 9");
}

TEST_CASE("Spool source: a revision change with nobody listening fetches nothing",
          "[spool_source]") {
    Rig rig;
    rig.read();
    rig.source->set_on_change([] {});
    rig.source->set_on_change({});
    rig.producer.call("spool_set", {{"id", "3"}, {"set", {{"location", "Shelf 9"}}}});
    rig.publish();
    CHECK(rig.calls_to("spools").size() == 1);
}

TEST_CASE("Spool source: a spool another client removed leaves the list", "[spool_source]") {
    Rig rig;
    CHECK(rig.read().spools.size() == 2);
    rig.source->set_on_change([] {});
    rig.producer.call("spool_delete", {{"id", "5"}});
    rig.publish();
    const SpoolListing after = rig.read();
    REQUIRE(after.spools.size() == 1);
    CHECK(after.spools[0].id == 3);
}

TEST_CASE("Spool source: a saved edit sends the changed fields, then reads what changed",
          "[spool_source]") {
    Rig rig;
    const SpoolInfo was = listed(rig.read(), 3);
    SpoolInfo edited = was;
    edited.remaining_weight_g = 400;

    bool saved = false;
    rig.source->edit(
        was, edited, [&] { saved = true; },
        [](const std::string& m) { FAIL("the edit should succeed: " << m); });
    CHECK(saved);

    const auto sets = rig.calls_to("spool_set");
    REQUIRE(sets.size() == 1);
    CHECK(sets[0] == json{{"id", "3"}, {"set", {{"remaining_weight", 400.0}}}});
    // The reply moved the revision, so the list was read again from the one it held.
    REQUIRE(rig.calls_to("spools").size() == 2);
    CHECK(rig.calls_to("spools")[1].at("since") == 7);
    CHECK(listed(rig.read(), 3).remaining_weight_g == 400.0);
}

TEST_CASE("Spool source: an edit that changes nothing sends nothing", "[spool_source]") {
    Rig rig;
    const SpoolInfo was = listed(rig.read(), 3);
    bool saved = false;
    rig.source->edit(was, was, [&] { saved = true; }, [](const std::string&) {});
    CHECK(saved);
    CHECK(rig.calls_to("spool_set").empty());
}

TEST_CASE("Spool source: a refused edit reports the refusal and leaves the list as it was",
          "[spool_source]") {
    Rig rig;
    const SpoolListing before = rig.read();
    const SpoolInfo was = listed(before, 3);
    SpoolInfo edited = was;
    // A negative weight is outside what a record may hold.
    edited.spool_weight_g = -5;

    std::string refusal;
    bool saved = false;
    rig.source->edit(
        was, edited, [&] { saved = true; }, [&](const std::string& m) { refusal = m; });
    CHECK_FALSE(saved);
    CHECK_FALSE(refusal.empty());
    CHECK(rig.calls_to("spool_set").size() == 1);
    // Nothing was read again, and what is held is what it was.
    CHECK(rig.calls_to("spools").size() == 1);
    const SpoolListing after = rig.read();
    CHECK(listed(after, 3).spool_weight_g == was.spool_weight_g);
    CHECK(listed(after, 3).remaining_weight_g == was.remaining_weight_g);
}

TEST_CASE("Spool source: archive and delete take the spool out of the list", "[spool_source]") {
    Rig rig;
    rig.read();
    bool archived = false;
    rig.source->archive(3, [&] { archived = true; }, [](const std::string&) {});
    CHECK(archived);
    CHECK(rig.calls_to("spool_archive")[0] == json{{"id", "3"}, {"archived", true}});
    CHECK(rig.read().spools.size() == 1);

    bool removed = false;
    rig.source->remove(5, [&] { removed = true; }, [](const std::string&) {});
    CHECK(removed);
    CHECK(rig.calls_to("spool_delete")[0] == json{{"id", "5"}});
    CHECK(rig.read().spools.empty());
}

TEST_CASE("Spool source: reads that overlap share one call", "[spool_source]") {
    Rig rig;
    rig.hold = true;
    int answered = 0;
    for (int i = 0; i < 3; ++i) {
        rig.source->list([&](SpoolListing) { ++answered; }, [](const std::string&) {});
    }
    CHECK(rig.calls_to("spools").size() == 1);
    rig.deliver();
    CHECK(answered == 3);
}

TEST_CASE("Spool source: a reply that lands after the printer went away does nothing",
          "[spool_source]") {
    Rig rig;
    rig.hold = true;
    int answered = 0;
    rig.source->list([&](SpoolListing) { ++answered; }, [&](const std::string&) { ++answered; });
    SpoolInfo was;
    was.id = 3;
    SpoolInfo edited = was;
    edited.comment = "x";
    rig.source->edit(was, edited, [&] { ++answered; }, [&](const std::string&) { ++answered; });
    REQUIRE(rig.held.size() == 2);

    rig.source.reset();
    rig.deliver();
    CHECK(answered == 0);
}

TEST_CASE("Spool source: the session's source is dropped with the printer", "[spool_source]") {
    helix::attach_registry_source(
        [](st::Call, json, RegistrySpoolSource::Reply, std::function<void(const std::string&)>) {});
    REQUIRE(helix::registry_spool_source() != nullptr);
    helix::detach_registry_source();
    CHECK(helix::registry_spool_source() == nullptr);
}

TEST_CASE("Spool source: a call answered after the printer switched does nothing",
          "[spool_source]") {
    helix::mock::LanetagMockProducer producer;
    producer.seed({{"registry", "active"}, {"contract", "1.1"}});
    producer.seed_registry(seeded_registry());
    std::vector<std::function<void()>> held;
    auto& controller = st::controller();
    controller.attach(
        [&](const std::string& method, const json& params, std::function<void(const json&)> ok,
            std::function<void(const std::string&)> fail) {
            held.push_back([&producer, method, params, ok, fail] {
                const auto reply = producer.call(method.substr(method.rfind('.') + 1), params);
                reply.ok ? ok(reply.result) : fail(reply.error);
            });
        },
        [](int, const st::Scan&, std::function<void(std::optional<helix::lane_tags::SpoolRef>)>) {
        });
    controller.update_from_status({{"lanetag_klipper", producer.status()}});

    int answered = 0;
    controller.request(
        st::Call::Spools, st::spools_params(std::nullopt, false), [&](const json&) { ++answered; },
        [&](const std::string&) { ++answered; });
    REQUIRE(held.size() == 1);

    controller.detach();
    for (auto& run : held) {
        run();
    }
    CHECK(answered == 0);

    // With nothing to send to, the call is refused at once.
    std::string refusal;
    controller.request(
        st::Call::Spools, json::object(), [&](const json&) { ++answered; },
        [&](const std::string& m) { refusal = m; });
    CHECK_FALSE(refusal.empty());
    CHECK(answered == 0);
    // The app's own listener on this controller queues a version bump.
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE("Spool source: only the registry makes a spool from its fields", "[spool_source]") {
    CHECK(helix::full_spool_source_caps().create == false);
    Rig rig;
    CHECK(rig.source->caps().create);
}

TEST_CASE("Spool source: a new spool sends its filament, the material's density and 1.75 mm",
          "[spool_source]") {
    SpoolInfo draft;
    draft.material = "PETG";
    draft.color_hex = "#2E7BE6";
    draft.vendor = "Prusament";
    draft.filament_name = "Galaxy Blue";
    draft.initial_weight_g = 1000;
    draft.remaining_weight_g = 1000;
    draft.spool_weight_g = 190;

    const json set = helix::registry_create_fields(draft);
    CHECK(set.at("filament").at("material") == "PETG");
    CHECK(set.at("filament").at("color_hex") == "2E7BE6");
    CHECK(set.at("filament").at("vendor") == json{{"name", "Prusament"}});
    CHECK(set.at("filament").at("name") == "Galaxy Blue");
    CHECK(set.at("filament").at("diameter") == 1.75);
    CHECK(set.at("filament").at("density").get<double>() > 1.0);
    CHECK(set.at("filament").at("weight") == 1000.0);
    CHECK(set.at("initial_weight") == 1000.0);
    CHECK(set.at("spool_weight") == 190.0);
    // A full spool states no remaining weight: the owner starts it unused.
    CHECK_FALSE(set.contains("remaining_weight"));

    draft.remaining_weight_g = 400;
    CHECK(helix::registry_create_fields(draft).at("remaining_weight") == 400.0);

    // Brand, name and weights are optional.
    SpoolInfo bare;
    bare.material = "PLA";
    bare.color_hex = "FF0000";
    const json minimal = helix::registry_create_fields(bare);
    CHECK_FALSE(minimal.at("filament").contains("vendor"));
    CHECK_FALSE(minimal.contains("initial_weight"));
}

TEST_CASE("Spool source: a spool made by hand lands in the list the next read returns",
          "[spool_source]") {
    Rig rig;
    rig.read();
    SpoolInfo draft;
    draft.material = "ASA";
    draft.color_hex = "00AA55";
    draft.initial_weight_g = 750;
    draft.remaining_weight_g = 750;

    SpoolInfo created;
    bool done = false;
    rig.source->create(
        draft,
        [&](const SpoolInfo& made) {
            created = made;
            done = true;
        },
        [](const std::string& m) { FAIL("the create should succeed: " << m); });
    REQUIRE(done);
    CHECK(created.id >= 6);
    CHECK(created.local_registry);
    CHECK(created.material == "ASA");
    CHECK(created.remaining_weight_g == 750.0);

    const SpoolListing after = rig.read();
    CHECK(listed(after, created.id).color_hex == "00AA55");
    // The call carries no id: that is what makes a record.
    const auto sets = rig.calls_to("spool_set");
    REQUIRE(sets.size() == 1);
    CHECK_FALSE(sets[0].contains("id"));
}

TEST_CASE("Spool source: a refused create says so and adds nothing", "[spool_source]") {
    Rig rig;
    rig.producer.seed({{"registry", "other_owner"}, {"contract", "1.1"}});
    rig.refresh_state();
    SpoolInfo draft;
    draft.material = "PLA";
    draft.color_hex = "FF0000";
    std::string refusal;
    bool done = false;
    rig.source->create(
        draft, [&](const SpoolInfo&) { done = true; }, [&](const std::string& m) { refusal = m; });
    CHECK_FALSE(done);
    CHECK_FALSE(refusal.empty());
}
