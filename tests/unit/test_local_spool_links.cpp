// SPDX-License-Identifier: GPL-3.0-or-later
//
// Lanes linked to spools of the printer's own registry, against the contract's producer
// (LanetagMockProducer, which the contract vectors pin): the record a lane shows, what the
// owner hears, what a full list and a failed read prove, and the link coming back on a
// backend whose firmware cannot hold it.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/gcode_recording_api.h"
#include "../test_helpers/mock_client_subclass.h"
#include "../test_helpers/notice_capture.h"
#include "../test_helpers/toast_log.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_afc.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "lane_source_store.h"
#include "local_spool_links.h"
#include "mock/lanetag_mock_producer.h"
#include "moonraker_client_mock.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "spool_save_queue.h"
#include "spool_source_registry.h"
#include "spool_tag_controller.h"
#include "spool_tag_service.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_env.h"

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::LocalSpoolLinks;
using helix::RegistrySpoolSource;
using helix::SlotEditOrigin;
using helix::SlotInfo;
using nlohmann::json;
namespace st = helix::spool_tags;

namespace {

constexpr int kRed = 371;
constexpr int kBlue = 372;

json spool(int id, const char* material, const char* color, double used) {
    return {{"id", std::to_string(id)},
            {"archived", false},
            {"initial_weight", 1000.0},
            {"used_weight", used},
            {"spool_weight", nullptr},
            {"tags", json::array()},
            {"filament",
             {{"name", std::string("Spool ") + material},
              {"material", material},
              {"color_hex", color},
              {"weight", 1000.0},
              {"density", 1.24},
              {"diameter", 1.75},
              {"vendor", {{"name", "Polymaker"}, {"empty_spool_weight", nullptr}}}}}};
}

json registry(json lanes = json::object()) {
    json db = {
        {"meta",
         {{"format", "1.0"}, {"owner", "lanetag-klipper"}, {"next_id", 400}, {"revision", 7}}},
        {"lanes", std::move(lanes)}};
    db["spool_371"] = spool(kRed, "PLA", "E63A2E", 100.0);
    db["spool_372"] = spool(kBlue, "PETG", "2E7BE6", 400.0);
    return db;
}

/// A mock client that keeps every JSON-RPC request sent through it.
class RecordingClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;
    std::vector<json> sent;

    int send_jsonrpc(const std::string& method, const json& params) override {
        sent.push_back({{"method", method}, {"params", params}});
        return MoonrakerClientMock::send_jsonrpc(method, params);
    }
    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params, helix::SharedCallback<void(const json&)> ok,
        helix::SharedCallback<void(const MoonrakerError&)> fail, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        sent.push_back({{"method", method}, {"params", params}});
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(ok), std::move(fail),
                                                 timeout_ms, silent, intent);
    }
};

void settle() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

/// A tool changer of three tools: its lane records are all the identity it has.
class Changer : public helix::AmsBackendToolChanger {
  public:
    explicit Changer(helix::IMoonrakerAPI* api) : helix::AmsBackendToolChanger(api, nullptr) {
        set_discovered_tools({"T0", "T1", "T2"});
        running_ = true;
    }
    void begin() {
        helix::ToolChangerTestAccess::call_on_started(*this);
        settle();
    }
    void reread() {
        helix::ToolChangerTestAccess::refresh_lane_records(*this);
        settle();
    }
};

/// AFC with two lanes, whose own store has no field for a registry spool.
class Afc : public helix::AmsBackendAfc {
  public:
    /// What each lane edit is answered with while set, changing nothing.
    std::optional<helix::AmsError> refusal;
    /// The lane edits asked for, refused or not.
    int edits_asked = 0;

    helix::AmsError apply_user_edit(int slot_index, const SlotInfo& info) override {
        ++edits_asked;
        return refusal ? *refusal : helix::AmsBackendAfc::apply_user_edit(slot_index, info);
    }
    /// One AFC_stepper status frame for @p lane.
    void feed_lane(const std::string& lane, const json& data) {
        handle_status_update(
            json{{"params", json::array({json{{"AFC_stepper " + lane, data}}, 0.0})}});
    }
    explicit Afc(helix::IMoonrakerAPI* api) : helix::AmsBackendAfc(api, nullptr) {
        helix::AfcTestAccess::initialize_slots(*this, std::vector<std::string>{"lane1", "lane2"});
        running_ = true;
    }
    void begin() {
        on_started();
        settle();
    }
};

