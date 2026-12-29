// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// AmsSubscriptionBackend::refresh_lane_records(): a lane shows the record
// Moonraker holds, read at connect, after each write of ours, and on the poll.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "ams_backend_afc.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "app_globals.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "filament_slot_override_store.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "test_helpers/armed_timers.h"
#include "test_helpers/process_async_timers.h"
#include "test_helpers/registered_backend.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// A tool changer on a mock Moonraker. Its lane records are the only identity
/// it has, which keeps the firmware out of every case below.
class RecordBackedChanger : public helix::AmsBackendToolChanger {
  public:
    explicit RecordBackedChanger(helix::IMoonrakerAPI* api)
        : helix::AmsBackendToolChanger(api, nullptr) {
        set_discovered_tools({"T0", "T1"});
        running_ = true;
    }
    ~RecordBackedChanger() override {
        helix::ui::UpdateQueue::instance().drain();
    }
    helix::AmsError execute_gcode(const std::string&) override {
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string&, helix::SharedCallback<void()>) override {
        return helix::AmsErrorHelper::success();
    }
};

nlohmann::json record(const std::string& material, const std::string& color) {
    return {{"lane", "1"}, {"material", material}, {"color", color}};
}

/// Drain until quiet: a write's success queues a read, and the read's answer
/// queues its filing.
void settle() {
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
}

struct ChangerFixture : LVGLTestFixture {
    MockPrinter printer;
    helix::test::RegisteredBackend<RecordBackedChanger> reg{&printer.api};

    /// Start the changer, holding @p t1 as T1's record unless it is null.
    void start(const nlohmann::json& t1 = nullptr) {
        if (!t1.is_null()) {
            printer.client.mock_db_set("lane_data", "T1", t1);
        }
        helix::ToolChangerTestAccess::call_on_started(*reg);
        settle();
    }
};

} // namespace

TEST_CASE_METHOD(ChangerFixture, "another client's change to a record shows on the next read",
                 "[lane][refresh][toolchanger]") {
    start(record("PETG", "#1E5AA8"));
    REQUIRE(reg->get_slot_info(1).material == "PETG");

    printer.client.mock_db_set("lane_data", "T1", record("ABS", "#FF0000"));
    helix::ToolChangerTestAccess::refresh_lane_records(*reg);
    settle();
    CHECK(reg->get_slot_info(1).material == "ABS");
    CHECK(reg->get_slot_info(1).color_rgb == 0xFF0000u);

    printer.client.mock_db_set("lane_data", "T1", record("PLA", "#00FF00"));
    static_cast<helix::AmsBackend&>(*reg).on_klipper_restarted();
    settle();
    CHECK(reg->get_slot_info(1).material == "PLA");

    // A record deleted elsewhere leaves the lane with no record to show.
    printer.client.mock_db_set("lane_data", "T1", nullptr);
    helix::ToolChangerTestAccess::refresh_lane_records(*reg);
    settle();
    CHECK_FALSE(helix::ams::lane_sources(reg.lane(1)).record.has_value());
}

TEST_CASE_METHOD(ChangerFixture, "an edit whose record write fails is withdrawn",
                 "[lane][refresh][pending][toolchanger]") {
    start(record("PLA", "#FFFFFF"));
    REQUIRE(reg->get_slot_info(1).material == "PLA");

    printer.client.fail_next("server.database.post_item");
    const helix::SlotInfo original = reg->get_slot_info(1);
    helix::SlotInfo edited = original;
    edited.material = "PETG";
    (void)reg->commit_user_edit(1, original, edited);
    settle();
    CHECK_FALSE(helix::ams::lane_sources(reg.lane(1)).pending.has_value());
    CHECK(helix::ams::resolved_lane(reg.lane(1)).material == "PLA");
}

