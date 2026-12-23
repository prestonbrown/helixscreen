// SPDX-License-Identifier: GPL-3.0-or-later
//
// SpoolTagController against the contract's producer (LanetagMockProducer, which the
// contract vectors pin): the lease it holds, renews, gives back and reclaims, and who
// applies a person's pick.

#include "ui_spool_tag_prompt.h"

#include "mock/lanetag_mock_producer.h"
#include "spool_tag_controller.h"
#include "spool_tag_service.h"

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;
namespace st = helix::spool_tags;

namespace {

constexpr const char* kNative = "helixscreen-native";

/// A controller talking to a producer: every call reaches the producer and its status
/// comes straight back, as Moonraker would push it.
struct Rig {
    double now = 1000.0;
    helix::mock::LanetagMockProducer producer;
    st::SpoolTagController controller{[this] { return now; }};
    std::vector<json> calls; // {method, params}
    std::vector<int> applied_slots;
    /// What the applier hands back; nullopt keeps the scan waiting (an apply in flight).
    std::optional<std::optional<helix::lane_tags::SpoolRef>> apply_result{std::nullopt};
    std::function<void(std::optional<helix::lane_tags::SpoolRef>)> held_done;

    /// The refs the scans handed to the applier carried, "" for none.
    std::vector<std::string> applied_refs;
    /// Answers held back until release() while set.
    bool hold = false;
    std::vector<std::function<void()>> held;

    explicit Rig(bool sender = true, st::SpoolTagController::LaneNamer registry_lane = nullptr) {
        attach(sender, std::move(registry_lane));
    }

    void release() {
        auto answers = std::move(held);
        held.clear();
        for (auto& a : answers) {
            a();
        }
    }

    void attach(bool sender, st::SpoolTagController::LaneNamer registry_lane = nullptr) {
        controller.attach(
            [this](const std::string& method, const json& params,
                   std::function<void(const json&)> ok,
                   std::function<void(const std::string&)> fail) {
                calls.push_back({{"method", method}, {"params", params}});
                const auto reply = producer.call(method.substr(method.rfind('.') + 1), params);
                const auto answer = [this, reply, ok, fail] {
                    if (reply.ok) {
                        ok(reply.result);
                    } else {
                        fail(reply.error);
                    }
                    push();
                };
                if (hold) {
                    held.push_back(answer);
                } else {
                    answer();
                }
            },
            [this](int slot, const st::Scan& scan,
                   std::function<void(std::optional<helix::lane_tags::SpoolRef>)> done) {
                applied_slots.push_back(slot);
                applied_refs.push_back(scan.spool_ref ? scan.spool_ref->id : "");
                if (apply_result) {
                    done(*apply_result);
                } else {
                    held_done = std::move(done);
                }
            },
            std::move(registry_lane));
        controller.set_may_lease(sender);
    }

    void push() {
        controller.update_from_status({{"lanetag_klipper", producer.status()}});
    }
    void advance(double s) {
        now += s;
        producer.advance(s);
        push();
        controller.tick();
    }
    /// The leases the controller sent, in order.
    std::vector<int> leases() const {
        std::vector<int> out;
        for (const auto& c : calls) {
            if (c["method"] == "printer.lanetag_klipper.screen") {
                out.push_back(c["params"]["lease"].get<int>());
            }
        }
        return out;
    }
    std::string screen() const {
        return producer.status()["screen"].get<std::string>();
    }
};

json tag(const char* uid = "04A1B2C3D4E5F6") {
    return {{"uid", uid}, {"title", "Generic PETG"}, {"material", "PETG"}, {"color", "1E88E5"}};
}

} // namespace