template <typename BackendT> struct Rig : LVGLTestFixture {
    helix::testing::ShutdownFirst<RecordingClient> client{
        MoonrakerClientMock::PrinterType::VORON_24};
    helix::test::GcodeRecordingApi api{client, get_printer_state()};
    std::unique_ptr<helix::test::RegisteredBackend<BackendT>> backend;
    helix::mock::LanetagMockProducer producer;
    st::ScanState state;
    bool active = true;
    /// Endpoints that fail while named here.
    std::string failing;
    /// A call the registry has answered, its reply still on the way here.
    struct Held {
        std::string endpoint;
        std::function<void()> arrive;
        std::function<void()> fail;
    };
    /// Endpoints whose replies wait in `held` while named here.
    std::set<std::string> holding;
    std::vector<Held> held;
    std::vector<json> calls;
    std::shared_ptr<RegistrySpoolSource> source;
    std::unique_ptr<LocalSpoolLinks> links;

    Rig() {
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);
        ams.set_moonraker_api(&api);
        producer.seed({{"registry", "active"}, {"contract", "1.1"}});
        producer.seed_registry(registry());
    }
    ~Rig() override {
        links.reset();
        source.reset();
        settle();
        helix::AmsState::instance().set_moonraker_api(nullptr);
        backend.reset();
        helix::AmsState::instance().deinit_subjects();
    }

    RegistrySpoolSource::Send send() {
        return [this](st::Call call, json params, RegistrySpoolSource::Reply ok,
                      std::function<void(const std::string&)> fail) {
            st::apply(state, json{{"lanetag_klipper", producer.status()}});
            const std::string method = st::method(state, call);
            const std::string endpoint = method.substr(method.rfind('.') + 1);
            calls.push_back({{"call", endpoint}, {"params", params}});
            if (endpoint == failing) {
                fail("refused");
                return;
            }
            // Answered as the registry stands now, whenever the reply lands.
            const auto reply = producer.call(endpoint, params);
            auto arrive = [reply, ok, fail] { reply.ok ? ok(reply.result) : fail(reply.error); };
            if (holding.count(endpoint) != 0) {
                held.push_back({endpoint, arrive, [fail] { fail("timed out"); }});
            } else {
                arrive();
            }
        };
    }
    /// The oldest held reply of @p endpoint lands, or the call times out.
    void deliver(const std::string& endpoint, bool timed_out = false) {
        for (auto it = held.begin(); it != held.end(); ++it) {
            if (it->endpoint == endpoint) {
                const Held h = *it;
                held.erase(it);
                timed_out ? h.fail() : h.arrive();
                settle();
                return;
            }
        }
        FAIL("no held reply of " << endpoint);
    }
    [[nodiscard]] int count(const std::string& endpoint) const {
        int n = 0;
        for (const auto& c : calls) {
            n += c["call"] == endpoint;
        }
        return n;
    }
    /// Make a spool from its fields, and link slot @p i to it as Add and assign does.
    int add_and_assign(int i) {
        SpoolInfo draft;
        draft.material = "ABS";
        draft.color_hex = "101010";
        draft.initial_weight_g = 1000.0;
        draft.remaining_weight_g = 1000.0;
        int made_id = 0;
        source->create(
            draft,
            [&](const SpoolInfo& made) {
                made_id = made.id;
                helix::AmsState::instance().link_spool_to_slot(i, made, SlotEditOrigin::User);
            },
            [](const std::string& m) { FAIL(m); });
        settle();
        REQUIRE(made_id > 0);
        REQUIRE(slot(i).local_spool_id == made_id);
        return made_id;
    }
    /// The printer connects: the backend reads its records, then the registry is read.
    void connect() {
        if (!backend) {
            backend = std::make_unique<helix::test::RegisteredBackend<BackendT>>(&api);
            (*backend)->begin();
        }
        attach();
    }
    void attach() {
        source = std::make_shared<RegistrySpoolSource>(send());
        links = std::make_unique<LocalSpoolLinks>(send(), source, [this] { return active; });
        publish();
    }
    /// What the tag source's next status brings.
    void publish() {
        st::apply(state, json{{"lanetag_klipper", producer.status()}});
        source->revision_changed(state.registry_revision);
        settle();
    }
    void owner(const std::string& endpoint, const json& params) {
        const auto reply = producer.call(endpoint, params);
        INFO(reply.error);
        REQUIRE(reply.ok);
        publish();
    }
    [[nodiscard]] SlotInfo slot(int i) const {
        return (*backend)->get_slot_info(i);
    }
    /// A person links slot @p i to registry spool @p id.
    void pick(int i, int id, SlotEditOrigin origin = SlotEditOrigin::User) {
        const auto* held = source->held().find(id);
        REQUIRE(held != nullptr);
        REQUIRE(
            helix::AmsState::instance().link_spool_to_slot(i, held->info, origin).error.success());
        settle();
    }
    /// The lane/id pairs told to the owner, in order.
    [[nodiscard]] std::vector<json> told() const {
        std::vector<json> out;
        for (const auto& c : calls) {
            if (c["call"] == "spool_lane") {
                out.push_back(c["params"]);
            }
        }
        return out;
    }
};

using ChangerRig = Rig<Changer>;
using AfcRig = Rig<Afc>;

SpoolInfo spoolman_spool(int id) {
    SpoolInfo s;
    s.id = id;
    s.vendor = "Prusament";
    s.material = "ASA";
    s.color_hex = "112233";
    s.remaining_weight_g = 500.0;
    s.initial_weight_g = 1000.0;
    return s;
}

} // namespace

TEST_CASE_METHOD(ChangerRig, "a lane linked to a registry spool shows and records it, and says so",
                 "[spool_tags][local_spools][lane]") {
    connect();
    pick(1, kRed);

    CHECK(slot(1).local_spool_id == kRed);
    CHECK(slot(1).spoolman_id == 0);
    CHECK(slot(1).material == "PLA");
    CHECK(slot(1).brand == "Polymaker");
    CHECK(slot(1).remaining_weight_g == Catch::Approx(900.0f));
    CHECK(told() == std::vector<json>{{{"lane", "T1"}, {"id", "371"}}});

    const json stored = client.mock_db_get("lane_data", "T1");
    CHECK(stored["spool"] == json{{"tracker", "local"}, {"id", "371"}});
    CHECK(stored["spool_id"].is_null());

    // Read back from Moonraker, the link is the same.
    (*backend)->reread();
    CHECK(slot(1).local_spool_id == kRed);

    SECTION("so does the machine taking the spool out itself") {
        static_cast<helix::AmsBackend&>(**backend).lane_emptied(1, /*keep_identity=*/false);
        helix::AmsState::instance().sync_from_backend();
        settle();
        CHECK(slot(1).local_spool_id == 0);
        CHECK(told().back() == json{{"lane", "T1"}, {"id", nullptr}});
    }
    SECTION("a person unlinking it tells the owner the lane holds none") {
        const SlotInfo before = slot(1);
        SlotInfo after = before;
        after.clear_spoolman_link();
        REQUIRE(helix::AmsState::instance()
                    .commit_slot_edit(1, before, after, SlotEditOrigin::User)
                    .success());
        settle();
        CHECK(slot(1).local_spool_id == 0);
        CHECK(told().back() == json{{"lane", "T1"}, {"id", nullptr}});
        CHECK_FALSE(client.mock_db_get("lane_data", "T1").contains("spool"));
    }
}

