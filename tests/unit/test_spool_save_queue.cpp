// SPDX-License-Identifier: GPL-3.0-or-later
//
// SpoolSaveQueue without an editor: a confirmed change reaches the spool and lane it was
// made for, or ends in one message that names the lane.

#include "ui_ams_edit_overlay.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_client_subclass.h"
#include "../test_helpers/toast_log.h"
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
    bool take_part = false; ///< saves an edit but for something the firmware cannot hold
    std::string no_links;   ///< why no spool can be linked at all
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
        AmsError taken = AmsBackendMock::apply_user_edit(slot_index, info);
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

TEST_CASE_METHOD(QueueFixture, "a second change for a lane runs after the first, over its result",
                 "[live_save][ams]") {
    client.defer_next(kProxy);
    submit_watched(weigh(0, 500.0f));
    SpoolChange second = change_for(0);
    second.base.remaining_weight_g = second.wanted.remaining_weight_g = 500.0f;
    second.wanted.total_weight_g = 750.0f;
    submit_watched(second);
    settle();
    CHECK(reports.empty());
    CHECK(SpoolSaveQueue::instance().busy(0));
    CHECK_FALSE(SpoolSaveQueue::instance().busy(1));

    client.fire_deferred(kProxy);
    settle();
    REQUIRE(reports.size() == 2);
    CHECK(reports[0].saved);
    CHECK(reports[0].more_waiting);
    CHECK(reports[1].saved);
    CHECK_FALSE(reports[1].more_waiting);
    CHECK(lane(0).remaining_weight_g == Catch::Approx(500.0f));
    CHECK(lane(0).total_weight_g == Catch::Approx(750.0f));
    CHECK_FALSE(SpoolSaveQueue::instance().busy(0));
}

TEST_CASE_METHOD(QueueFixture, "a change for a spool that left the lane writes nothing",
                 "[live_save][ams]") {
    const auto& spoolman = client.spoolman_mock();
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
        CHECK(messages() == std::vector<std::string>{"Gate 1: The spool's record was saved, but a "
                                                     "different spool is here now."});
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
        CHECK(messages() == std::vector<std::string>{"Gate 1: The spool's record was saved, but a "
                                                     "different spool is here now."});
    }
    SECTION("swapped while it waited behind another") {
        client.defer_next(kProxy);
        submit(weigh(0, 500.0f));
        submit(weigh(0, 400.0f));
        put_in_lane(0, 9);
        client.fire_deferred(kProxy);
        settle();
        // The first one's failure drops the second, each with its own message.
        CHECK(messages() == std::vector<std::string>{"Gate 1: The spool's record was saved, but a "
                                                     "different spool is here now.",
                                                     "Gate 1: the second change was not saved"});
    }
    CHECK(lane(0).spoolman_id == 9);
    CHECK(lane(0).remaining_weight_g == Catch::Approx(850.0f));
}