TEST_CASE("Spool tag controller: the Sender holds the prompt lease and renews it before it lapses",
          "[spool_tags]") {
    Rig rig;
    rig.push();
    CHECK(rig.controller.available());
    CHECK(rig.leases() == std::vector<int>{st::kLeaseS});
    CHECK(rig.screen() == kNative);

    rig.advance(st::kRenewS - 1);
    CHECK(rig.leases().size() == 1);
    rig.advance(1);
    CHECK(rig.leases() == std::vector<int>{st::kLeaseS, st::kLeaseS});
    // Renewed at 240 s, so it is still the screen's 299 s after the first claim and past it.
    rig.advance(st::kLeaseS - st::kRenewS + 1);
    CHECK(rig.screen() == kNative);
}

TEST_CASE("Spool tag controller: a lease the source dropped is claimed again", "[spool_tags]") {
    Rig rig;
    rig.push();
    // A Klipper restart: the source comes back with no lease.
    rig.producer = helix::mock::LanetagMockProducer{};
    rig.push();
    CHECK(rig.screen().empty());
    rig.advance(st::kReclaimS - 1);
    CHECK(rig.leases().size() == 1);
    rig.advance(1);
    CHECK(rig.leases().size() == 2);
    CHECK(rig.screen() == kNative);
}

TEST_CASE("Spool tag controller: the lease is given back when the setting or session ends",
          "[spool_tags]") {
    Rig rig;
    rig.push();
    rig.controller.set_lease_wanted(false);
    CHECK(rig.leases() == std::vector<int>{st::kLeaseS, 0});
    CHECK(rig.screen().empty());

    rig.controller.set_lease_wanted(true);
    CHECK(rig.screen() == kNative);
    rig.controller.detach();
    CHECK(rig.leases().back() == 0);
    CHECK(rig.screen().empty());
    CHECK_FALSE(rig.controller.available());
    // Nothing goes out once the session has ended.
    const auto sent = rig.calls.size();
    rig.advance(st::kRenewS);
    rig.controller.cancel();
    CHECK(rig.calls.size() == sent);
}

TEST_CASE("Spool tag controller: only the Sender of a contract-1 source takes the lease",
          "[spool_tags]") {
    SECTION("another instance draws no picker unprompted") {
        Rig rig(/*sender=*/false);
        rig.push();
        CHECK(rig.controller.available());
        CHECK(rig.leases().empty());
    }
    SECTION("a source without the contract keeps its own prompt") {
        Rig rig;
        rig.controller.update_from_status(
            {{"lanetag_klipper", {{"pending", false}, {"screen", ""}}}});
        CHECK_FALSE(rig.controller.available());
        CHECK(rig.leases().empty());
    }
}

TEST_CASE("Spool tag controller: the source assigns a pick in its offer, this screen the rest",
          "[spool_tags]") {
    Rig rig;
    rig.push();
    rig.producer.scan(tag());
    rig.push();
    REQUIRE(rig.controller.draws_picker());

    SECTION("the source offers the lane") {
        CHECK(rig.controller.pick(5, "lane2"));
        CHECK(rig.calls.back() ==
              json{{"method", "printer.lanetag_klipper.assign"}, {"params", {{"slot", 2}}}});
        // No Spoolman spool: this screen lays the tag over what the source wrote,
        // and reports nothing consumed, since the source assigned it.
        CHECK(rig.applied_slots == std::vector<int>{5});
        CHECK_FALSE(rig.producer.lane_data_written());
        CHECK_FALSE(rig.controller.draws_picker());
        REQUIRE(rig.controller.assigned_scan(5));
        CHECK(rig.controller.assigned_scan(5)->uid == "04A1B2C3D4E5F6");
    }
    SECTION("a spool Spoolman knows is left to the source") {
        json named = tag();
        named["spool_id"] = 12;
        rig.producer.scan(named);
        rig.push();
        REQUIRE(rig.controller.draws_picker());
        CHECK(rig.controller.pick(5, "lane2"));
        CHECK(rig.calls.back()["method"] == "printer.lanetag_klipper.assign");
        CHECK(rig.applied_slots.empty());
    }
    SECTION("the lane is not in the offer") {
        rig.apply_result = std::optional<helix::lane_tags::SpoolRef>({"spoolman", "12"});
        CHECK(rig.controller.pick(5, "hh_gate_5"));
        CHECK(rig.applied_slots == std::vector<int>{5});
        CHECK(rig.calls.back() == json{{"method", "printer.lanetag_klipper.consumed"},
                                       {"params",
                                        {{"lane", "hh_gate_5"},
                                         {"uid", "04A1B2C3D4E5F6"},
                                         {"spool", {{"tracker", "spoolman"}, {"id", "12"}}}}}});
        CHECK_FALSE(rig.controller.state().pending);
        REQUIRE(rig.controller.assigned_scan(5));
        CHECK(rig.controller.assigned_scan(5)->material == "PETG");
        CHECK_FALSE(rig.controller.assigned_scan(2));
    }
    SECTION("an apply that ends after its session reports nothing to the next one") {
        CHECK(rig.controller.pick(5, "hh_gate_5"));
        REQUIRE(rig.held_done);
        rig.controller.detach();
        rig.attach(true);
        rig.producer.scan(tag("04FFFFFFFFFFFF"));
        rig.push();
        const auto sent = rig.calls.size();
        rig.held_done(std::nullopt);
        CHECK(rig.calls.size() == sent);
        CHECK_FALSE(rig.controller.assigned_scan(5));
    }
}