TEST_CASE_METHOD(ChangerRig,
                 "binding a lane to a registry spool takes the old catalog pick off its record",
                 "[spool_tags][local_spools][lane]") {
    connect();
    SlotInfo picked = slot(1);
    picked.catalog_id = "sunlu-pla-marble";
    REQUIRE(helix::AmsState::instance()
                .commit_slot_edit(1, slot(1), picked, SlotEditOrigin::User)
                .success());
    settle();
    REQUIRE(client.mock_db_get("lane_data", "T1")["helix_catalog_id"] == "sunlu-pla-marble");

    pick(1, kRed);
    const json stored = client.mock_db_get("lane_data", "T1");
    CHECK(stored["spool"] == json{{"tracker", "local"}, {"id", "371"}});
    CHECK_FALSE(stored.contains("helix_catalog_id"));
}

TEST_CASE_METHOD(ChangerRig, "a lane moved to another registry spool keeps no record of the first",
                 "[spool_tags][local_spools][lane]") {
    connect();
    pick(1, kRed);
    REQUIRE(slot(1).local_spool_id == kRed);
    const auto lane = (**backend).lane_id(1);
    const auto first = helix::ams::lane_sources(lane).spoolman;
    REQUIRE(first.has_value());
    REQUIRE(helix::ams::described_spool(*first) == helix::LinkedSpool::local(kRed));

    pick(1, kBlue);

    CHECK(slot(1).local_spool_id == kBlue);
    CHECK(slot(1).material == "PETG");
    const auto after = helix::ams::lane_sources(lane).spoolman;
    CHECK((!after.has_value() ||
           helix::ams::described_spool(*after) == helix::LinkedSpool::local(kBlue)));
}

TEST_CASE_METHOD(ChangerRig, "a lane holds a registry spool or a Spoolman one, never both",
                 "[spool_tags][local_spools][lane]") {
    connect();
    auto& ams = helix::AmsState::instance();
    pick(0, kRed);
    REQUIRE(ams.link_spool_to_slot(0, spoolman_spool(12), SlotEditOrigin::User).error.success());
    settle();
    CHECK(slot(0).spoolman_id == 12);
    CHECK(slot(0).local_spool_id == 0);
    CHECK(client.mock_db_get("lane_data", "T0")["spool_id"] == 12);
    CHECK_FALSE(client.mock_db_get("lane_data", "T0").contains("spool"));

    pick(0, kBlue);
    CHECK(slot(0).spoolman_id == 0);
    CHECK(slot(0).local_spool_id == kBlue);
    CHECK(client.mock_db_get("lane_data", "T0")["spool_id"].is_null());
}

TEST_CASE_METHOD(ChangerRig, "a spool moved to a second lane leaves the first",
                 "[spool_tags][local_spools][lane]") {
    connect();
    pick(0, kRed);
    pick(2, kRed);
    CHECK(slot(0).local_spool_id == 0);
    CHECK(slot(2).local_spool_id == kRed);
    // The owner takes it out of the old lane itself.
    CHECK(told() ==
          std::vector<json>{{{"lane", "T0"}, {"id", "371"}}, {{"lane", "T2"}, {"id", "371"}}});
    CHECK(producer.registry()["lanes"] == json{{"T2", "371"}});

    SECTION("and into the external spool") {
        SlotInfo bypass;
        apply_spool_to_slot(bypass, source->held().find(kRed)->info);
        helix::AmsState::instance().commit_external_spool_edit(bypass, SlotEditOrigin::User);
        settle();
        CHECK(slot(2).local_spool_id == 0);
        CHECK(told().back() == json{{"lane", "bypass"}, {"id", "371"}});
    }
}

TEST_CASE_METHOD(ChangerRig, "a registry weight reaches the lane, and a lane's the registry",
                 "[spool_tags][local_spools][lane]") {
    connect();
    pick(1, kRed);
    owner("spool_set", {{"id", "371"}, {"set", {{"remaining_weight", 640.0}}}});
    CHECK(slot(1).remaining_weight_g == Catch::Approx(640.0f));
    // What came from the registry is not sent back to it.
    const auto sent = calls.size();
    settle();
    CHECK(calls.size() == sent);

    const SlotInfo before = slot(1);
    SlotInfo after = before;
    after.remaining_weight_g = 300.0f;
    REQUIRE(helix::AmsState::instance()
                .commit_slot_edit(1, before, after, SlotEditOrigin::User)
                .success());
    settle();
    CHECK(source->held().find(kRed)->info.remaining_weight_g == Catch::Approx(300.0));
    CHECK(slot(1).remaining_weight_g == Catch::Approx(300.0f));
    CHECK(told().size() == 1);
}