TEST_CASE_METHOD(ChangerFixture,
                 "neither an edit nor a clear overwrites a record another producer writes",
                 "[lane][refresh][writer_rule][toolchanger]") {
    nlohmann::json theirs = record("PLA", "#FFFFFF");
    theirs["writer"] = "spoolman-lane-sync";
    start(theirs);

    const helix::SlotInfo original = reg->get_slot_info(1);
    helix::SlotInfo edited = original;
    edited.material = "PETG";
    (void)reg->commit_user_edit(1, original, edited);
    settle();
    CHECK(printer.client.mock_db_get("lane_data", "T1") == theirs);
    CHECK_FALSE(helix::ams::lane_sources(reg.lane(1)).pending.has_value());
    CHECK(reg->get_slot_info(1).material == "PLA");

    reg->clear_slot_override(1);
    settle();
    CHECK(printer.client.mock_db_get("lane_data", "T1") == theirs);
    CHECK(reg->get_slot_info(1).material == "PLA");
}

namespace {

/// An AFC backend on a mock Moonraker.
class StartedAfc : public helix::AmsBackendAfc {
  public:
    explicit StartedAfc(helix::IMoonrakerAPI* api,
                        const std::vector<std::string>& lanes = {"lane1", "lane2"})
        : helix::AmsBackendAfc(api, nullptr) {
        helix::AfcTestAccess::initialize_slots(*this, lanes);
    }
    void feed(const nlohmann::json& frame) {
        const nlohmann::json update = {{"params", nlohmann::json::array({frame, 0.0})}};
        helix::AfcTestAccess::handle_status_update(*this, update);
    }
    /// AFC lists @p units and no others; each has sent its lanes. @p lane3 is that lane's object.
    void list_units(const std::vector<std::pair<std::string, std::vector<std::string>>>& units,
                    const nlohmann::json& lane3) {
        nlohmann::json frame = {{"AFC", {{"units", nlohmann::json::array()}}}};
        for (const auto& [name, lanes] : units) {
            frame["AFC"]["units"].push_back("BambuAMS " + name);
            frame["AFC_BambuAMS " + name] = {{"lanes", lanes}};
        }
        frame["AFC_lane lane3"] = lane3;
        feed(frame);
        helix::AfcTestAccess::refresh_lane_records(*this);
        settle();
    }
    /// Start once registered, so the lane ids the read files onto exist.
    void start_now() {
        on_started();
        settle();
    }
    ~StartedAfc() override {
        settle();
    }
    helix::AmsError execute_gcode(const std::string&) override {
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string&, helix::SharedCallback<void()>,
                                  helix::SharedCallback<void(const MoonrakerError&)>,
                                  bool) override {
        return helix::AmsErrorHelper::success();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC's extras record supplies what AFC cannot hold, and nothing AFC does",
                 "[lane][refresh][extras][afc]") {
    MockPrinter printer;
    printer.client.mock_db_set("helix-screen-afc-overrides", "lane1",
                               {{"lane", "0"},
                                {"vendor_name", "Polymaker"},
                                {"name", "PolyTerra"},
                                {"spool_id", 99},
                                {"material", "ABS"},
                                {"color", "#00FF00"}});
    helix::test::RegisteredBackend<StartedAfc> reg(&printer.api);
    reg->start_now();
    const auto lane = helix::ams::resolved_lane(reg.lane(0));
    CHECK(lane.brand == std::string("Polymaker"));
    CHECK(lane.spool_name == std::string("PolyTerra"));
    // A spool id, material or colour in the extras record is not the lane's.
    CHECK_FALSE(lane.spoolman_id.has_value());
    CHECK_FALSE(lane.material.has_value());
    CHECK_FALSE(lane.color_rgb.has_value());
    REQUIRE(reg->get_slot_info(0).brand == "Polymaker");
    REQUIRE(reg->get_slot_info(0).spool_name == "PolyTerra");

    // Deleted elsewhere: it was the only source of either field.
    printer.client.mock_db_set("helix-screen-afc-overrides", "lane1", nullptr);
    helix::AfcTestAccess::refresh_lane_records(*reg);
    settle();
    REQUIRE_FALSE(helix::ams::lane_sources(reg.lane(0)).record.has_value());
    CHECK(reg->get_slot_info(0).brand.empty());
    CHECK(reg->get_slot_info(0).spool_name.empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC's extras record stays with its lane as units come and go",
                 "[lane][refresh][extras][afc]") {
    constexpr const char* kNs = "helix-screen-afc-overrides";
    const std::vector<std::string> discovered = {"lane1", "lane2", "lane3", "lane4"};
    const std::pair<std::string, std::vector<std::string>> first = {"A", {"lane1", "lane2"}};
    const std::pair<std::string, std::vector<std::string>> second = {"B", {"lane3", "lane4"}};
    // AFC forgets this lane's spool at an eject, and wipes the lane when its unit leaves.
    const nlohmann::json loaded = {{"prep", true}, {"load", true}, {"remember_spool", false}};
    const nlohmann::json wiped = {{"prep", false}, {"load", false}};
    MockPrinter printer;
    const auto stored = [&](const char* key) { return printer.client.mock_db_get(kNs, key); };
    const auto edit_brand = [](StartedAfc& afc, int slot, const char* brand) {
        const helix::SlotInfo original = afc.get_slot_info(slot);
        helix::SlotInfo edited = original;
        edited.brand = brand;
        (void)afc.commit_user_edit(slot, original, edited);
        settle();
    };

    // Two records keyed by slot number. With only unit B there, slot 0 is lane3's and there is no
    // slot 8.
    const nlohmann::json placed = {{"lane", "0"}, {"vendor_name", "Polymaker"}};
    const nlohmann::json unplaced = {{"lane", "8"}, {"vendor_name", "Sunlu"}};
    printer.client.mock_db_set(kNs, "lane1", placed);
    printer.client.mock_db_set(kNs, "lane9", unplaced);
    {
        helix::test::RegisteredBackend<StartedAfc> reg(&printer.api, discovered);
        reg->start_now();
        // The units are not known, so whose record it is is not either.
        CHECK(stored("lane1") == placed);

        // The move stops halfway: the copy is there, the old record not deleted.
        printer.client.fail_next("server.database.delete_item");
        reg->list_units({second}, loaded);
        CHECK(stored("name:lane3")["vendor_name"] == "Polymaker");
        CHECK(stored("lane1") == placed);
        CHECK(stored("lane9") == unplaced);
        CHECK(reg->get_slot_info(0).brand == "Polymaker");
    }
    {
        // The next connect finds both and has unit A as well, whose lanes sort first.
        helix::test::RegisteredBackend<StartedAfc> reg(&printer.api, discovered);
        reg->start_now();
        reg->list_units({first, second}, loaded);
        CHECK(reg->get_slot_info(2).brand == "Polymaker");
        CHECK(reg->get_slot_info(0).brand.empty());
        CHECK(stored("name:lane3")["vendor_name"] == "Polymaker");
        CHECK(stored("lane1").is_null());
        CHECK(stored("lane9") == unplaced);

        edit_brand(*reg, 0, "eSUN");
        CHECK(stored("name:lane1")["vendor_name"] == "eSUN");

        // B leaves and comes back; its record is neither shown on A's lanes nor lost.
        // The unit gives up its lanes a frame before AFC.units drops it.
        reg->feed(
            {{"AFC_BambuAMS B", {{"lanes", nlohmann::json::array()}}}, {"AFC_lane lane3", wiped}});
        reg->list_units({first}, wiped);
        CHECK(reg->get_slot_info(0).brand == "eSUN");
        edit_brand(*reg, 1, "Prusament");
        CHECK(stored("name:lane3")["vendor_name"] == "Polymaker");
        reg->list_units({first, second}, loaded);
        CHECK(reg->get_slot_info(2).brand == "Polymaker");
        CHECK(reg->get_slot_info(0).brand == "eSUN");
    }
}

namespace {

/// AmsState's subjects for one case, torn down before the next.
struct ScopedAmsSubjects {
    ScopedAmsSubjects() {
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);
    }
    ~ScopedAmsSubjects() {
        helix::ui::UpdateQueue::instance().drain();
        helix::AmsState::instance().deinit_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "lane editing waits for the first lane-record read",
                 "[lane][refresh][toolchanger][ready]") {
    ScopedAmsSubjects subjects;
    auto& ams = helix::AmsState::instance();
    MockPrinter printer;
    printer.client.mock_db_set("lane_data", "T1", record("PETG", "#1E5AA8"));
    helix::test::RegisteredBackend<RecordBackedChanger> reg(&printer.api);

    // The first read fails: nothing has been read, so nothing may be edited.
    printer.client.fail_next("server.database.get_item");
    helix::ToolChangerTestAccess::call_on_started(*reg);
    settle();
    REQUIRE_FALSE(helix::ams::lane_sources(reg.lane(1)).record.has_value());
    CHECK_FALSE(reg->lane_records_ready());
    ams.sync_from_backend();
    CHECK(lv_subject_get_int(ams.get_ams_lane_records_ready_subject()) == 0);
    {
        const helix::SlotInfo original = reg->get_slot_info(1);
        helix::SlotInfo edited = original;
        edited.material = "ABS";
        CHECK_FALSE(ams.commit_slot_edit(1, original, edited).success());
        CHECK(printer.client.mock_db_get("lane_data", "T1")["material"] == "PETG");
    }

    // The poll's retry lands, and editing opens.
    helix::ToolChangerTestAccess::refresh_lane_records(*reg);
    settle();
    REQUIRE(helix::ams::lane_sources(reg.lane(1)).record.has_value());
    CHECK(reg->lane_records_ready());
    ams.sync_from_backend();
    CHECK(lv_subject_get_int(ams.get_ams_lane_records_ready_subject()) == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "an AFC edit writes only AFC's extras, never lane_data",
                 "[lane][refresh][extras][writer_rule][afc]") {
    MockPrinter printer;
    helix::test::RegisteredBackend<StartedAfc> reg(&printer.api);
    reg->start_now();

    const helix::SlotInfo original = reg->get_slot_info(0);
    helix::SlotInfo edited = original;
    edited.brand = "Polymaker";
    edited.material = "PETG";
    edited.color_rgb = 0x1E5AA8;
    (void)reg->commit_user_edit(0, original, edited);
    settle();

    CHECK(printer.client.mock_db_get("lane_data", "lane1").is_null());
    const nlohmann::json extras =
        printer.client.mock_db_get("helix-screen-afc-overrides", "name:lane1");
    REQUIRE(extras.is_object());
    CHECK(extras["vendor_name"] == "Polymaker");
    // AFC holds these itself; the extras record never states them.
    CHECK(extras["material"].is_null());
    CHECK(extras["color"].is_null());
    CHECK(extras["spool_id"].is_null());
}

TEST_CASE_METHOD(ChangerFixture, "a read asked for while one is out runs once more, not twice",
                 "[lane][refresh][toolchanger]") {
    start();
    const int before = printer.client.call_count("server.database.get_item");

    printer.client.defer_next("server.database.get_item");
    helix::ToolChangerTestAccess::refresh_lane_records(*reg);
    helix::ToolChangerTestAccess::refresh_lane_records(*reg);
    helix::ToolChangerTestAccess::refresh_lane_records(*reg);
    CHECK(printer.client.call_count("server.database.get_item") == before + 1);
    printer.client.fire_deferred("server.database.get_item");
    settle();
    CHECK(printer.client.call_count("server.database.get_item") == before + 2);

    // A resync reads them again.
    reg->request_resync();
    settle();
    CHECK(printer.client.call_count("server.database.get_item") == before + 3);
}

TEST_CASE_METHOD(ChangerFixture, "a lane read one of our writes crossed is read again",
                 "[lane][refresh][toolchanger]") {
    start();
    const int before = printer.client.call_count("server.database.get_item");
    printer.client.defer_next("server.database.get_item");
    helix::ToolChangerTestAccess::refresh_lane_records(*reg);
    const helix::SlotInfo original = reg->get_slot_info(0);
    helix::SlotInfo edited = original;
    edited.material = "PETG";
    (void)reg->commit_user_edit(0, original, edited);
    settle();
    printer.client.fire_deferred("server.database.get_item");
    settle();
    CHECK(printer.client.call_count("server.database.get_item") == before + 2);
}

namespace {

/// A tool changer with a client, started through start() the way the app
/// starts one: only that arms the poll.
class PollingChanger : public helix::AmsBackendToolChanger {
  public:
    PollingChanger(helix::IMoonrakerAPI* api, helix::IMoonrakerClient* client)
        : helix::AmsBackendToolChanger(api, client) {
        set_discovered_tools({"T0", "T1"});
    }
    ~PollingChanger() override {
        helix::ui::UpdateQueue::instance().drain();
    }
    helix::AmsError execute_gcode(const std::string&) override {
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string&, helix::SharedCallback<void()>) override {
        return helix::AmsErrorHelper::success();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a started backend rereads the lane records on its poll",
                 "[lane][refresh][toolchanger][poll][2044]") {
    MockPrinter printer;
    printer.client.mock_db_set("lane_data", "T1", record("PETG", "#1E5AA8"));
    helix::test::RegisteredBackend<PollingChanger> reg(&printer.api, &printer.client);
    REQUIRE(reg->start().success());
    settle();
    REQUIRE(reg->lane_record_reads() == 1);
    REQUIRE(reg->get_slot_info(1).material == "PETG");

    printer.client.mock_db_set("lane_data", "T1", record("ABS", "#FF0000"));
    // No one asks for this read. The test pump never runs a periodic timer, so
    // this stands in for the main-loop tick the poll comes due on.
    const auto polls = helix::test::armed_timers_for(&*reg);
    REQUIRE(polls.size() == 1);
    REQUIRE(helix::test::fire_timer_once(polls[0]));
    settle();
    CHECK(reg->lane_record_reads() == 2);
    CHECK(reg->get_slot_info(1).material == "ABS");
    CHECK(reg->get_slot_info(1).color_rgb == 0xFF0000u);
}

TEST_CASE_METHOD(LVGLTestFixture, "a stopped backend stops reading the lane records",
                 "[lane][refresh][toolchanger][poll][2044]") {
    MockPrinter printer;
    printer.client.mock_db_set("lane_data", "T1", record("PETG", "#1E5AA8"));
    helix::test::RegisteredBackend<PollingChanger> reg(&printer.api, &printer.client);
    REQUIRE(reg->start().success());
    settle();
    REQUIRE(reg->lane_record_reads() == 1);
    REQUIRE(helix::test::armed_timer_count(&*reg) == 1);

    reg->stop();
    // The poll is disarmed with the subscription: a tick after the stop has
    // nothing to answer it, so a record rewritten meanwhile stays unread.
    printer.client.mock_db_set("lane_data", "T1", record("ABS", "#FF0000"));
    for (lv_timer_t* poll : helix::test::armed_timers_for(&*reg)) {
        CHECK(helix::test::fire_timer_once(poll));
    }
    settle();
    CHECK(reg->lane_record_reads() == 1);
    CHECK(reg->get_slot_info(1).material == "PETG");
}

// Writes before the first read, stale reads, a reopened store, reconnecting

TEST_CASE_METHOD(ChangerFixture, "a meter flush before the first read never replaces a record",
                 "[lane][refresh][toolchanger][review]") {
    nlohmann::json held = record("PLA", "#FFFFFF");
    held["vendor_name"] = "Polymaker";
    printer.client.fail_next("server.database.get_item");
    start(held);
    REQUIRE_FALSE(reg->lane_records_ready());

    reg->update_slot_weight(1, 300.0f, 1000.0f, /*persist=*/true);
    settle();
    const nlohmann::json stored = printer.client.mock_db_get("lane_data", "T1");
    CHECK(stored["material"] == "PLA");
    CHECK(stored["vendor_name"] == "Polymaker");
}

TEST_CASE_METHOD(ChangerFixture, "a read sent before our write lands is not adopted",
                 "[lane][refresh][toolchanger][review]") {
    nlohmann::json old_record = record("PLA", "#FFFFFF");
    old_record["vendor_name"] = "Polymaker";
    start(old_record);
    REQUIRE(reg->get_slot_info(1).material == "PLA");

    // A poll's read goes out; the user's edit is written while it is.
    printer.client.defer_next("server.database.get_item");
    helix::ToolChangerTestAccess::refresh_lane_records(*reg);
    const helix::SlotInfo original = reg->get_slot_info(1);
    helix::SlotInfo edited = original;
    edited.material = "PETG";
    edited.brand = "Sunlu";
    REQUIRE(reg->commit_user_edit(1, original, edited).success());
    REQUIRE(printer.client.mock_db_get("lane_data", "T1")["filament_type"] == "PETG");

    // The read answers with what it saw before the write.
    const nlohmann::json written = printer.client.mock_db_get("lane_data", "T1");
    printer.client.mock_db_set("lane_data", "T1", old_record);
    printer.client.fire_deferred("server.database.get_item");
    printer.client.mock_db_set("lane_data", "T1", written);
    helix::ui::UpdateQueue::instance().drain();

    // A meter flush stages from what the backend holds now.
    reg->update_slot_weight(1, 300.0f, 1000.0f, /*persist=*/true);
    settle();
    const nlohmann::json stored = printer.client.mock_db_get("lane_data", "T1");
    CHECK(stored["filament_type"] == "PETG");
    CHECK(stored["vendor_name"] == "Sunlu");
}

TEST_CASE_METHOD(LVGLTestFixture, "a store reopened while a read is out still gets read",
                 "[lane][refresh][toolchanger][review]") {
    MockPrinter printer;
    printer.client.mock_db_set("lane_data", "T1", record("PETG", "#1E5AA8"));
    helix::test::RegisteredBackend<RecordBackedChanger> reg(&printer.api);
    printer.client.defer_next("server.database.get_item");
    helix::ToolChangerTestAccess::call_on_started(*reg);
    // A reconnect reopens the store while the first read is still out.
    helix::ToolChangerTestAccess::call_on_started(*reg);
    printer.client.fire_deferred("server.database.get_item");
    settle();
    CHECK(reg->lane_records_ready());
    CHECK(reg->get_slot_info(1).material == "PETG");
}

TEST_CASE_METHOD(LVGLTestFixture, "reconnecting reopens editing once the lanes are read",
                 "[lane][refresh][toolchanger][ready][review]") {
    ScopedAmsSubjects subjects;
    auto& ams = helix::AmsState::instance();
    MockPrinter printer;
    helix::test::RegisteredBackend<RecordBackedChanger> reg(&printer.api);
    helix::ToolChangerTestAccess::call_on_started(*reg);
    settle();
    const int connected = static_cast<int>(helix::ConnectionState::CONNECTED);
    const int lost = static_cast<int>(helix::ConnectionState::DISCONNECTED);
    lv_subject_set_int(get_printer_state().network_state().get_printer_connection_state_subject(),
                       connected);
    settle();
    ams.sync_from_backend();
    REQUIRE(lv_subject_get_int(ams.get_ams_lane_records_ready_subject()) == 1);

    lv_subject_set_int(get_printer_state().network_state().get_printer_connection_state_subject(),
                       lost);
    settle();
    REQUIRE(lv_subject_get_int(ams.get_ams_lane_records_ready_subject()) == 0);
    lv_subject_set_int(get_printer_state().network_state().get_printer_connection_state_subject(),
                       connected);
    settle();
    CHECK(lv_subject_get_int(ams.get_ams_lane_records_ready_subject()) == 1);
}
