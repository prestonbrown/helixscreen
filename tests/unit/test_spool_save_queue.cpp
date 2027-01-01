// SPDX-License-Identifier: GPL-3.0-or-later
//
// SpoolSaveQueue without an editor: a confirmed change reaches the spool and lane it was
// made for, or ends in one message that names the lane.

#include "ui_ams_edit_overlay.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_client_subclass.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/toast_log.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_error.h"
#include "ams_lane_nouns.h"
#include "ams_one_lane_per_spool.h"
#include "ams_state.h"
#include "app_globals.h"
#include "display_numbering.h"
#include "external_spool_slot.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "rpc_error_policy.h"
#include "spool_save_queue.h"
#include "spoolman_manager.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

constexpr const char* kProxy = "server.spoolman.proxy";

struct RefusableLanes : AmsBackendMock, IOneLanePerSpool {
    using AmsBackendMock::AmsBackendMock;
    bool refuse = false;
    int refuse_lane = -1;       ///< only this one refuses
    int silent_lane = -1;       ///< takes a write and has yet to answer it
    bool one_lane_only = false; ///< refuses a spool another lane holds, as AFC does
    bool records_ready = true;
    bool take_part = false;       ///< saves an edit but for something the firmware cannot hold
    std::string no_links;         ///< why no spool can be linked at all
    bool clears_to_black = false; ///< reads an emptied lane as black, as Happy Hare does
    std::string link_spool_refusal() const override {
        return no_links;
    }
    std::vector<std::pair<int, int>> writes; ///< lane and the spool written to it
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override {
        bool held_elsewhere = false;
        for (int i = 0; one_lane_only && info.spoolman_id > 0 && i < 4; ++i) {
            held_elsewhere |= i != slot_index && get_slot_info(i).spoolman_id == info.spoolman_id;
        }
        if (refuse || refuse_lane == slot_index || held_elsewhere) {
            return AmsError(AmsResult::WRONG_STATE, "jammed", "jammed", "", slot_index);
        }
        writes.emplace_back(slot_index, info.spoolman_id);
        if (silent_lane == slot_index) {
            return AmsErrorHelper::success();
        }
        SlotInfo kept = info;
        if (clears_to_black && info.material.empty() && info.spoolman_id == 0) {
            kept.color_rgb = 0;
        }
        AmsError taken = AmsBackendMock::apply_user_edit(slot_index, kept);
        if (take_part && taken.success()) {
            taken = AmsError(AmsResult::COMMAND_FAILED, "part", "no such color", "Pick another",
                             slot_index);
            taken.partially_applied = true;
        }
        return taken;
    }
    void* capability(TypeTag tag) override {
        if (one_lane_only && tag == type_tag<IOneLanePerSpool>()) {
            return static_cast<IOneLanePerSpool*>(this);
        }
        return AmsBackendMock::capability(tag);
    }
    bool lane_records_ready() const override {
        return records_ready;
    }
};

/// Spoolman makes the spool it is asked for, and its answer never arrives.
struct ForgetfulClient : helix::testing::MockClientSubclass {
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;
    bool lose_new_spools = false;
    RequestId
    send_jsonrpc(const std::string& method, const nlohmann::json& params,
                 SharedCallback<void(const nlohmann::json&)> ok,
                 SharedCallback<void(const MoonrakerError&)> fail, uint32_t timeout_ms = 0,
                 bool silent = false,
                 std::optional<rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (lose_new_spools && method == kProxy && params.value("request_method", "") == "POST" &&
            params.value("path", "") == "/v1/spool") {
            const auto lost = fail;
            ok = [lost](const nlohmann::json&) { lost(MoonrakerError::unknown("timed out")); };
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(ok), std::move(fail),
                                                 timeout_ms, silent, intent);
    }
};

struct QueueFixture : LVGLTestFixture {
    helix::testing::ShutdownFirst<ForgetfulClient> client;
    MoonrakerAPIMock api;
    RefusableLanes* lanes = nullptr;
    helix::test::ToastLog toasts;
    std::vector<SpoolSaveReport> reports;