TEST_CASE_METHOD(ChangerRig, "only a full list without the spool drops a lane's link",
                 "[spool_tags][local_spools][lane]") {
    connect();
    pick(1, kRed);

    SECTION("the registry no longer active") {
        active = false;
        producer.call("spool_delete", {{"id", "371"}});
        publish();
        CHECK(slot(1).local_spool_id == kRed);
        // Active again, the list shows the spool gone.
        active = true;
        links->tick();
        settle();
        CHECK(slot(1).local_spool_id == 0);
    }
    SECTION("a read that fails") {
        failing = "spools";
        producer.call("spool_delete", {{"id", "371"}});
        publish();
        CHECK(slot(1).local_spool_id == kRed);
    }
    SECTION("a list with no spools in it at all") {
        links.reset();
        json empty = registry();
        empty.erase("spool_371");
        empty.erase("spool_372");
        producer.seed_registry(empty);
        attach();
        REQUIRE(source->held().since().has_value());
        CHECK(slot(1).local_spool_id == kRed);
    }
    SECTION("deleted") {
        owner("spool_delete", {{"id", "371"}});
        CHECK(slot(1).local_spool_id == 0);
        CHECK(slot(1).material == "PLA");
        CHECK(slot(1).brand == "Polymaker");
        CHECK(told().size() == 1);
    }
    SECTION("archived") {
        owner("spool_archive", {{"id", "371"}, {"archived", true}});
        CHECK(slot(1).local_spool_id == 0);
        CHECK(slot(1).material == "PLA");
    }
}

TEST_CASE_METHOD(ChangerRig, "a spool made while a list read is out keeps its lane",
                 "[spool_tags][local_spools][lane]") {
    connect();
    holding = {"spools"};
    // Another client's edit starts a read, answered before the new spool exists.
    owner("spool_set", {{"id", "372"}, {"set", {{"remaining_weight", 10.0}}}});
    const int made = add_and_assign(1);

    deliver("spools");
    CHECK(slot(1).local_spool_id == made);

    SECTION("the read that follows lands") {
        while (!held.empty()) {
            deliver("spools");
        }
        REQUIRE(source->held().find(made) != nullptr);
        CHECK(slot(1).local_spool_id == made);
        // Once a list has shown the spool, a list without it drops the link.
        holding.clear();
        owner("spool_delete", {{"id", std::to_string(made)}});
        CHECK(slot(1).local_spool_id == 0);
    }
    SECTION("the read that follows is slow") {
        links->tick();
        links->tick();
        settle();
        CHECK(slot(1).local_spool_id == made);
    }
    SECTION("the read that follows fails") {
        deliver("spools", /*timed_out=*/true);
        CHECK(slot(1).local_spool_id == made);
        holding.clear();
        links->tick();
        settle();
        REQUIRE(source->held().find(made) != nullptr);
        CHECK(slot(1).local_spool_id == made);
    }
}

TEST_CASE_METHOD(ChangerRig, "a spool made while the registry's list cannot be read keeps its lane",
                 "[spool_tags][local_spools][lane]") {
    connect();
    failing = "spools";
    const int made = add_and_assign(1);
    for (int i = 0; i < 3; ++i) {
        links->tick();
        settle();
        CHECK(slot(1).local_spool_id == made);
    }
    failing.clear();
    links->tick();
    settle();
    REQUIRE(source->held().find(made) != nullptr);
    CHECK(slot(1).local_spool_id == made);
}

TEST_CASE_METHOD(ChangerRig, "a lane another screen links to a spool not listed here yet keeps it",
                 "[spool_tags][local_spools][lane]") {
    connect();
    pick(1, kRed);
    const auto record_of = [this](const std::string& id) {
        json record = client.mock_db_get("lane_data", "T1");
        record["spool"]["id"] = id;
        return record;
    };
    SECTION("the spool is new") {
        const auto made = producer.call(
            "spool_set",
            {{"set",
              {{"filament",
                {{"material", "ABS"}, {"density", 1.04}, {"diameter", 1.75}, {"weight", 1000}}}}}});
        INFO(made.error);
        REQUIRE(made.ok);
        const std::string id = made.result["spool"]["id"];
        client.mock_db_set("lane_data", "T1", record_of(id));
        (*backend)->reread();
        REQUIRE(slot(1).local_spool_id == std::stoi(id));

        holding = {"spools"};
        links->tick();
        settle();
        CHECK(slot(1).local_spool_id == std::stoi(id));
        CHECK(client.mock_db_get("lane_data", "T1")["spool"]["id"] == id);
        deliver("spools");
        CHECK(slot(1).local_spool_id == std::stoi(id));
        CHECK(client.mock_db_get("lane_data", "T1")["spool"]["id"] == id);
    }
    SECTION("the registry has no such spool") {
        client.mock_db_set("lane_data", "T1", record_of("399"));
        (*backend)->reread();
        REQUIRE(slot(1).local_spool_id == 399);
        const int reads = count("spools");
        links->tick();
        settle();
        CHECK(slot(1).local_spool_id == 0);
        // One read settled it.
        CHECK(count("spools") == reads + 1);
    }
}

TEST_CASE_METHOD(ChangerRig, "a refused spool_lane keeps the lane and goes again on a change",
                 "[spool_tags][local_spools][lane]") {
    connect();
    failing = "spool_lane";
    pick(1, kRed);
    CHECK(slot(1).local_spool_id == kRed);
    REQUIRE(told().size() == 1);
    links->tick();
    settle();
    CHECK(told().size() == 1);

    failing.clear();
    SECTION("the lane still holds it") {
        owner("spool_set", {{"id", "372"}, {"set", {{"remaining_weight", 10.0}}}});
        CHECK(told().size() == 2);
        CHECK(producer.registry()["lanes"] == json{{"T1", "371"}});
    }
    SECTION("another writer has emptied the lane since") {
        client.mock_db_set("lane_data", "T1", nullptr);
        (*backend)->reread();
        REQUIRE(slot(1).local_spool_id == 0);
        owner("spool_set", {{"id", "372"}, {"set", {{"remaining_weight", 10.0}}}});
        CHECK(told().size() == 1);
    }
}