TEST_CASE_METHOD(QueueFixture, "a change that fails with no editor open names its lane",
                 "[live_save][ams]") {
    SECTION("Spoolman does not answer") {
        client.fail_next(kProxy, MoonrakerError::unknown("unreachable"));
        submit(weigh(0, 400.0f));
        settle();
        CHECK(messages() == std::vector<std::string>{"Gate 1: Couldn't save to Spoolman. Nothing "
                                                     "changed on this printer."});
    }
    SECTION("the filament system refuses") {
        lanes->refuse = true;
        SpoolChange change = change_for(0, SpoolOp::Unlink);
        change.wanted.clear_spoolman_link();
        submit(change);
        settle();
        CHECK(messages() == std::vector<std::string>{"Gate 1: Not saved: jammed."});
    }
    CHECK(lane(0).spoolman_id == 7);
    CHECK(lane(0).remaining_weight_g == Catch::Approx(850.0f));
    CHECK_FALSE(SpoolSaveQueue::instance().busy(0));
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

TEST_CASE_METHOD(QueueFixture, "a change confirmed on another printer is not written here",
                 "[live_save][ams]") {
    SpoolChange change = weigh(0, 400.0f);
    change.backend_generation += 1;
    submit(change);
    settle();
    CHECK(client.spoolman_mock().weight_updates.empty());
    CHECK(lane(0).remaining_weight_g == Catch::Approx(850.0f));
    CHECK(messages() == std::vector<std::string>{"Gate 1: Not saved: the printer changed."});
}

TEST_CASE_METHOD(QueueFixture, "a spool taken into a lane leaves the one that held it",
                 "[live_save][ams]") {
    put_in_lane(2, 9);
    SpoolChange change = change_for(0, SpoolOp::Take);
    change.wanted.spoolman_id = 9;
    submit_watched(change);
    settle();
    REQUIRE(reports.size() == 1);
    CHECK(reports[0].saved);
    CHECK(reports[0].message.empty());
    CHECK(lane(0).spoolman_id == 9);
    CHECK(lane(2).spoolman_id == 0);
    CHECK(lane(2).material.empty());
}

TEST_CASE_METHOD(QueueFixture, "a spool moves only once its new lane holds it",
                 "[live_save][ams]") {
    const std::string from = shown_name(2);
    put_in_lane(2, 9, 640.0f);
    toasts.shown.clear();
    SpoolChange change = change_for(0, SpoolOp::Take);
    change.wanted.spoolman_id = 9;
    lanes->writes.clear();
    using Writes = std::vector<std::pair<int, int>>;

    SECTION("the new lane is written first") {
        submit(change);
        settle();
        CHECK(lanes->writes == Writes{{0, 9}, {2, 0}});
    }
    SECTION("the new lane refuses: the old one was never touched") {
        lanes->refuse_lane = 0;
        submit(change);
        settle();
        CHECK(lanes->writes.empty());
        CHECK(lane(0).spoolman_id == 7);
        CHECK(lane(2).spoolman_id == 9);
        CHECK(messages() == std::vector<std::string>{"Gate 1: Not saved: jammed."});
    }
    SECTION("the old lane cannot be cleared: it is named") {
        lanes->refuse_lane = 2;
        submit(change);
        settle();
        CHECK(lane(0).spoolman_id == 9);
        CHECK(lane(2).spoolman_id == 9);
        REQUIRE_FALSE(messages().empty());
        CHECK(messages().back() ==
              "Gate 1: Saved, but " + from + " could not be cleared and still shows this spool.");
    }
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
        REQUIRE(reports.size() == 1);
        CHECK(reports[0].saved);
        CHECK(lane(0).spoolman_id == 9);
        CHECK(lane(2).spoolman_id == 0);
    }
    SECTION("no spool can be linked here: the old lane is never cleared") {
        lanes->no_links = "no Spoolman";
        lanes->writes.clear();
        submit_watched(change);
        settle();
        REQUIRE(reports.size() == 1);
        CHECK(reports[0].message == "Not saved: no Spoolman.");
        CHECK(lanes->writes.empty());
        CHECK(lane(2).spoolman_id == 9);
    }
    SECTION("refused: the spool is back where it was") {
        lanes->refuse_lane = 0;
        submit_watched(change);
        settle();
        REQUIRE(reports.size() == 1);
        CHECK_FALSE(reports[0].saved);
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
        REQUIRE(reports.size() == 1);
        CHECK_FALSE(reports[0].saved);
        CHECK(reports[0].message ==
              "Not saved: jammed. The spool could not be put back on " + from + ".");
    }
}

TEST_CASE_METHOD(QueueFixture, "a write refused before anything is filed is not taken as saved",
                 "[live_save][ams]") {
    SpoolChange change = change_for(0, SpoolOp::Unlink);
    change.wanted.clear_spoolman_link();
    lanes->records_ready = false;
    submit_watched(change);
    settle();
    REQUIRE(reports.size() == 1);
    CHECK_FALSE(reports[0].saved);
    CHECK(lane(0).spoolman_id == 7);
}