    QueueFixture() : api(client, get_printer_state()) {
        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);
        SpoolmanManager::instance().init_subjects();
        SpoolmanManager::clear_identity_cache();
        auto owned = std::make_unique<RefusableLanes>(4);
        lanes = owned.get();
        ams.set_backend(std::move(owned));
        ams.set_moonraker_api(&api);
        get_printer_state().capabilities_state().set_spoolman_available(true);
        client.spoolman_mock().get_mock_spools().clear();
        for (const int id : {7, 9}) {
            SpoolInfo spool;
            spool.id = id;
            spool.filament_id = 3;
            spool.vendor = "Bambu Lab";
            spool.material = "ASA";
            spool.color_hex = "8A949E";
            spool.initial_weight_g = 1000.0;
            spool.remaining_weight_g = 850.0;
            client.spoolman_mock().get_mock_spools().push_back(spool);
        }
        put_in_lane(0, 7);
        toasts.shown.clear();
    }
    ~QueueFixture() override {
        SpoolSaveQueue::instance().abandon_all();
        {
            const helix::test::ToastLog swallowed;
            SpoolSaveQueue::instance().show_abandoned();
        }
        get_printer_state().capabilities_state().set_spoolman_available(false);
        auto& ams = AmsState::instance();
        ams.set_moonraker_api(nullptr);
        ams.clear_backends();
        UpdateQueue::instance().drain();
        ams.deinit_subjects();
        SpoolmanManager::clear_identity_cache();
    }

    void settle() {
        for (int i = 0; i < 10; ++i) {
            UpdateQueue::instance().drain();
        }
    }
    void put_in_lane(int slot, int spool_id, float grams = 850.0f) {
        SlotInfo lane = lanes->get_slot_info(slot);
        lane.spoolman_id = spool_id;
        lane.brand = "Bambu Lab";
        lane.material = "ASA";
        lane.color_rgb = 0x8A949E;
        lane.total_weight_g = 1000.0f;
        lane.remaining_weight_g = grams;
        REQUIRE(helix::test::apply_edit(*lanes, slot, lane).success());
        settle();
    }
    /// A spool no tracker knows, described on @p slot.
    void describe_lane(int slot, const std::string& material, float grams = 500.0f) {
        SlotInfo lane = lanes->get_slot_info(slot);
        lane.clear_spoolman_link();
        lane.brand = "eSUN";
        lane.material = material;
        lane.color_rgb = 0x2050C0;
        lane.total_weight_g = 1000.0f;
        lane.remaining_weight_g = grams;
        REQUIRE(helix::test::apply_edit(*lanes, slot, lane).success());
        settle();
    }
    /// The firmware's late answer to what @p slot was sent.
    void refuse_late(int slot) {
        ams::withdraw_pending(lanes->lane_id(slot), "jammed");
        settle();
    }
    void time_out(int slot) {
        ams::expire_pending(std::chrono::steady_clock::now() + ams::kPendingWriteTimeout +
                                std::chrono::seconds(1),
                            {lanes->lane_id(slot)});
        settle();
    }
    [[nodiscard]] bool archived(int spool_id) {
        const auto& patches = client.spoolman_mock().spool_updates;
        return std::any_of(patches.begin(), patches.end(), [&](const auto& u) {
            return u.spool_id == spool_id && u.patch.value("archived", false);
        });
    }
    /// @p slot as the screens name it; the numbering follows the backend.
    std::string shown_name(int slot) {
        return active_tool_lane_label(lane_noun_for(*lanes, slot), slot);
    }
    SlotInfo lane(int slot) {
        return lanes->get_slot_info(slot);
    }
    /// What a confirm on @p slot builds, with nothing changed yet.
    SpoolChange change_for(int slot, SpoolOp op = SpoolOp::Edit) {
        SpoolChange change;
        change.slot_index = slot;
        change.lane_label = "Gate " + std::to_string(slot + 1);
        change.backend_generation = AmsState::instance().backend_generation();
        change.api = &api;
        change.commit = [slot](const SlotInfo& info) {
            auto& ams = AmsState::instance();
            ams.commit_slot_edit(slot, ams.get_backend()->get_slot_info(slot), info);
            return true;
        };
        change.seen = change.base = change.wanted = lane(slot);
        change.op = op;
        return change;
    }
    SpoolChange weigh(int slot, float grams) {
        SpoolChange change = change_for(slot);
        change.wanted.remaining_weight_g = grams;
        return change;
    }
    /// Submit with an editor open: the report comes here and no toast shows.
    void submit_watched(SpoolChange change) {
        change.on_settled = [this](const SpoolSaveReport& report) {
            reports.push_back(report);
            return true;
        };
        SpoolSaveQueue::instance().submit(std::move(change));
    }
    void submit(SpoolChange change) {
        SpoolSaveQueue::instance().submit(std::move(change));
    }
    std::vector<std::string> messages() const {
        std::vector<std::string> out;
        for (const auto& toast : toasts.shown) {
            out.push_back(toast.message);
        }
        return out;
    }
};

} // namespace