TEST_CASE("Spool tags: a scan reads as the tag reading a slot resets to", "[spool_tags]") {
    st::Scan scan;
    scan.material = "PLA";
    scan.color_rgb = 0x112233;
    scan.spoolman_id = 7;
    scan.filament = st::ScanFilament{};
    scan.filament->brand = "Polymaker";
    scan.filament->extra_colors = {0xAABBCC};
    scan.filament->nozzle_min_c = 190;
    scan.filament->weight_g = 1000.0f;
    const helix::ams::TagReading r = st::tag_reading_from(scan);
    CHECK(r.material == "PLA");
    CHECK(r.brand == "Polymaker");
    CHECK_FALSE(r.product_name);
    CHECK(r.color_rgb == 0x112233u);
    CHECK(r.multi_color_hexes == "#112233,#AABBCC");
    CHECK(r.nozzle_temp_min == 190);
    CHECK_FALSE(r.nozzle_temp_max);
    CHECK(r.total_weight_g == 1000.0f);
    CHECK(r.spoolman_id == 7);

    st::Scan bare;
    bare.uid = "04AA";
    CHECK(st::tag_reading_from(bare).empty());
}

namespace {

/// A screen that links registry spools, with the registry active and empty, and a new tag
/// waiting.
struct RegistryRig : Rig {
    RegistryRig() : Rig(true, [](int slot) { return "T" + std::to_string(slot); }) {
        producer.seed({{"registry", "active"}, {"contract", "1.1"}});
        producer.seed_registry(
            {{"meta",
              {{"format", "1.0"}, {"owner", "lanetag-klipper"}, {"next_id", 1}, {"revision", 0}}},
             {"lanes", json::object()}});
        push();
        scan_tag();
    }
    void scan_tag() {
        producer.scan(tag());
        push();
        REQUIRE(controller.draws_picker());
    }
    std::vector<std::string> endpoints() const {
        std::vector<std::string> out;
        for (const auto& c : calls) {
            const std::string m = c["method"];
            const std::string e = m.substr(m.rfind('.') + 1);
            if (e != "screen") {
                out.push_back(e);
            }
        }
        return out;
    }
};

using Endpoints = std::vector<std::string>;
const helix::lane_tags::SpoolRef kFirstSpool{"local", "1"};

} // namespace