TEST_CASE_METHOD(ChangerRig, "an answer after the printer is switched changes nothing",
                 "[spool_tags][local_spools]") {
    connect();
    std::function<void(const json&)> late;
    auto slow = std::make_shared<RegistrySpoolSource>(
        [&late](st::Call, json, RegistrySpoolSource::Reply ok,
                std::function<void(const std::string&)>) { late = std::move(ok); });
    links.reset();
    links = std::make_unique<LocalSpoolLinks>(
        [&late](st::Call, json, RegistrySpoolSource::Reply ok,
                std::function<void(const std::string&)>) { late = std::move(ok); },
        slow, [] { return true; });
    bool answered = false;
    links->read_spool(kRed, [&answered](std::optional<SpoolInfo>) { answered = true; });
    REQUIRE(late);
    links.reset();
    late({{"spool", spool(kRed, "PLA", "E63A2E", 0.0)}});
    CHECK_FALSE(answered);
}

TEST_CASE_METHOD(ChangerRig, "a spool is read fresh and only a usable record is linked",
                 "[spool_tags][local_spools]") {
    connect();
    std::optional<std::optional<SpoolInfo>> got;
    const auto read = [&](int id) {
        got.reset();
        links->read_spool(id, [&got](std::optional<SpoolInfo> s) { got = std::move(s); });
        REQUIRE(got);
    };
    read(kRed);
    REQUIRE(*got);
    CHECK((*got)->remaining_weight_g == Catch::Approx(900.0));
    failing = "spool";
    read(kRed); // the held copy
    CHECK(got->has_value());
    read(399);
    CHECK_FALSE(got->has_value());
    failing.clear();
    owner("spool_archive", {{"id", "371"}, {"archived", true}});
    read(kRed);
    CHECK_FALSE(got->has_value());
}

TEST_CASE_METHOD(AfcRig, "a registry spool's id reaches neither Spoolman nor AFC",
                 "[spool_tags][local_spools][afc]") {
    get_printer_state().capabilities_state().set_spoolman_available(true);
    settle();
    connect();
    client.sent.clear();
    api.sent.clear();
    pick(0, kRed);
    const SlotInfo before = slot(0);
    REQUIRE(before.local_spool_id == kRed);
    SlotInfo after = before;
    after.remaining_weight_g = 222.0f;
    REQUIRE(helix::AmsState::instance()
                .commit_slot_edit(0, before, after, SlotEditOrigin::User)
                .success());
    settle();
    SlotInfo bypass;
    apply_spool_to_slot(bypass, source->held().find(kBlue)->info);
    helix::AmsState::instance().commit_external_spool_edit(bypass, SlotEditOrigin::User);
    settle();

    // AFC was told of the filament, so the commands were not simply skipped.
    CHECK_FALSE(api.sent.empty());
    std::string leaked;
    for (const std::string& g : api.sent) {
        if (g.find("SPOOL_ID=3") != std::string::npos) {
            leaked += g + "\n";
        }
    }
    for (const json& c : client.sent) {
        const std::string method = c["method"];
        const std::string text = c.dump();
        const bool names =
            text.find("371") != std::string::npos || text.find("372") != std::string::npos;
        if (names && method.find("spoolman") != std::string::npos) {
            leaked += text + "\n";
        }
    }
    CHECK(leaked == "");
    CHECK(slot(0).spoolman_id == 0);
    CHECK(client.mock_db_get("lane_data", "lane1").is_null());
    get_printer_state().capabilities_state().set_spoolman_available(false);
    settle();
}

TEST_CASE_METHOD(AfcRig, "an AFC lane whose spool leaves tells the owner it holds none",
                 "[spool_tags][local_spools][afc]") {
    connect();
    pick(0, kRed);
    REQUIRE(slot(0).local_spool_id == kRed);
    const size_t told_before = told().size();

    SECTION("the machine takes the spool out") {
        static_cast<helix::AmsBackend&>(**backend).lane_emptied(0, /*keep_identity=*/false);
    }
    SECTION("AFC ejects it with remember_spool off") {
        (*backend)->feed_lane("lane1", {{"remember_spool", false}, {"status", "Loaded"}});
        settle();
        (*backend)->feed_lane("lane1", {{"status", "None"}});
    }
    helix::AmsState::instance().sync_from_backend();
    settle();

    CHECK(slot(0).local_spool_id == 0);
    REQUIRE(told().size() == told_before + 1);
    CHECK(told().back() == json{{"lane", "lane1"}, {"id", nullptr}});
}

TEST_CASE_METHOD(AfcRig, "an AFC lane takes its registry link back from the owner's lane map",
                 "[spool_tags][local_spools][afc]") {
    producer.seed_registry(registry({{"lane2", "371"}}));
    connect();
    CHECK(slot(0).local_spool_id == 0);
    CHECK(slot(1).local_spool_id == kRed);
    CHECK(slot(1).brand == "Polymaker");
    CHECK(slot(1).remaining_weight_g == Catch::Approx(900.0f));
    // The registry said it; it is not told back.
    CHECK(told().empty());

    SECTION("the owner moves it") {
        owner("spool_lane", {{"lane", "lane1"}, {"id", "371"}});
        CHECK(slot(0).local_spool_id == kRed);
        CHECK(slot(1).local_spool_id == 0);
    }
    SECTION("the owner takes it out") {
        owner("spool_lane", {{"lane", "lane2"}, {"id", nullptr}});
        CHECK(slot(1).local_spool_id == 0);
        CHECK(told().empty());
    }
    SECTION("a person's own pick is not undone by a map read before the owner heard") {
        failing = "spool_lane";
        pick(1, kBlue);
        owner("spool_set", {{"id", "371"}, {"set", {{"remaining_weight", 10.0}}}});
        CHECK(slot(1).local_spool_id == kBlue);
        // Nor by a map that moved meanwhile.
        pick(0, kBlue);
        owner("spool_lane", {{"lane", "lane1"}, {"id", "371"}});
        CHECK(slot(0).local_spool_id == kBlue);
    }
    CHECK(source->held().since().has_value());
}