TEST_CASE_METHOD(QueueFixture, "a change for a spool that left the lane writes nothing",
                 "[live_save][ams]") {
    const auto& spoolman = client.spoolman_mock();
    const std::string kept =
        "Gate 1: The spool's record was saved, but a different spool is here now.";
    SECTION("swapped before the change ran") {
        const SpoolChange change = weigh(0, 400.0f);
        put_in_lane(0, 9);
        submit(change);
        settle();
        CHECK(spoolman.weight_updates.empty());
        CHECK(messages() ==
              std::vector<std::string>{"Gate 1: Not saved: a different spool is here now."});
    }
    SECTION("swapped while Spoolman answered") {
        client.defer_next(kProxy);
        submit(weigh(0, 400.0f));
        put_in_lane(0, 9);
        client.fire_deferred(kProxy);
        settle();
        CHECK(messages() == std::vector<std::string>{kept});
    }
    SECTION("swapped while the spool's details saved") {
        SpoolChange change = weigh(0, 400.0f);
        change.details_patch["location"] = "Shelf B";
        client.defer_next(kProxy);
        submit(change);
        put_in_lane(0, 9);
        client.fire_deferred(kProxy);
        settle();
        CHECK(spoolman.weight_updates.empty());
        CHECK(messages() == std::vector<std::string>{kept});
    }
    SECTION("swapped while it waited behind another") {
        client.defer_next(kProxy);
        submit(weigh(0, 500.0f));
        submit(weigh(0, 400.0f));
        put_in_lane(0, 9);
        client.fire_deferred(kProxy);
        settle();
        // The first one's failure drops the second, each with its own message.
        CHECK(messages() ==
              std::vector<std::string>{kept, "Gate 1: the second change was not saved"});
    }
    CHECK(lane(0).spoolman_id == 9);
    CHECK(lane(0).remaining_weight_g == Catch::Approx(850.0f));
}

TEST_CASE_METHOD(QueueFixture, "a printer switch settles every change and says so afterwards",
                 "[live_save][ams]") {
    client.defer_next(kProxy);
    submit(weigh(0, 500.0f));
    submit(weigh(0, 400.0f));
    SpoolSaveQueue::instance().abandon_all();
    CHECK(toasts.shown.empty()); // the screen it would show on is going away
    CHECK_FALSE(SpoolSaveQueue::instance().busy(0));

    client.fire_deferred(kProxy); // an answer for the printer that is gone
    settle();
    CHECK(lane(0).remaining_weight_g == Catch::Approx(850.0f));

    SpoolSaveQueue::instance().show_abandoned();
    const std::string gone = "Gate 1: Not saved: the printer changed.";
    CHECK(messages() == std::vector<std::string>{gone, gone});
    SpoolSaveQueue::instance().show_abandoned();
    CHECK(toasts.shown.size() == 2);
}

TEST_CASE_METHOD(QueueFixture,
                 "firmware that refuses one spool on two lanes gets the old one "
                 "cleared first",
                 "[live_save][ams]") {
    const std::string from = shown_name(2);
    put_in_lane(2, 9, 640.0f);
    toasts.shown.clear();
    lanes->one_lane_only = true;
    SpoolChange change = change_for(0, SpoolOp::Take);
    change.wanted.spoolman_id = 9;

    SECTION("moved") {
        submit_watched(change);
        settle();
        CHECK(reports.at(0).saved);
        CHECK(lane(0).spoolman_id == 9);
        CHECK(lane(2).spoolman_id == 0);
    }
    SECTION("no spool can be linked here: the old lane is never cleared") {
        lanes->no_links = "no Spoolman";
        lanes->writes.clear();
        submit_watched(change);
        settle();
        CHECK(reports.at(0).message == "Not saved: no Spoolman.");
        CHECK(lanes->writes.empty());
        CHECK(lane(2).spoolman_id == 9);
    }
    SECTION("refused: the spool is back where it was") {
        lanes->refuse_lane = 0;
        submit_watched(change);
        settle();
        CHECK_FALSE(reports.at(0).saved);
        CHECK(reports[0].message == "Not saved: jammed.");
        CHECK(lane(0).spoolman_id == 7);
        CHECK(lane(2).spoolman_id == 9);
        CHECK(lane(2).material == "ASA");
        CHECK(lane(2).remaining_weight_g == Catch::Approx(640.0f));
    }
    SECTION("refused, and it cannot be put back: the old lane is named") {
        change.commit = [this](const SlotInfo& info) {
            lanes->refuse = true; // the filament system stops taking writes
            AmsState::instance().commit_slot_edit(0, lane(0), info);
            return true;
        };
        submit_watched(change);
        settle();
        CHECK_FALSE(reports.at(0).saved);
        CHECK(reports[0].message ==
              "Not saved: jammed. The spool could not be put back on " + from + ".");
    }
    CHECK(reports.size() == 1);
}