TEST_CASE("Spool tag controller: a pick for a new tag makes its registry spool first",
          "[spool_tags][local_spools]") {
    RegistryRig rig;
    rig.apply_result = std::optional<helix::lane_tags::SpoolRef>(kFirstSpool);

    SECTION("applied here, under the lane's registry name") {
        CHECK(rig.controller.pick(5, ""));
        CHECK(rig.endpoints() == Endpoints{"create_spool", "consumed"});
        CHECK(rig.applied_refs == std::vector<std::string>{"1"});
        CHECK(rig.calls.back()["params"] == json{{"lane", "T5"},
                                                 {"uid", "04A1B2C3D4E5F6"},
                                                 {"spool", {{"tracker", "local"}, {"id", "1"}}}});
        CHECK(rig.producer.registry()["lanes"] == json{{"T5", "1"}});
        REQUIRE(rig.controller.assigned_scan(5));
        CHECK(rig.controller.assigned_scan(5)->spool_ref == kFirstSpool);

        // The same tag again is the spool already known: none is made.
        rig.calls.clear();
        rig.scan_tag();
        CHECK(rig.controller.pick(3, "T3"));
        CHECK(rig.endpoints() == Endpoints{"consumed"});
        CHECK(rig.applied_refs.back() == "1");
    }
    SECTION("assigned by the source, by the ref its reply names") {
        CHECK(rig.controller.pick(1, "lane2"));
        CHECK(rig.endpoints() == Endpoints{"create_spool", "assign"});
        CHECK(rig.applied_refs == std::vector<std::string>{"1"});
        REQUIRE(rig.controller.assigned_scan(1));
        CHECK(rig.controller.assigned_scan(1)->spool_ref == kFirstSpool);
    }
    SECTION("another screen made it first: the source's reply names it") {
        REQUIRE(rig.producer.call("create_spool", json::object()).ok);
        CHECK(rig.controller.pick(1, "lane2"));
        CHECK(rig.endpoints() == Endpoints{"create_spool", "assign"});
        CHECK(rig.applied_refs == std::vector<std::string>{"1"});
    }
    SECTION("made on request, for the tag shown") {
        rig.controller.create_spool();
        REQUIRE(rig.endpoints() == Endpoints{"create_spool"});
        CHECK(rig.calls.back()["params"] == json{{"uid", "04A1B2C3D4E5F6"}});
    }
    SECTION("the printer switched before the spool was made") {
        rig.hold = true;
        CHECK(rig.controller.pick(5, "T5"));
        rig.controller.detach();
        rig.release();
        CHECK(rig.applied_slots.empty());
        CHECK(rig.endpoints() == Endpoints{"create_spool"});
    }
}

TEST_CASE("Spool tag controller: with no registry spool made the tag alone goes on the lane",
          "[spool_tags][local_spools]") {
    RegistryRig rig;
    rig.apply_result.emplace(std::nullopt);
    SECTION("the registry refuses") {
        json full = {
            {"meta",
             {{"format", "1.0"}, {"owner", "lanetag-klipper"}, {"next_id", 300}, {"revision", 1}}},
            {"lanes", json::object()}};
        for (int i = 1; i <= helix::mock::LanetagMockProducer::kMaxActiveSpools; ++i) {
            full["spool_" + std::to_string(i)] = {
                {"id", std::to_string(i)}, {"archived", false}, {"tags", json::array()}};
        }
        rig.producer.seed_registry(full);
        CHECK(rig.controller.pick(5, "T5"));
        CHECK(rig.endpoints() == Endpoints{"create_spool", "consumed"});
    }
    SECTION("the registry is not active") {
        rig.producer.set_registry_mode(helix::mock::LanetagMockProducer::RegistryMode::Unavailable);
        rig.push();
        CHECK(rig.controller.pick(5, "T5"));
        CHECK(rig.endpoints() == Endpoints{"consumed"});
    }
    CHECK(rig.applied_refs == std::vector<std::string>{""});
    CHECK(rig.calls.back()["params"]["spool"].is_null());
}