TEST_CASE_METHOD(AfcRig, "a lane map link the backend refuses is not asked for again",
                 "[spool_tags][local_spools][afc]") {
    producer.seed_registry(registry({{"lane2", "371"}}));
    backend = std::make_unique<helix::test::RegisteredBackend<Afc>>(&api);
    (*backend)->begin();
    Afc& afc = **backend;
    const auto passes = [this] {
        for (int i = 0; i < 3; ++i) {
            links->tick();
            settle();
        }
    };
    SECTION("for good") {
        afc.refusal = helix::AmsError(helix::AmsResult::COMMAND_FAILED, "not here", "");
        attach();
        CHECK(afc.edits_asked == 1);
        passes();
        owner("spool_set", {{"id", "372"}, {"set", {{"remaining_weight", 10.0}}}});
        CHECK(afc.edits_asked == 1);
        // Another spool for the lane is another question.
        owner("spool_lane", {{"lane", "lane2"}, {"id", "372"}});
        CHECK(afc.edits_asked == 2);
    }
    SECTION("unless it was only for now") {
        using helix::AmsResult;
        SECTION("busy") {
            afc.refusal = helix::AmsError(AmsResult::BUSY, "not yet", "");
        }
        SECTION("a print holds the printer") {
            afc.refusal = helix::AmsErrorHelper::busy_with_print();
        }
        SECTION("not ready") {
            afc.refusal = helix::AmsError(AmsResult::NOT_INITIALIZED, "not yet", "");
        }
        SECTION("the connection dropped") {
            afc.refusal = helix::AmsError(AmsResult::CONNECTION_LOST, "not yet", "");
        }
        attach();
        CHECK(slot(1).local_spool_id == 0);
        afc.refusal.reset();
        passes();
        CHECK(slot(1).local_spool_id == kRed);
    }
}

TEST_CASE_METHOD(AfcRig, "an AFC lane linked to a Spoolman spool keeps it over the lane map",
                 "[spool_tags][local_spools][afc]") {
    producer.seed_registry(registry({{"lane1", "371"}}));
    backend = std::make_unique<helix::test::RegisteredBackend<Afc>>(&api);
    (*backend)->begin();
    helix::ams::Observation firmware(helix::ams::ObservationSource::Firmware);
    firmware.spoolman_id = 12;
    helix::ams::ingest(backend->lane(0), firmware);
    (*backend)->repaint_slot_from_lane(0);
    REQUIRE(slot(0).spoolman_id == 12);
    api.sent.clear();
    attach();
    // Nothing is asked of AFC that its own link would only undo.
    CHECK(api.sent.empty());
    CHECK(slot(0).spoolman_id == 12);
    CHECK(slot(0).local_spool_id == 0);
}

namespace {

/// A mock client whose calls of one name fail while it is set.
class FailingClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;
    std::string failing;
    std::string forgetting; ///< does what it is asked, and its answer never arrives

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params, helix::SharedCallback<void(const json&)> ok,
        helix::SharedCallback<void(const MoonrakerError&)> fail, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (!failing.empty() && method.find(failing) != std::string::npos) {
            MoonrakerError err;
            err.message = "connection lost";
            fail(err);
            return helix::RequestId{};
        }
        if (!forgetting.empty() && method.find(forgetting) != std::string::npos) {
            const auto lost = fail;
            ok = [lost](const json&) { lost(MoonrakerError::unknown("timed out")); };
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(ok), std::move(fail),
                                                 timeout_ms, silent, intent);
    }
};

/// The app's own tag session on the mock printer serving a registry.
template <typename BackendT> struct Session : LVGLTestFixture {
    helix::ScopedEnv registry{"HELIX_MOCK_LANETAG", "registry"};
    helix::ScopedEnv spoolman{"HELIX_MOCK_SPOOLMAN", nullptr};
    helix::testing::ShutdownFirst<FailingClient> client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPIMock api{client, get_printer_state()};
    std::unique_ptr<helix::test::RegisteredBackend<BackendT>> backend;

    Session() {
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);
        ams.set_moonraker_api(&api);
        get_printer_state().capabilities_state().set_spoolman_available(false);
        st::init_subjects();
        backend = std::make_unique<helix::test::RegisteredBackend<BackendT>>(&api);
        (*backend)->begin();
        st::attach_printer(api);
        frames();
    }
    ~Session() override {
        st::detach_printer();
        settle();
        helix::AmsState::instance().set_moonraker_api(nullptr);
        backend.reset();
        helix::AmsState::instance().deinit_subjects();
    }

    /// The printer's status, until nothing it starts is left to answer.
    void frames() {
        for (int i = 0; i < 4; ++i) {
            json status;
            client.send_jsonrpc("printer.objects.query",
                                {{"objects", {{"lanetag_klipper", nullptr}}}},
                                [&status](const json& r) { status = r["result"]["status"]; });
            st::controller().update_from_status(status);
            settle();
        }
    }
    void scan_onto(int slot, const std::string& uid) {
        client.gcode_script("NFC_TEST_SCAN UID=" + uid + " MATERIAL=PETG COLOR=1E88E5");
        frames();
        REQUIRE(st::controller().pick(slot, "T" + std::to_string(slot)));
        frames();
    }
    [[nodiscard]] SlotInfo slot(int i) const {
        return (*backend)->get_slot_info(i);
    }
    void pick(int i, int id) {
        const auto* spool = helix::registry_spool_source()->held().find(id);
        REQUIRE(spool != nullptr);
        REQUIRE(helix::AmsState::instance()
                    .link_spool_to_slot(i, spool->info, SlotEditOrigin::User)
                    .error.success());
        frames();
    }
    /// The spool the registry's lane map puts in @p lane, 0 for none.
    [[nodiscard]] static int mapped(const std::string& lane) {
        const auto lanes = helix::registry_spool_source()->held().lanes();
        const auto it = lanes.find(lane);
        return it == lanes.end() ? 0 : it->second;
    }
};