TEST_CASE_METHOD(QueueFixture, "a weight confirmed behind a pick goes to the spool picked",
                 "[live_save][ams]") {
    SpoolChange take = change_for(0, SpoolOp::Take);
    take.wanted.spoolman_id = 9;
    SpoolChange weight = change_for(0);
    weight.base = weight.wanted = take.wanted; // the form already shows the pick
    weight.wanted.remaining_weight_g = 400.0f;
    client.defer_next(kProxy);
    submit_watched(weigh(0, 500.0f)); // holds both of them in the queue
    submit(take);
    submit_watched(weight);
    client.fire_deferred(kProxy);
    settle();
    REQUIRE(reports.size() == 2);
    CHECK(reports[1].saved);
    CHECK(lane(0).spoolman_id == 9);
    CHECK(lane(0).remaining_weight_g == Catch::Approx(400.0f));
    REQUIRE(client.spoolman_mock().weight_updates.size() == 2);
    CHECK(client.spoolman_mock().weight_updates.back().spool_id == 9);
}

TEST_CASE_METHOD(QueueFixture, "filament used while a change waits is kept", "[live_save][ams]") {
    // The change touches the spool size only; a print moved the weight meanwhile.
    SpoolChange change = change_for(0);
    change.wanted.total_weight_g = 750.0f;
    client.defer_next(kProxy);
    put_in_lane(0, 7, 600.0f);
    submit_watched(change);
    client.fire_deferred(kProxy);
    settle();
    REQUIRE(reports.size() == 1);
    CHECK(reports[0].saved);
    CHECK(lane(0).total_weight_g == Catch::Approx(750.0f));
    CHECK(lane(0).remaining_weight_g == Catch::Approx(600.0f));
}

TEST_CASE_METHOD(QueueFixture, "a described spool that ran out before its edit ran takes it",
                 "[live_save][ams]") {
    describe_lane(1, "PLA");
    SpoolChange change = change_for(1);
    change.wanted.brand = "Polymaker";
    lanes->force_slot_status(1, SlotStatus::EMPTY);
    submit_watched(change);
    settle();
    REQUIRE(reports.size() == 1);
    CHECK(reports[0].saved);
    CHECK(lane(1).brand == "Polymaker");
}

TEST_CASE_METHOD(QueueFixture, "details held back by an offline Spoolman are said to be unsaved",
                 "[live_save][ams]") {
    get_printer_state().capabilities_state().set_spoolman_available(false);
    settle();
    SpoolChange change = weigh(0, 400.0f);
    change.details_held_back = true;
    submit(change);
    settle();
    CHECK(lane(0).remaining_weight_g == Catch::Approx(400.0f));
    CHECK(messages() ==
          std::vector<std::string>{"Gate 1: Saved on this printer only: Spoolman is offline."});
}

TEST_CASE_METHOD(QueueFixture, "a change counts, and archives, once the printer confirms it",
                 "[live_save][ams][clear_spool]") {
    const bool clearing = GENERATE(true, false); // else a weight on a spool no tracker knows
    CAPTURE(clearing);
    const int slot = clearing ? 0 : 1;
    if (!clearing) {
        describe_lane(1, "PLA");
    }
    SpoolChange change = clearing ? change_for(0, SpoolOp::Clear) : weigh(1, 300.0f);
    if (clearing) {
        change.archive = LinkedSpool::spoolman(7);
    }
    bool confirmed = false;
    lanes->silent_lane = slot;
    submit_watched(change);
    settle();
    CHECK(reports.empty());
    CHECK_FALSE(archived(7));
    SECTION("confirmed") {
        confirmed = true;
        ams::acknowledge_pending(lanes->lane_id(slot));
        settle();
    }
    SECTION("refused later") {
        refuse_late(slot);
        CHECK((clearing || reports.at(0).message.find("jammed") != std::string::npos));
    }
    SECTION("never answered") {
        time_out(slot);
        CHECK_FALSE(reports.at(0).message.empty());
    }
    REQUIRE(reports.size() == 1);
    CHECK(reports[0].saved == confirmed);
    CHECK(archived(7) == (clearing && confirmed));
    CHECK_FALSE(SpoolSaveQueue::instance().busy(slot));
}