TEST_CASE("Spool tag controller: a pick for a tag that another has replaced makes no spool and "
          "leaves the new tag waiting",
          "[spool_tags][local_spools]") {
    RegistryRig rig;
    rig.apply_result.emplace(std::nullopt);
    // The person saw the first tag and picked a lane; the source already holds a second tag,
    // which this screen has not heard of yet.
    rig.producer.scan(tag("04FFFFFFFFFFFF"));
    const json registry_before = rig.producer.registry();

    CHECK(rig.controller.pick(5, "T5"));

    // The create is sent for the tag shown and refused; the lane still gets that tag's data,
    // unlinked, and its consumed is refused too.
    CHECK(rig.endpoints() == Endpoints{"create_spool", "consumed"});
    const auto create = std::find_if(rig.calls.begin(), rig.calls.end(), [](const json& c) {
        return c["method"] == "printer.lanetag_klipper.create_spool";
    });
    REQUIRE(create != rig.calls.end());
    CHECK((*create)["params"] == json{{"uid", "04A1B2C3D4E5F6"}});
    CHECK(rig.applied_slots == std::vector<int>{5});
    CHECK(rig.applied_refs == std::vector<std::string>{""});
    CHECK(rig.calls.back()["params"]["uid"] == "04A1B2C3D4E5F6");
    CHECK(rig.calls.back()["params"]["spool"].is_null());
    // No spool was made, no lane was filed, and the second tag is still waiting.
    CHECK(rig.producer.registry() == registry_before);
    const json status = rig.producer.status();
    CHECK(status["pending"] == true);
    CHECK(status["last"]["uid"] == "04FFFFFFFFFFFF");
}

TEST_CASE("Spool tags: a slot shows its assigned scan as its tag only while it holds that spool",
          "[spool_tags]") {
    st::Scan scan;
    scan.material = "PETG";
    scan.spoolman_id = 12;
    helix::SlotInfo slot;
    slot.status = helix::SlotStatus::AVAILABLE;
    slot.spoolman_id = 12;
    REQUIRE(st::assigned_tag_reading(slot, scan));
    CHECK(st::assigned_tag_reading(slot, scan)->material == std::optional<std::string>("PETG"));
    CHECK_FALSE(st::assigned_tag_reading(slot, std::nullopt));

    slot.spoolman_id = 13; // linked to another spool since
    CHECK_FALSE(st::assigned_tag_reading(slot, scan));
    scan.spoolman_id.reset(); // a tag naming no spool, in a slot that now has a link
    CHECK_FALSE(st::assigned_tag_reading(slot, scan));
    slot.spoolman_id = 0;
    CHECK(st::assigned_tag_reading(slot, scan));
    slot.local_spool_id = 12; // a registry spool the tag did not name
    CHECK_FALSE(st::assigned_tag_reading(slot, scan));
    scan.spool_ref = helix::lane_tags::SpoolRef{"local", "12"};
    CHECK(st::assigned_tag_reading(slot, scan));
    slot.status = helix::SlotStatus::EMPTY;
    CHECK_FALSE(st::assigned_tag_reading(slot, scan));
}

TEST_CASE("Spool tag controller: an armed slot takes the next tag read, and only that one",
          "[spool_tags]") {
    Rig rig;
    rig.apply_result = std::optional<helix::lane_tags::SpoolRef>{};
    rig.push();

    SECTION("a read within the window goes straight to the slot") {
        rig.controller.arm(3, "hh_gate_3");
        CHECK(rig.controller.armed());
        rig.producer.scan(tag());
        rig.push();
        CHECK(rig.applied_slots == std::vector<int>{3});
        CHECK_FALSE(rig.controller.armed());
        CHECK(rig.calls.back()["method"] == "printer.lanetag_klipper.consumed");
    }
    SECTION("the scan already waiting when it was armed is not taken") {
        rig.producer.scan(tag());
        rig.push();
        rig.controller.arm(3, "hh_gate_3");
        rig.advance(1);
        CHECK(rig.applied_slots.empty());
        rig.producer.scan(tag("04BBBBBBBBBBBB"));
        rig.push();
        CHECK(rig.applied_slots == std::vector<int>{3});
    }
    SECTION("a read after the window is offered as usual") {
        rig.controller.arm(3, "hh_gate_3");
        rig.advance(st::kArmS);
        CHECK_FALSE(rig.controller.armed());
        rig.producer.scan(tag());
        rig.push();
        CHECK(rig.applied_slots.empty());
        CHECK(rig.controller.draws_picker());
    }
}

