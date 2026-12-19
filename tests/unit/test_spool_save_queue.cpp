// SPDX-License-Identifier: GPL-3.0-or-later
//
// SpoolSaveQueue without an editor: a confirmed change reaches the spool and lane it was
// made for, or ends in one message that names the lane.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/toast_log.h"
#include "ams_backend_mock.h"
#include "ams_error.h"
#include "ams_state.h"
#include "app_globals.h"
#include "external_spool_slot.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "spool_save_queue.h"
#include "spoolman_manager.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

constexpr const char* kProxy = "server.spoolman.proxy";

struct RefusableLanes : AmsBackendMock {
    using AmsBackendMock::AmsBackendMock;
    bool refuse = false;
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override {
        return refuse ? AmsError(AmsResult::WRONG_STATE, "jammed", "jammed", "", slot_index)
                      : AmsBackendMock::apply_user_edit(slot_index, info);
    }
};

struct QueueFixture : LVGLTestFixture {
    MoonrakerClientMock client;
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
        CHECK(messages() == std::vector<std::string>{"Gate 1: Not saved: jammed. Try again."});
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
    CHECK(lane(0).spoolman_id == 9);
    CHECK(lane(2).spoolman_id == 0);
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
    REQUIRE(reports.size() == 1); // a clear is over before submit() returns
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
          std::vector<std::string>{"Gate 1: Saved, but Spoolman is offline, so price, location, "
                                   "lot and notes weren't."});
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