TEST_CASE_METHOD(QueueFixture, "an external spool the printer does not take leaves its lane alone",
                 "[live_save][ams][external_spool]") {
    put_in_lane(2, 9);
    toasts.shown.clear();
    SpoolChange take = change_for(0, SpoolOp::Take);
    take.slot_index = kExternalSpoolSlot;
    take.lane_label = "External";
    take.seen = take.base = AmsState::instance().get_external_spool_info().value_or(SlotInfo{});
    take.wanted = lane(2);
    take.commit = [](const SlotInfo& info) {
        AmsState::instance().commit_external_spool_edit(info);
        ams::withdraw_pending(ams::kBypassLaneId, "the record was refused");
        return true;
    };
    submit_watched(take);
    settle();
    REQUIRE(reports.size() == 1);
    CHECK_FALSE(reports[0].saved);
    CHECK(lane(2).spoolman_id == 9);
}

TEST_CASE_METHOD(QueueFixture, "the lane a spool leaves is not written behind the move",
                 "[live_save][ams]") {
    const std::string from = shown_name(2);
    put_in_lane(2, 9, 640.0f);
    lanes->one_lane_only = true; // the old lane is cleared first
    SpoolChange take = change_for(0, SpoolOp::Take);
    take.wanted.spoolman_id = 9;
    lanes->silent_lane = 0;
    submit_watched(take);
    settle();
    REQUIRE(reports.empty());
    REQUIRE(lane(2).spoolman_id == 0);
    CHECK(SpoolSaveQueue::instance().busy(2)); // a change for it waits

    SECTION("another spool was described there meanwhile: it stays") {
        describe_lane(2, "PETG");
        refuse_late(0);
        REQUIRE(reports.size() == 1);
        CHECK(reports[0].message.find(from) != std::string::npos);
        CHECK(lane(2).material == "PETG");
        CHECK(lane(2).spoolman_id == 0);
    }
    SECTION("still as cleared: the spool is back") {
        refuse_late(0);
        REQUIRE(reports.size() == 1);
        CHECK(lane(2).spoolman_id == 9);
        CHECK(lane(2).remaining_weight_g == Catch::Approx(640.0f));
    }
    CHECK_FALSE(reports[0].saved);
    CHECK_FALSE(SpoolSaveQueue::instance().busy(2));
}

TEST_CASE_METHOD(QueueFixture,
                 "a spool put in the new lane while the old one is cleared stays, and the move "
                 "goes back",
                 "[live_save][ams]") {
    put_in_lane(2, 9, 640.0f);
    lanes->one_lane_only = true; // the old lane is cleared first
    SpoolChange take = change_for(0, SpoolOp::Take);
    take.wanted = lane(2);
    const std::uint64_t filed = ams::pending_filings(lanes->lane_id(2));
    lanes->silent_lane = 2;
    submit_watched(take);
    settle();
    REQUIRE(reports.empty());

    lanes->silent_lane = -1;
    put_in_lane(0, 55); // another client
    SlotInfo emptied = lane(2);
    emptied.clear_spoolman_link();
    emptied.material.clear();
    REQUIRE(helix::test::apply_edit(*lanes, 2, emptied).success());
    ams::acknowledge_pending(lanes->lane_id(2));
    settle();
    REQUIRE(ams::pending_filings(lanes->lane_id(2)) > filed);

    REQUIRE(reports.size() == 1);
    CHECK_FALSE(reports[0].saved);
    CHECK(reports[0].message.find("different spool") != std::string::npos);
    CHECK(lane(0).spoolman_id == 55);
    CHECK(lane(2).spoolman_id == 9);
    CHECK(lane(2).remaining_weight_g == Catch::Approx(640.0f));
}