TEST_CASE("Spool tag controller: a scan already picked is not offered again", "[spool_tags]") {
    Rig rig;
    rig.push();
    rig.producer.scan(tag());
    rig.push();
    CHECK_FALSE(rig.controller.picked());
    // The applier has not finished, so the source still says the scan waits.
    CHECK(rig.controller.pick(1, "hh_gate_1"));
    CHECK(rig.controller.state().pending);
    CHECK(rig.controller.picked());
    // A new read is a new offer.
    rig.producer.scan(tag("04CCCCCCCCCCCC"));
    rig.push();
    CHECK_FALSE(rig.controller.picked());

    CHECK(rig.controller.assign_source_slot(4));
    CHECK(rig.calls.back() ==
          json{{"method", "printer.lanetag_klipper.assign"}, {"params", {{"slot", 4}}}});
}

TEST_CASE("Spool tag prompt: a read is offered once, by picker or toast, and closes when picked",
          "[spool_tags]") {
    using helix::ui::tag_prompt_action;
    using helix::ui::TagPromptAction;
    // (key, offered, offered as picker, available, picked, this screen draws the picker)
    CHECK(tag_prompt_action("a", "", false, true, false, true) == TagPromptAction::Picker);
    CHECK(tag_prompt_action("a", "", false, true, false, false) == TagPromptAction::Toast);
    CHECK(tag_prompt_action("a", "a", true, true, false, true) == TagPromptAction::Keep);
    CHECK(tag_prompt_action("a", "a", false, true, false, false) == TagPromptAction::Keep);
    // Offered as a toast before this screen's lease came back: the picker takes over.
    CHECK(tag_prompt_action("a", "a", false, true, false, true) == TagPromptAction::Picker);
    // A spool created for the read is a new offer.
    CHECK(tag_prompt_action("b", "a", true, true, false, true) == TagPromptAction::Picker);
    CHECK(tag_prompt_action("a", "a", true, true, true, true) == TagPromptAction::Close);
    CHECK(tag_prompt_action("", "a", true, true, false, true) == TagPromptAction::Close);
    CHECK(tag_prompt_action("a", "", false, false, false, true) == TagPromptAction::Close);
}

TEST_CASE("Spool tag reader row: names the reader, or says why there is none", "[spool_tags]") {
    struct Row {
        bool enabled;
        const char* state;
        const char* shows; // part of the text, "" when it is only its own wording
    };
    const Row rows[] = {
        {true, "connected", "ACS ACR1552U"},
        {true, "error", "USB permission denied"},
        {true, "searching", ""},
        // Scanning switched off says so, whatever the reader is doing.
        {false, "connected", ""},
    };
    std::set<std::string> texts;
    for (const Row& r : rows) {
        CAPTURE(r.enabled, r.state);
        st::ScanState s;
        s.enabled = r.enabled;
        s.reader_state = r.state;
        s.reader = "ACS ACR1552U";
        s.reader_error = "USB permission denied";
        const std::string text = st::reader_status_text(s);
        CHECK(text.find(r.shows) != std::string::npos);
        CHECK((text.find("ACS") != std::string::npos) == (r.shows == std::string("ACS ACR1552U")));
        texts.insert(text);
    }
    CHECK(texts.size() == std::size(rows));
}