TEST_CASE_METHOD(QueueFixture, "a spool swapped on a dryer or filament list place is left alone",
                 "[live_save][ams]") {
    // A place outside the lanes reads through its owner, not the filament system.
    SlotInfo place = lane(0);
    int commits = 0;
    bool place_is_there = true;
    SpoolChange change = change_for(0);
    change.slot_index = AmsEditOverlay::kSpoolTargetSlot;
    change.lane_label = "Dryer 1";
    change.read_target = [&place] { return place; };
    change.commit = [&](const SlotInfo& info) {
        ++commits;
        place = info;
        return place_is_there;
    };
    change.seen = change.base = change.wanted = place;
    change.wanted.remaining_weight_g = 400.0f;

    SECTION("same spool: saved to the place, no lane written") {
        lanes->writes.clear();
        submit(change);
        settle();
        CHECK(commits == 1);
        CHECK(place.remaining_weight_g == Catch::Approx(400.0f));
        CHECK(lanes->writes.empty());
        CHECK(messages().empty());
    }
    SECTION("the place went away: not saved, and it is named") {
        place_is_there = false;
        submit(change);
        settle();
        REQUIRE(messages().size() == 1);
        CHECK(messages()[0].find("no longer there") != std::string::npos);
    }
    SECTION("swapped: nothing written, and the place is named") {
        place.spoolman_id = 9;
        submit(change);
        settle();
        CHECK(commits == 0);
        CHECK(client.spoolman_mock().weight_updates.empty());
        CHECK(messages() ==
              std::vector<std::string>{"Dryer 1: Not saved: a different spool is here now."});
    }
    SECTION("a spool a lane holds stays in that lane when put in the place") {
        put_in_lane(2, 9);
        change.op = SpoolOp::Take;
        change.wanted.spoolman_id = 9;
        submit(change);
        settle();
        CHECK(place.spoolman_id == 9);
        CHECK(lane(2).spoolman_id == 9);
    }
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

TEST_CASE_METHOD(QueueFixture, "a spool put into a lane just cleared is linked",
                 "[live_save][ams]") {
    submit_watched(change_for(0, SpoolOp::Clear));
    settle();
    REQUIRE(reports.size() == 1);
    REQUIRE(reports[0].saved);
    CHECK(lane(0).spoolman_id == 0);

    SpoolChange take = change_for(0, SpoolOp::Take);
    take.seen = take.base = reports[0].lane;
    take.wanted.spoolman_id = 9;
    submit_watched(take);
    settle();
    REQUIRE(reports.size() == 2);
    CHECK(reports[1].saved);
    CHECK(lane(0).spoolman_id == 9);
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

TEST_CASE_METHOD(QueueFixture, "a spool created and refused by the lane is reported with its link",
                 "[live_save][ams]") {
    client.spoolman_mock().next_created_spool_id = 500;
    put_in_lane(1, 0);
    lanes->refuse = true;
    SpoolChange change = change_for(1, SpoolOp::CreateSpoolman);
    change.wanted.brand = "Polymaker"; // no filament of theirs to offer instead
    change.wanted.color_rgb = 0x12F0A0;
    submit_watched(change);
    settle();
    REQUIRE(reports.size() == 1);
    CHECK_FALSE(reports[0].saved);
    CHECK(reports[0].created.spoolman_id == 500);
    CHECK(lane(1).spoolman_id == 0);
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

TEST_CASE_METHOD(QueueFixture, "another material is refused while Spoolman is offline",
                 "[live_save][ams]") {
    get_printer_state().capabilities_state().set_spoolman_available(false);
    settle();
    SpoolChange change = change_for(0);
    change.wanted.material = "PLA";
    submit(change);
    settle();
    CHECK(lane(0).material == "ASA");
    CHECK(messages() == std::vector<std::string>{"Gate 1: Spoolman is offline, so brand and "
                                                 "material can't be saved."});
}

TEST_CASE_METHOD(QueueFixture, "an edit of a spool no tracker knows is refused once it was swapped",
                 "[live_save][ams]") {
    describe_lane(1, "PLA");
    SpoolChange change = weigh(1, 300.0f);
    const std::vector<std::string> refused{"Gate 2: Not saved: a different spool is here now."};

    SECTION("another filament") {
        describe_lane(1, "PETG");
        submit(change);
        settle();
        CHECK(messages() == refused);
        CHECK(lane(1).remaining_weight_g == Catch::Approx(500.0f));
    }
    SECTION("an emptied lane") {
        lanes->force_slot_status(1, SlotStatus::EMPTY);
        submit(change);
        settle();
        CHECK(messages() == refused);
        CHECK(lane(1).remaining_weight_g == Catch::Approx(500.0f));
    }
    SECTION("only filament used: still the same spool") {
        describe_lane(1, "PLA", 450.0f);
        submit(change);
        settle();
        CHECK(messages().empty());
        CHECK(lane(1).remaining_weight_g == Catch::Approx(300.0f));
    }
    SECTION("a clear") {
        change = change_for(1, SpoolOp::Clear);
        describe_lane(1, "PETG");
        submit(change);
        settle();
        CHECK(messages() == refused);
        CHECK(lane(1).material == "PETG");
    }
    SECTION("a spool going in replaces whatever is there") {
        change.op = SpoolOp::Untracked;
        describe_lane(1, "PETG");
        submit(change);
        settle();
        CHECK(messages().empty());
        CHECK(lane(1).material == "PLA");
    }
}

TEST_CASE_METHOD(QueueFixture, "quick changes to a spool no tracker knows all land",
                 "[live_save][ams]") {
    describe_lane(1, "PLA");
    // Each is confirmed over the lane as it read before any of them was written.
    SpoolChange material = change_for(1);
    material.wanted.material = "PETG";
    SpoolChange color = change_for(1);
    color.base.material = color.wanted.material = "PETG";
    color.wanted.color_rgb = 0x11AA55;
    lanes->silent_lane = 1; // the first is still on its way when the second is confirmed
    submit_watched(material);
    submit_watched(color);
    settle();
    REQUIRE(reports.empty());
    lanes->silent_lane = -1;
    REQUIRE(lanes->apply_user_edit(1, material.wanted).success()); // its echo
    settle();
    REQUIRE(reports.size() == 2);
    CHECK(reports[0].saved);
    CHECK(reports[1].saved);
    CHECK(lane(1).material == "PETG");
    CHECK(lane(1).color_rgb == 0x11AA55U);
}

TEST_CASE_METHOD(QueueFixture, "a clear counts, and archives, once the printer confirms it",
                 "[live_save][ams][clear_spool]") {
    SpoolChange clear = change_for(0, SpoolOp::Clear);
    clear.archive = LinkedSpool::spoolman(7);
    bool confirmed = false;
    lanes->silent_lane = 0;
    submit_watched(clear);
    settle();
    CHECK(reports.empty());
    CHECK_FALSE(archived(7));
    SECTION("confirmed") {
        confirmed = true;
        ams::acknowledge_pending(lanes->lane_id(0));
        settle();
    }
    SECTION("refused later") {
        refuse_late(0);
    }
    SECTION("never answered") {
        time_out(0);
    }
    REQUIRE(reports.size() == 1);
    CHECK(reports[0].saved == confirmed);
    CHECK(archived(7) == confirmed);
}

TEST_CASE_METHOD(QueueFixture, "an edit refused or unanswered later is not saved",
                 "[live_save][ams]") {
    describe_lane(1, "PLA");
    lanes->silent_lane = 1;
    submit_watched(weigh(1, 300.0f));
    settle();
    REQUIRE(reports.empty());
    SECTION("refused") {
        refuse_late(1);
        REQUIRE(reports.size() == 1);
        CHECK(reports[0].message.find("jammed") != std::string::npos);
    }
    SECTION("unanswered") {
        time_out(1);
        REQUIRE(reports.size() == 1);
        CHECK_FALSE(reports[0].message.empty());
    }
    CHECK_FALSE(reports[0].saved);
    CHECK_FALSE(SpoolSaveQueue::instance().busy(1));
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
        for (int n = 1; n <= 8; ++n) {
            client.mock_db_set("lane_data", "lane" + std::to_string(n), nullptr);
        }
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
    }
    SECTION("it was not made: an older one like it is left alone") {
        auto& spools = client.spoolman_mock().get_mock_spools();
        spools.back().id = 6; // older than the ones there before the first try
        client.spoolman_mock().next_created_spool_id = 501;
        submit_watched(add);
        settle();
        CHECK(made.size() == 2);
        CHECK(lane(1).spoolman_id == 501);
    }
    SECTION("another lane took it meanwhile") {
        put_in_lane(3, 500);
        client.spoolman_mock().next_created_spool_id = 501;
        submit_watched(add);
        settle();
        CHECK(made.size() == 2);
        CHECK(lane(1).spoolman_id == 501);
    }
    SECTION("the form now describes another spool") {
        add.wanted.color_rgb = 0xC02020;
        client.spoolman_mock().next_created_spool_id = 501;
        submit_watched(add);
        settle();
        CHECK(made.size() == 2);
        CHECK(lane(1).spoolman_id == 501);
    }
}

TEST_CASE_METHOD(QueueFixture, "the first of three changes failing ends all three, each told once",
                 "[live_save][ams]") {
    describe_lane(1, "PLA");
    lanes->silent_lane = 1;
    submit_watched(weigh(1, 400.0f));
    submit_watched(weigh(1, 300.0f));
    submit_watched(weigh(1, 200.0f));
    settle();
    REQUIRE(reports.empty());
    refuse_late(1);
    REQUIRE(reports.size() == 3);
    CHECK_FALSE(reports[0].dropped);
    CHECK_FALSE(reports[0].message.empty());
    CHECK(reports[1].dropped);
    CHECK(reports[2].dropped);
    for (const SpoolSaveReport& report : reports) {
        CHECK_FALSE(report.saved);
    }
    CHECK_FALSE(SpoolSaveQueue::instance().busy(1));
    lanes->silent_lane = -1;
    submit_watched(weigh(1, 150.0f)); // the lane takes changes again
    settle();
    CHECK(lane(1).remaining_weight_g == Catch::Approx(150.0f));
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

TEST_CASE_METHOD(QueueFixture, "a spool's record and its new lane take what is left on it now",
                 "[live_save][ams]") {
    SECTION("filed in Spoolman from its lane") {
        describe_lane(1, "PETG", 500.0f);
        SpoolChange file = change_for(1, SpoolOp::CreateSpoolman);
        file.wanted.brand = "Polymaker";
        file.files_lane_spool = true;
        describe_lane(1, "PETG", 430.0f); // a print draws from it first
        submit_watched(file);
        settle();
        const auto& made = client.spoolman_mock().created_spools;
        REQUIRE(made.size() == 1);
        CHECK(made[0].value("remaining_weight", 0.0) == Catch::Approx(430.0));
        CHECK(lane(1).remaining_weight_g == Catch::Approx(430.0f));
    }
    SECTION("moved from another lane") {
        put_in_lane(2, 9, 640.0f);
        SpoolChange take = change_for(0, SpoolOp::Take);
        take.wanted.spoolman_id = 9;
        take.wanted.remaining_weight_g = 700.0f; // as the spool list read it
        submit_watched(take);
        settle();
        CHECK(lane(0).spoolman_id == 9);
        CHECK(lane(0).remaining_weight_g == Catch::Approx(640.0f));
    }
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

TEST_CASE_METHOD(QueueFixture, "a partly saved change says which part", "[live_save][ams]") {
    SpoolChange change = change_for(0);
    SECTION("the record took it, the lane did not") {
        change = weigh(0, 400.0f);
        lanes->refuse = true;
        submit_watched(change);
        settle();
        REQUIRE(reports.size() == 1);
        CHECK_FALSE(reports[0].saved);
        CHECK(reports[0].message ==
              not_saved_message(ams::PendingOutcome::Failed, "jammed", "", SavedPart::Record));
    }
    SECTION("the lane took a part of it") {
        change = change_for(1, SpoolOp::Untracked);
        change.wanted.material = "PLA";
        lanes->take_part = true;
        submit_watched(change);
        settle();
        REQUIRE(reports.size() == 1);
        CHECK(reports[0].saved);
        CHECK(reports[0].message.find("no such color") != std::string::npos);
        CHECK(reports[0].message.find("Pick another") != std::string::npos);
    }
    SECTION("Spoolman is away: this printer only") {
        get_printer_state().capabilities_state().set_spoolman_available(false);
        settle();
        submit_watched(weigh(0, 400.0f));
        settle();
        REQUIRE(reports.size() == 1);
        CHECK(reports[0].saved);
        CHECK(reports[0].message.find("Spoolman is offline") != std::string::npos);
    }
}

TEST_CASE("choosing the linked spool's own material over a lane that reads another is kept",
          "[live_save][ams]") {
    // The firmware says PETG, the linked spool is ASA, and the user picks ASA.
    SpoolChange change;
    change.base.spoolman_id = 7;
    change.base.material = "PETG";
    change.base.remaining_weight_g = 850.0f;
    change.seen = change.wanted = change.base;
    change.wanted.material = "ASA";
    SpoolInfo record;
    record.id = 7;
    record.material = "ASA";
    change.contradicting_record = record;

    SlotInfo now = change.seen;
    now.remaining_weight_g = 600.0f; // the lane moved on meanwhile
    const SlotInfo written = spool_change::lane_write(change, now);
    CHECK(written.material == "ASA");
    CHECK(written.remaining_weight_g == Catch::Approx(600.0f));
    // For the spool's own record it is no change at all.
    CHECK_FALSE(spool_change::must_ask_identity(change, true));
}

TEST_CASE("which changes ask about a different filament first", "[live_save][ams]") {
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, get_printer_state());
    SpoolChange change;
    change.api = &api;
    change.base.spoolman_id = 7;
    change.base.material = "ASA";
    change.wanted = change.base;
    change.wanted.material = "PLA";

    CHECK(spool_change::must_ask_identity(change, true));
    CHECK_FALSE(spool_change::must_ask_identity(change, false)); // refused instead
    change.update_record = true;                                 // already answered
    CHECK_FALSE(spool_change::must_ask_identity(change, true));
    change.update_record = false;
    change.op = SpoolOp::Take; // another spool, not an edit of this one
    CHECK_FALSE(spool_change::must_ask_identity(change, true));
}