TEST_CASE_METHOD(QueueFixture, "an external spool whose clear fails is still there, and said",
                 "[live_save][ams][external_spool][clear_spool]") {
    SlotInfo spool = lane(0);
    spool.spoolman_id = 9;
    AmsState::instance().commit_external_spool_edit(spool);
    settle();
    const auto held = [] {
        return AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).spoolman_id;
    };
    REQUIRE(held() == 9);
    SpoolChange clear = change_for(0, SpoolOp::Clear);
    clear.slot_index = kExternalSpoolSlot;
    clear.seen = clear.base = *AmsState::instance().get_external_spool_info();
    clear.archive = LinkedSpool::spoolman(9);

    client.defer_next("server.database.delete_item");
    submit_watched(clear);
    settle();
    REQUIRE(reports.empty()); // not cleared until Moonraker says so
    CHECK_FALSE(AmsState::instance().get_external_spool_info().has_value());
    SECTION("refused") {
        client.fire_deferred_error("server.database.delete_item",
                                   MoonrakerError::unknown("database is read-only"));
        settle();
        REQUIRE(reports.size() == 1);
        CHECK_FALSE(reports[0].saved);
        CHECK(reports[0].message.find("read-only") != std::string::npos);
        CHECK(held() == 9);
        CHECK(reports[0].lane.spoolman_id == 9);
        CHECK_FALSE(archived(9));
    }
    SECTION("the host changes first: the next printer is not given this spool") {
        client.defer_next("server.database.get_item"); // its own records are not read yet
        AmsState::instance().clear_backends();
        settle();
        CHECK_FALSE(AmsState::instance().get_external_spool_info().has_value());
    }
    SECTION("taken") {
        client.fire_deferred("server.database.delete_item");
        settle();
        REQUIRE(reports.size() == 1);
        CHECK(reports[0].saved);
        CHECK(held() == 0);
        CHECK(archived(9));
    }
}

TEST_CASE_METHOD(QueueFixture, "adding again after an answer that never came makes one spool",
                 "[live_save][ams]") {
    describe_lane(1, "PETG", 1000.0f);
    client.spoolman_mock().next_created_spool_id = 500;
    SpoolChange add = change_for(1, SpoolOp::CreateSpoolman);
    add.wanted.brand = "Polymaker";
    const auto& made = client.spoolman_mock().created_spools;

    client.lose_new_spools = true;
    submit_watched(add);
    settle();
    REQUIRE(reports.size() == 1);
    CHECK_FALSE(reports[0].saved);
    REQUIRE(made.size() == 1);
    client.lose_new_spools = false;

    SECTION("the spool it made is found") {
        submit_watched(add);
        settle();
        CHECK(made.size() == 1);
        REQUIRE(reports.size() == 2);
        CHECK(reports[1].saved);
        CHECK(reports[1].created.spoolman_id == 500);
        CHECK(lane(1).spoolman_id == 500);
    }
    SECTION("filament was used, or the size corrected, before the retry") {
        add.wanted.remaining_weight_g = 240.0f;
        add.wanted.total_weight_g = 250.0f;
        add.details_patch = {{"spool_weight", 180.0}};
        submit_watched(add);
        settle();
        CHECK(made.size() == 1);
        CHECK(lane(1).spoolman_id == 500);
        CHECK(lane(1).remaining_weight_g == Catch::Approx(240.0f));
        // Spoolman's record has the weight of the retry, not of the try that was lost.
        const auto& spools = client.spoolman_mock().get_mock_spools();
        const auto it = std::find_if(spools.begin(), spools.end(),
                                     [](const SpoolInfo& s) { return s.id == 500; });
        REQUIRE(it != spools.end());
        CHECK(it->remaining_weight_g == Catch::Approx(240.0));
        CHECK(it->initial_weight_g == Catch::Approx(250.0));
        CHECK(it->spool_weight_g == Catch::Approx(180.0));
    }
    SECTION("otherwise a second spool is made") {
        const int why = GENERATE(0, 1, 2, 3);
        CAPTURE(why);
        if (why == 0) { // it was not made: an older one like it, held elsewhere, is left alone
            client.spoolman_mock().get_mock_spools().back().id = 6;
            put_in_lane(3, 6);
        } else if (why == 1) { // another lane took it meanwhile
            put_in_lane(3, 500);
        } else if (why == 2) { // the form now describes another spool
            add.wanted.color_rgb = 0xC02020;
        } else { // it was not made: one like it holding other weights is the user's own
            client.spoolman_mock().get_mock_spools().back().remaining_weight_g =
                0.0; // emptied: never offered either
            add.wanted.remaining_weight_g = 300.0f;
        }
        client.spoolman_mock().next_created_spool_id = 501;
        submit_watched(add);
        settle();
        CHECK(made.size() == 2);
        CHECK(lane(1).spoolman_id == 501);
        if (why == 3) {
            const auto& spools = client.spoolman_mock().get_mock_spools();
            const auto own = std::find_if(spools.begin(), spools.end(),
                                          [](const SpoolInfo& s) { return s.id == 500; });
            REQUIRE(own != spools.end());
            CHECK(own->remaining_weight_g == Catch::Approx(0.0));
        }
    }
}