using SessionRig = Session<Changer>;
using AfcSessionRig = Session<Afc>;

} // namespace

TEST_CASE_METHOD(AfcSessionRig, "a link change the registry did not hear survives a reconnect",
                 "[spool_tags][local_spools][afc]") {
    std::vector<int> ids;
    for (const auto& [id, record] : helix::registry_spool_source()->held().spools()) {
        if (!record.archived) {
            ids.push_back(id);
        }
    }
    REQUIRE(ids.size() >= 2);
    pick(0, ids[0]);
    REQUIRE(mapped("lane1") == ids[0]);

    client.failing = "spool_lane";
    int want = 0;
    SECTION("another spool picked") {
        want = ids[1];
        pick(0, want);
    }
    SECTION("the spool unlinked") {
        const SlotInfo before = slot(0);
        SlotInfo after = before;
        after.clear_spoolman_link();
        REQUIRE(helix::AmsState::instance()
                    .commit_slot_edit(0, before, after, SlotEditOrigin::User)
                    .success());
        frames();
    }
    REQUIRE(slot(0).local_spool_id == want);
    client.failing.clear();

    // The connection comes back and the printer is discovered again.
    st::attach_printer(api);
    frames();
    CHECK(slot(0).local_spool_id == want);
    CHECK(mapped("lane1") == want);
}

TEST_CASE_METHOD(AfcSessionRig, "what one printer's registry did not hear is not told to the next",
                 "[spool_tags][local_spools][afc]") {
    const auto& spools = helix::registry_spool_source()->held().spools();
    REQUIRE(spools.size() >= 2);
    const int first = spools.begin()->first;
    const int second = std::next(spools.begin())->first;
    pick(0, first);
    client.failing = "spool_lane";
    pick(0, second);
    client.failing.clear();

    st::detach_printer();
    st::attach_printer(api);
    frames();
    CHECK(mapped("lane1") == first);
    CHECK(slot(0).local_spool_id == first);
}

TEST_CASE_METHOD(SessionRig,
                 "a spool source kept past its printer changes no other printer's spools",
                 "[spool_tags][local_spools]") {
    const std::shared_ptr<RegistrySpoolSource> kept = helix::registry_spool_source();
    const int id = kept->held().spools().begin()->first;
    bool removed = false;
    std::string refused;
    const auto remove = [&] {
        kept->remove(id, [&] { removed = true; }, [&](const std::string& m) { refused = m; });
        frames();
    };
    SECTION("the next printer") {
        st::detach_printer();
        st::attach_printer(api);
        frames();
        remove();
        CHECK_FALSE(removed);
        CHECK_FALSE(refused.empty());
        CHECK(helix::registry_spool_source()->held().find(id) != nullptr);
    }
    SECTION("the same printer, reconnected") {
        st::attach_printer(api);
        frames();
        remove();
        CHECK(removed);
        CHECK(helix::registry_spool_source()->held().find(id) == nullptr);
    }
}

TEST_CASE_METHOD(SessionRig, "a registry request still out when its session ends fails, once",
                 "[spool_tags][local_spools][live_save]") {
    const std::shared_ptr<RegistrySpoolSource> source = helix::registry_spool_source();
    const SpoolInfo held = source->held().spools().begin()->second.info;
    SpoolInfo edited = held;
    edited.remaining_weight_g = held.remaining_weight_g - 50.0;
    int saved = 0;
    int failed = 0;
    const std::string method = "printer.lanetag_klipper.spool_set";
    client.defer_next(method);
    source->edit(held, edited, [&] { ++saved; }, [&](const std::string&) { ++failed; });
    settle();
    REQUIRE(failed == 0);

    SECTION("the printer is discovered again") {
        st::attach_printer(api);
    }
    SECTION("another printer") {
        st::detach_printer();
    }
    CHECK(failed == 1);
    client.fire_deferred(method);
    settle();
    CHECK(saved == 0);
    CHECK(failed == 1);
}

TEST_CASE_METHOD(SessionRig, "a weight the registry does not take is said on screen",
                 "[spool_tags][local_spools][live_save]") {
    const int id = helix::registry_spool_source()->held().spools().begin()->first;
    pick(0, id);
    const helix::test::ScopedNoticeCapture notices;
    client.failing = "spool_set";
    const SlotInfo before = slot(0);
    SlotInfo after = before;
    after.remaining_weight_g = before.remaining_weight_g - 100.0f;
    const bool by_user = GENERATE(true, false);
    REQUIRE(helix::AmsState::instance()
                .commit_slot_edit(0, before, after,
                                  by_user ? SlotEditOrigin::User : SlotEditOrigin::Automatic)
                .success());
    settle();
    CHECK(notices.all().size() == (by_user ? 1U : 0U));
}

TEST_CASE_METHOD(SessionRig,
                 "adding again after an answer that never came makes one registry spool",
                 "[spool_tags][local_spools][live_save]") {
    helix::ui::SpoolChange add;
    add.slot_index = 0;
    add.lane_label = "T0";
    add.backend_generation = helix::AmsState::instance().backend_generation();
    add.api = &api;
    add.commit = [](const SlotInfo& info) {
        auto& ams = helix::AmsState::instance();
        ams.commit_slot_edit(0, ams.get_backend()->get_slot_info(0), info);
        return true;
    };
    add.seen = add.base = add.wanted = slot(0);
    add.wanted.material = "ABS";
    add.wanted.brand = "Polymaker";
    add.wanted.color_rgb = 0x12F0A0;
    add.wanted.total_weight_g = add.wanted.remaining_weight_g = 1000.0f;
    add.op = helix::ui::SpoolOp::CreateRegistry;
    const helix::test::ToastLog toasts;
    const std::size_t before = helix::registry_spool_source()->held().spools().size();

    client.forgetting = "spool_set";
    helix::ui::SpoolSaveQueue::instance().submit(add);
    frames();
    REQUIRE_FALSE(helix::ui::SpoolSaveQueue::instance().busy(0));
    REQUIRE(slot(0).local_spool_id == 0);
    client.forgetting.clear();

    helix::ui::SpoolSaveQueue::instance().submit(add);
    frames();
    CHECK(helix::registry_spool_source()->held().spools().size() == before + 1);
    CHECK(slot(0).local_spool_id > 0);
    helix::ui::SpoolSaveQueue::instance().abandon_all();
    helix::ui::SpoolSaveQueue::instance().show_abandoned();
}

TEST_CASE_METHOD(SessionRig, "a scanned tag's spool is remembered, weight and all",
                 "[spool_tags][local_spools]") {
    REQUIRE(helix::registry_spool_source()->held().since().has_value());
    scan_onto(0, "04AABBCCDDEEFF");
    const int id = slot(0).local_spool_id;
    REQUIRE(id > 0);
    CHECK(slot(0).material == "PETG");
    CHECK(slot(0).remaining_weight_g == Catch::Approx(1000.0f));
    // The source hears the tag was used, and the lane shows it as its tag.
    CHECK_FALSE(st::controller().state().pending);
    REQUIRE(st::controller().assigned_scan(0));
    CHECK(st::controller().assigned_scan(0)->uid == "04AABBCCDDEEFF");

    const SlotInfo before = slot(0);
    SlotInfo after = before;
    after.remaining_weight_g = 412.0f;
    REQUIRE(helix::AmsState::instance()
                .commit_slot_edit(0, before, after, SlotEditOrigin::User)
                .success());
    frames();

    // The tag still says a full spool; the registry knows better.
    scan_onto(2, "04AABBCCDDEEFF");
    CHECK(slot(2).local_spool_id == id);
    CHECK(slot(2).remaining_weight_g == Catch::Approx(412.0f));
    CHECK(slot(0).local_spool_id == 0);
}

TEST_CASE_METHOD(SessionRig, "a scanned tag whose registry spool cannot be read goes on unlinked",
                 "[spool_tags][local_spools]") {
    // Its own record and the list both.
    client.failing = "lanetag_klipper.spool";
    scan_onto(0, "04AABBCCDDEEFF");
    CHECK(slot(0).material == "PETG");
    CHECK(slot(0).local_spool_id == 0);
}

TEST_CASE_METHOD(AfcSessionRig, "a scanned tag the lane refuses says so and stays waiting",
                 "[spool_tags][local_spools][afc]") {
    // With and without a registry spool made for it.
    const bool linked = GENERATE(true, false);
    if (!linked) {
        client.failing = "create_spool";
    }
    (*backend)->refusal = helix::AmsError(helix::AmsResult::COMMAND_FAILED, "not here", "Refused");
    client.gcode_script("NFC_TEST_SCAN UID=04AABBCCDDEEFF MATERIAL=PETG COLOR=1E88E5");
    frames();
    std::vector<std::string> errors;
    helix::ui::set_test_notification_error_hook(
        [&errors](const std::string& message) { errors.push_back(message); });
    // A lane the reader does not offer, so this screen places the spool itself.
    REQUIRE(st::controller().pick(0, "lane9"));
    frames();
    helix::ui::clear_test_hooks();
    CHECK((*backend)->edits_asked > 0);
    CHECK(slot(0).material != "PETG");
    CHECK_FALSE(st::controller().assigned_scan(0));
    CHECK(st::controller().state().pending);
    CHECK(errors.size() == 1);
}

TEST_CASE_METHOD(SessionRig, "a reader in the lanes themselves hides the arm-a-slot entries",
                 "[spool_tags]") {
    // The slot menu and the settings page bind to this subject by name.
    lv_subject_t* slot_reader = lv_xml_get_subject(nullptr, "spool_tags_slot_reader");
    REQUIRE(slot_reader != nullptr);
    CHECK(lv_subject_get_int(slot_reader) == 0);
    helix::mock::LanetagMockProducer producer;
    producer.seed({{"contract", "1.1"}, {"slot_reader", true}});
    st::controller().update_from_status({{"lanetag_klipper", producer.status()}});
    settle();
    CHECK(lv_subject_get_int(slot_reader) == 1);
}

TEST_CASE_METHOD(ChangerRig,
                 "a lane on a spool copied to Spoolman follows it, once, and only if "
                 "it still holds the local spool",
                 "[spool_tags][local_spools][lane]") {
    connect();
    auto& ams = helix::AmsState::instance();
    pick(0, kRed);
    pick(1, kBlue);
    // A person links lane 1 to a Spoolman spool before the copy is read.
    REQUIRE(ams.link_spool_to_slot(1, spoolman_spool(12), SlotEditOrigin::User).error.success());
    settle();
    const std::size_t told_before = told().size();
    CHECK(links->holds_local_spool());

    links->repoint({{kRed, 55}, {kBlue, 56}});
    settle();
    CHECK(slot(0).spoolman_id == 55);
    CHECK(slot(0).local_spool_id == 0);
    // Lane 1's newer Spoolman link stands.
    CHECK(slot(1).spoolman_id == 12);
    // The lane keeps what it showed, and the owner is not told: it archived the spool itself.
    CHECK(slot(0).material == "PLA");
    CHECK(told().size() == told_before);
    CHECK_FALSE(links->holds_local_spool());

    // A second pass has nothing left to change.
    links->repoint({{kRed, 99}});
    CHECK(slot(0).spoolman_id == 55);
}