TEST_CASE_METHOD(QueueFixture, "a new brand and filament are made once over a retry",
                 "[live_save][ams]") {
    describe_lane(1, "PETG", 1000.0f);
    client.spoolman_mock().next_created_spool_id = 500;
    SpoolChange add = change_for(1, SpoolOp::CreateSpoolman);
    add.wanted.brand = "Push Plastic";
    add.record_name = "Matte Black";
    const auto& mock = client.spoolman_mock();

    client.lose_new_spools = true;
    submit_watched(add);
    settle();
    client.lose_new_spools = false;
    submit_watched(add);
    settle();

    CHECK(mock.created_vendors.size() == 1);
    REQUIRE(mock.created_filaments.size() == 1);
    CHECK(mock.created_filaments[0]["name"] == "Matte Black");
    CHECK(mock.created_spools.size() == 1);
    CHECK(lane(1).spoolman_id == 500);

    // Another filament of that brand, typed in another case, goes under the same vendor.
    describe_lane(2, "ABS");
    client.spoolman_mock().next_created_spool_id = 501;
    SpoolChange other = change_for(2, SpoolOp::CreateSpoolman);
    other.wanted.brand = "PUSH   plastic";
    submit_watched(other);
    settle();
    CHECK(mock.created_vendors.size() == 1);
    CHECK(mock.created_filaments.size() == 2);
}

TEST_CASE_METHOD(QueueFixture, "a new coaxial translucent spool sends every color and how they run",
                 "[live_save][ams]") {
    describe_lane(1, "PLA", 1000.0f);
    SpoolChange add = change_for(1, SpoolOp::CreateSpoolman);
    add.wanted.brand = "Push Plastic";
    add.wanted.color_rgb = 0xFF0000;
    add.wanted.multi_color_hexes = "#FF0000,#0000FF";
    add.wanted.color_mode = "coaxial";
    add.wanted.translucent = true;
    submit_watched(add);
    settle();

    const auto& made = client.spoolman_mock().created_filaments;
    REQUIRE(made.size() == 1);
    CHECK(made[0]["multi_color_hexes"] == "FF000080,0000FF80");
    CHECK(made[0]["multi_color_direction"] == "coaxial");
}

TEST_CASE_METHOD(QueueFixture, "a spool Spoolman already has is offered before a new one is made",
                 "[live_save][ams][spool_match]") {
    // The dialog is the app's XML; the theme behind it initializes with no screen up.
    lv_obj_delete(m_test_screen);
    m_test_screen = nullptr;
    XMLTestFixture::setup_global_xml_registrations_once();
    create_test_screen();
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/modal_dialog.xml") == LV_RESULT_OK);
    helix::ui::modal_init_subjects();
    describe_lane(1, "PETG", 500.0f);
    SpoolInfo have;
    have.id = 6;
    have.filament_id = 40;
    have.initial_weight_g = 1000.0;
    have.remaining_weight_g = 620.0;
    client.spoolman_mock().get_mock_spools().push_back(have);
    client.spoolman_mock().next_created_spool_id = 500;
    SpoolChange add = change_for(1, SpoolOp::CreateSpoolman);
    add.wanted.brand = "eSUN";
    add.chosen_filament_id = 40;
    submit_watched(add);
    settle();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    REQUIRE(reports.empty());
    const auto& created = client.spoolman_mock().created_spools;

    const int answer = GENERATE(0, 1, 2); // Use, New spool, dismissed
    CAPTURE(answer);
    if (answer == 2) {
        helix::test::dismiss_top_modal();
    } else {
        helix::test::answer_top_modal(answer == 0 ? "btn_primary" : "btn_secondary");
    }
    settle();
    REQUIRE(reports.size() == 1);
    CHECK(reports[0].saved == (answer != 2));
    CHECK(reports[0].declined == (answer == 2));
    CHECK(lane(1).spoolman_id == (answer == 0 ? 6 : answer == 1 ? 500 : 0));
    REQUIRE(created.size() == (answer == 1 ? 1u : 0u));
    if (answer == 0) {
        CHECK(lane(1).remaining_weight_g == Catch::Approx(620.0f));
    } else if (answer == 1) {
        CHECK(created[0]["filament_id"] == 40);
    }
}

TEST_CASE_METHOD(QueueFixture, "a change waiting for a lane that took another spool is refused",
                 "[live_save][ams]") {
    lanes->silent_lane = 0;
    submit_watched(weigh(0, 500.0f));
    submit_watched(weigh(0, 400.0f));
    settle();
    lanes->silent_lane = -1;
    put_in_lane(0, 9, 900.0f); // the printer links another spool while the first is out
    ams::acknowledge_pending(lanes->lane_id(0));
    settle();
    REQUIRE(reports.size() == 2);
    CHECK(reports[1].other_spool);
    CHECK(lane(0).spoolman_id == 9);
    CHECK(lane(0).remaining_weight_g == Catch::Approx(900.0f));
}

TEST_CASE_METHOD(QueueFixture, "a spool moved from another lane takes what is left on it now",
                 "[live_save][ams]") {
    const std::string from = shown_name(2);
    lanes->clears_to_black = true;
    put_in_lane(2, 9, 640.0f);
    SpoolChange take = change_for(0, SpoolOp::Take);
    take.wanted.spoolman_id = 9;
    take.wanted.remaining_weight_g = 700.0f; // as the spool list read it
    take.announce = true;
    submit(take);
    settle();
    CHECK(lane(0).spoolman_id == 9);
    CHECK(lane(0).remaining_weight_g == Catch::Approx(640.0f));

    SECTION("Undo gives the old lane its spool once the new one has answered") {
        lanes->silent_lane = 0;
        lanes->writes.clear();
        REQUIRE(helix::ui::fire_last_toast_action());
        settle();
        CHECK(lanes->writes == std::vector<std::pair<int, int>>{{0, 7}});
        ams::acknowledge_pending(lanes->lane_id(0));
        settle();
        CHECK(lane(2).spoolman_id == 9);
        CHECK(lane(2).remaining_weight_g == Catch::Approx(640.0f));
    }
    SECTION("Undo does not bring back a spool another lane holds by now") {
        put_in_lane(1, 7);
        REQUIRE(helix::ui::fire_last_toast_action());
        settle();
        CHECK(lane(0).spoolman_id == 9);
        CHECK(lane(2).spoolman_id == 0);
    }
    SECTION("Undo touches neither lane once the old one was filled again") {
        describe_lane(2, "PETG");
        toasts.shown.clear();
        REQUIRE(helix::ui::fire_last_toast_action());
        settle();
        CHECK(lane(0).spoolman_id == 9);
        CHECK(lane(2).material == "PETG");
        REQUIRE(messages().size() == 1);
        CHECK(messages()[0].find(from) != std::string::npos);
    }
}

TEST_CASE_METHOD(QueueFixture, "the external spool moves to a lane, and Undo puts both back",
                 "[live_save][ams][external_spool]") {
    SlotInfo spool = lane(0);
    spool.spoolman_id = 9;
    AmsState::instance().commit_external_spool_edit(spool);
    settle();
    SpoolChange take = change_for(0, SpoolOp::Take);
    take.wanted.spoolman_id = 9;
    take.announce = true;
    submit(take);
    settle();
    const auto external = [] {
        return AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).spoolman_id;
    };
    CHECK(lane(0).spoolman_id == 9);
    CHECK(external() == 0);
    REQUIRE(helix::ui::fire_last_toast_action());
    settle();
    CHECK(lane(0).spoolman_id == 7);
    CHECK(external() == 9);
}

TEST_CASE_METHOD(QueueFixture, "a printer switch midway through a move names the emptied lane",
                 "[live_save][ams]") {
    put_in_lane(2, 9);
    toasts.shown.clear();
    lanes->one_lane_only = true;
    SpoolChange take = change_for(0, SpoolOp::Take);
    take.wanted.spoolman_id = 9;
    const std::string from = shown_name(2);
    lanes->silent_lane = 0;
    submit(take);
    settle();
    REQUIRE(lane(2).spoolman_id == 0);
    SpoolSaveQueue::instance().abandon_all();
    SpoolSaveQueue::instance().show_abandoned();
    REQUIRE(messages().size() == 1);
    CHECK(messages()[0].find(from) != std::string::npos);
}
