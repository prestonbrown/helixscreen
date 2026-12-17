// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_api_wire_json.cpp
 * @brief The JSON the Moonraker API files put on the wire, and the members they read back.
 *
 * Run with: ./build/bin/helix-tests "[api_wire_json]"
 *
 * Each case sends one request through a recording client and compares the params
 * with the exact object Moonraker expects, or feeds a reply through the parser and
 * compares what came out. The file, job, queue, history and database requests, the
 * restart and gcode requests and the sensor list are covered.
 */

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "moonraker_api.h"
#include "moonraker_file_api.h"
#include "print_history_data.h"
#include "printer_state.h"
#include "sensor_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::KlippyState;
using helix::PrinterState;
using nlohmann::json;

namespace {

/// Exposes the file API's protected parsers.
class FileParseAccess : public MoonrakerFileAPI {
  public:
    using MoonrakerFileAPI::MoonrakerFileAPI;
    using MoonrakerFileAPI::parse_file_list;
    using MoonrakerFileAPI::parse_file_metadata;
};

class WireFixture : public LVGLTestFixture {
  public:
    WireFixture() : api(client, state) {
        state.init_subjects(false);
        // Subjects start at SHUTDOWN, which execute_gcode refuses.
        state.set_klippy_state_sync(KlippyState::READY);
    }

    json params_of(const char* method) const {
        const auto* call = client.last_rpc(method);
        REQUIRE(call != nullptr);
        return call->params;
    }

    helix::test::FakeMoonrakerClient client;
    PrinterState state;
    MoonrakerAPI api;
};

} // namespace

TEST_CASE_METHOD(WireFixture, "file requests carry exactly their params", "[api_wire_json]") {
    SECTION("list_files names the root, and adds path and extended only when asked") {
        api.files().list_files("gcodes", "", false, nullptr, nullptr);
        CHECK(params_of("server.files.list") == json{{"root", "gcodes"}});

        api.files().list_files("gcodes", "sub", true, nullptr, nullptr);
        CHECK(params_of("server.files.list") ==
              json{{"root", "gcodes"}, {"path", "sub"}, {"extended", true}});
    }

    SECTION("get_directory joins root and path") {
        api.files().get_directory("gcodes", "a/b", nullptr, nullptr);
        CHECK(params_of("server.files.get_directory") == json{{"path", "gcodes/a/b"}});
    }

    SECTION("get_file_metadata and metascan name the file") {
        api.files().get_file_metadata("x.gcode", [](const FileMetadata&) {}, nullptr);
        CHECK(params_of("server.files.metadata") == json{{"filename", "x.gcode"}});

        api.files().metascan_file("y.gcode", [](const FileMetadata&) {}, nullptr);
        CHECK(params_of("server.files.metascan") == json{{"filename", "y.gcode"}});
    }

    SECTION("delete, move, copy and the directory calls") {
        api.files().delete_file("gcodes/a.gcode", nullptr, nullptr);
        CHECK(params_of("server.files.delete_file") == json{{"path", "gcodes/a.gcode"}});

        api.files().move_file("gcodes/a.gcode", "gcodes/b.gcode", nullptr, nullptr);
        CHECK(params_of("server.files.move") ==
              json{{"source", "gcodes/a.gcode"}, {"dest", "gcodes/b.gcode"}});

        api.files().copy_file("gcodes/a.gcode", "gcodes/c.gcode", nullptr, nullptr);
        CHECK(params_of("server.files.copy") ==
              json{{"source", "gcodes/a.gcode"}, {"dest", "gcodes/c.gcode"}});

        api.files().create_directory("gcodes/d", nullptr, nullptr);
        CHECK(params_of("server.files.post_directory") == json{{"path", "gcodes/d"}});

        api.files().delete_directory("gcodes/d", true, nullptr, nullptr);
        CHECK(params_of("server.files.delete_directory") ==
              json{{"path", "gcodes/d"}, {"force", true}});
        api.files().delete_directory("gcodes/d", false, nullptr, nullptr);
        CHECK(params_of("server.files.delete_directory") ==
              json{{"path", "gcodes/d"}, {"force", false}});
    }
}

TEST_CASE("file listing parser reads the flat and the legacy shapes", "[api_wire_json]") {
    helix::test::FakeMoonrakerClient client;
    FileParseAccess files(client);

    SECTION("flat array: scalars skipped, filename from the path leaf, fields read") {
        const json reply = {
            {"result",
             json::array(
                 {{{"path", "dir/a.gcode"}, {"size", 12}, {"modified", 1.5}, {"permissions", "rw"}},
                  7,
                  {{"filename", "b.gcode"}, {"size", "9"}}})}};
        const auto parsed = files.parse_file_list(reply);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->size() == 2);
        CHECK((*parsed)[0].path == "dir/a.gcode");
        CHECK((*parsed)[0].filename == "a.gcode");
        CHECK((*parsed)[0].size == 12);
        CHECK((*parsed)[0].modified == 1.5);
        CHECK((*parsed)[0].permissions == "rw");
        CHECK_FALSE((*parsed)[0].is_dir);
        CHECK((*parsed)[1].filename == "b.gcode");
        CHECK((*parsed)[1].size == 9);
    }

    SECTION("legacy object: dirs then files, non-objects skipped") {
        const json reply = {
            {"result",
             {{"dirs", json::array({{{"dirname", "up/Sub"}, {"modified", 2.0}}, "junk"})},
              {"files",
               json::array(
                   {{{"filename", "up/f.gcode"}, {"path", "up/f.gcode"}, {"size", 4}}, 3})}}}};
        const auto parsed = files.parse_file_list(reply);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->size() == 2);
        CHECK((*parsed)[0].filename == "Sub");
        CHECK((*parsed)[0].is_dir);
        CHECK((*parsed)[0].modified == 2.0);
        CHECK((*parsed)[1].filename == "f.gcode");
        CHECK((*parsed)[1].path == "up/f.gcode");
        CHECK((*parsed)[1].size == 4);
    }

    SECTION("a reply without a result is an empty listing") {
        const auto parsed = files.parse_file_list(json::object());
        REQUIRE(parsed.has_value());
        CHECK(parsed->empty());
    }
}

TEST_CASE("file metadata parser reads its lists", "[api_wire_json]") {
    helix::test::FakeMoonrakerClient client;
    FileParseAccess files(client);

    SECTION("colors, nozzle diameters, volume types, plates and thumbnails") {
        const json reply = {
            {"result",
             {{"filament_colors", json::array({"#FF0000", 5, "#00FF00"})},
              {"nozzle_diameter_list", json::array({0.4, 0.6})},
              {"filament_volume_type", json::array({"Standard", 3, "High Flow"})},
              {"sliced_plates", json::array({1, 0, 3, "x", 2})},
              {"plate_index", 2},
              {"thumbnails",
               json::array({{{"relative_path", ".thumbs/a.png"}, {"width", 32}, {"height", "48"}},
                            {{"width", 10}},
                            {{"relative_path", ".thumbs/b.png"}}})}}}};
        const FileMetadata md = files.parse_file_metadata(reply);
        CHECK(md.filament_colors == std::vector<std::string>{"#FF0000", "#00FF00"});
        CHECK(md.nozzle_diameter_list == std::vector<double>{0.4, 0.6});
        CHECK(md.filament_volume_types == std::vector<std::string>{"Standard", "", "High Flow"});
        REQUIRE(md.sliced_plates.has_value());
        CHECK(*md.sliced_plates == std::vector<int>{1, 3, 2});
        CHECK(md.plate_index == 2);
        REQUIRE(md.thumbnails.size() == 2);
        CHECK(md.thumbnails[0].relative_path == ".thumbs/a.png");
        CHECK(md.thumbnails[0].width == 32);
        CHECK(md.thumbnails[0].height == 48);
        CHECK(md.thumbnails[1].relative_path == ".thumbs/b.png");
        CHECK(md.thumbnails[1].width == 0);
    }

    SECTION("a diameter that is not a positive number empties the list") {
        const json reply = {{"result", {{"nozzle_diameter_list", json::array({0.4, "bad", 0.6})}}}};
        CHECK(files.parse_file_metadata(reply).nozzle_diameter_list.empty());
    }

    SECTION("the semicolon string is the fallback for colors") {
        const json reply = {{"result", {{"filament_colour", " #111111 ;#222222;;"}}}};
        CHECK(files.parse_file_metadata(reply).filament_colors ==
              std::vector<std::string>{"#111111", "#222222"});
    }
}

TEST_CASE_METHOD(WireFixture, "job requests carry exactly their params", "[api_wire_json]") {
    SECTION("start_print") {
        api.job().start_print("a.gcode", [] {}, nullptr);
        CHECK(params_of("printer.print.start") == json{{"filename", "a.gcode"}});
    }

    SECTION("start_print with options adds each as a string member") {
        helix::PrintStartParams extra{{"plate", "2"}, {"flag", "x"}};
        api.job().start_print("a.gcode", [] {}, nullptr, extra);
        CHECK(params_of("printer.print.start") ==
              json{{"filename", "a.gcode"}, {"plate", "2"}, {"flag", "x"}});
    }

    SECTION("start_modified_print") {
        helix::PrintStartParams extra{{"plate", "2"}};
        api.job().start_modified_print(
            "a.gcode", "tmp/a.gcode", {"m1", "m2"}, [](const ModifiedPrintResult&) {}, nullptr,
            extra);
        CHECK(params_of("server.helix.print_modified") ==
              json{{"original_filename", "a.gcode"},
                   {"temp_file_path", "tmp/a.gcode"},
                   {"modifications", json::array({"m1", "m2"})},
                   {"copy_metadata", true},
                   {"plate", "2"}});

        api.job().start_modified_print(
            "a.gcode", "tmp/a.gcode", {}, [](const ModifiedPrintResult&) {}, nullptr);
        CHECK(params_of("server.helix.print_modified")["modifications"] == json::array());
    }

    SECTION("start_edited_print") {
        const json edits = {{"op", "x"}};
        api.job().start_edited_print(
            "a.gcode", "tmp/a.gcode", edits, {"m1"}, 100, [](const ModifiedPrintResult&) {},
            nullptr);
        CHECK(params_of("server.helix.print_edited") ==
              json{{"original_filename", "a.gcode"},
                   {"temp_file_path", "tmp/a.gcode"},
                   {"edits", edits},
                   {"modifications", json::array({"m1"})}});
    }

    SECTION("pause sends an empty object") {
        api.job().pause_print([] {}, nullptr);
        CHECK(params_of("printer.print.pause") == json::object());
        CHECK(params_of("printer.print.pause").is_object());
    }
}

TEST_CASE_METHOD(WireFixture, "queue requests carry exactly their params", "[api_wire_json]") {
    api.queue().add_job("a.gcode", [](const helix::JobQueueStatus&) {}, nullptr);
    CHECK(params_of("server.job_queue.post_job") == json{{"filenames", json::array({"a.gcode"})}});

    api.queue().remove_jobs({"1", "2"}, [] {}, nullptr);
    CHECK(params_of("server.job_queue.delete_job") == json{{"job_ids", json::array({"1", "2"})}});

    api.queue().remove_jobs({}, [] {}, nullptr);
    CHECK(params_of("server.job_queue.delete_job") == json{{"job_ids", json::array()}});
}

TEST_CASE_METHOD(WireFixture, "the queue reply parser keeps every job", "[api_wire_json]") {
    helix::JobQueueStatus got;
    api.queue().add_job("a.gcode", [&](const helix::JobQueueStatus& s) { got = s; }, nullptr);
    REQUIRE(client.reply_to_last("server.job_queue.post_job",
                                 {{"result",
                                   {{"queue_state", "paused"},
                                    {"queued_jobs", json::array({{{"job_id", "9"},
                                                                  {"filename", "a.gcode"},
                                                                  {"time_added", 1.5},
                                                                  {"time_in_queue", 2.5}},
                                                                 {{"job_id", "10"}}})}}}}));
    CHECK(got.queue_state == "paused");
    REQUIRE(got.queued_jobs.size() == 2);
    CHECK(got.queued_jobs[0].job_id == "9");
    CHECK(got.queued_jobs[0].filename == "a.gcode");
    CHECK(got.queued_jobs[0].time_added == 1.5);
    CHECK(got.queued_jobs[0].time_in_queue == 2.5);
    CHECK(got.queued_jobs[1].job_id == "10");
}

TEST_CASE_METHOD(WireFixture, "history requests carry exactly their params", "[api_wire_json]") {
    SECTION("the time filters appear only when positive") {
        api.history().get_history_list(50, 10, 0, 0, nullptr, nullptr);
        CHECK(params_of("server.history.list") == json{{"limit", 50}, {"start", 10}});

        api.history().get_history_list(50, 10, 100.5, 200.5, nullptr, nullptr);
        CHECK(params_of("server.history.list") ==
              json{{"limit", 50}, {"start", 10}, {"since", 100.5}, {"before", 200.5}});
    }

    SECTION("delete names the uid") {
        api.history().delete_history_job("abc", nullptr, nullptr);
        CHECK(params_of("server.history.delete_job") == json{{"uid", "abc"}});
    }
}

TEST_CASE_METHOD(WireFixture, "the history list parser reads each job and thumbnail",
                 "[api_wire_json]") {
    std::vector<PrintHistoryJob> got;
    api.history().get_history_list(
        10, 0, 0, 0, [&](const std::vector<PrintHistoryJob>& jobs, uint64_t) { got = jobs; },
        nullptr);
    REQUIRE(client.reply_to_last(
        "server.history.list",
        {{"result",
          {{"count", 2},
           {"jobs",
            json::array(
                {{{"job_id", "a"},
                  {"filename", "x.gcode"},
                  {"metadata",
                   {{"thumbnails",
                     json::array({{{"relative_path", "t1.png"}, {"width", "400"}, {"height", 300}},
                                  {{"width", 5}}})}}}},
                 {{"job_id", "b"}, {"filename", nullptr}}})}}}}));
    REQUIRE(got.size() == 2);
    CHECK(got[0].job_id == "a");
    REQUIRE(got[0].thumbnails.size() == 1);
    CHECK(got[0].thumbnails[0].relative_path == "t1.png");
    CHECK(got[0].thumbnails[0].width == 400);
    CHECK(got[0].thumbnails[0].height == 300);
    CHECK(got[1].job_id == "b");
    CHECK(got[1].filename.empty());
}

TEST_CASE_METHOD(WireFixture, "database requests carry exactly their params", "[api_wire_json]") {
    api.database_get_item("ns", "k", nullptr, nullptr);
    CHECK(params_of("server.database.get_item") == json{{"namespace", "ns"}, {"key", "k"}});

    api.database_post_item("ns", "k", json{{"a", 1}}, nullptr, nullptr);
    CHECK(params_of("server.database.post_item") ==
          json{{"namespace", "ns"}, {"key", "k"}, {"value", {{"a", 1}}}});

    api.database_get_namespace("ns", nullptr, nullptr);
    CHECK(params_of("server.database.get_item") == json{{"namespace", "ns"}});

    api.database_delete_item("ns", "k", nullptr, nullptr);
    CHECK(params_of("server.database.delete_item") == json{{"namespace", "ns"}, {"key", "k"}});
}

TEST_CASE_METHOD(WireFixture, "database replies unwrap the stored value or default",
                 "[api_wire_json]") {
    json item = "unset";
    api.database_get_item("ns", "k", [&](const json& v) { item = v; }, nullptr);
    REQUIRE(client.reply_to_last("server.database.get_item", json::object()));
    CHECK(item.is_null());

    json ns = "unset";
    api.database_get_namespace("ns", [&](const json& v) { ns = v; }, nullptr);
    REQUIRE(
        client.reply_to_last("server.database.get_item", {{"result", {{"value", {{"a", 1}}}}}}));
    CHECK(ns == json{{"a", 1}});

    json missing = "unset";
    api.database_get_namespace("ns", [&](const json& v) { missing = v; }, nullptr);
    REQUIRE(client.reply_to_last("server.database.get_item", json::object()));
    CHECK(missing == json::object());
}

TEST_CASE_METHOD(WireFixture, "controls requests carry exactly their params", "[api_wire_json]") {
    SECTION("gcode") {
        api.execute_gcode("M115", nullptr, nullptr);
        CHECK(params_of("printer.gcode.script") == json{{"script", "M115"}});
    }

    SECTION("service restart names the service") {
        api.restart_service("crowsnest", [] {}, nullptr);
        CHECK(params_of("machine.services.restart") == json{{"service", "crowsnest"}});
    }

    SECTION("the argument-free calls send an empty object, not null") {
        api.restart_moonraker([] {}, nullptr);
        CHECK(params_of("server.restart").is_object());
        CHECK(params_of("server.restart").empty());

        api.get_sensors([](const std::vector<helix::SensorInfo>&, const json&) {}, nullptr);
        CHECK(params_of("server.sensors.list").is_object());
        CHECK(params_of("server.sensors.list").empty());
    }
}

TEST_CASE_METHOD(WireFixture, "the sensor list parser keeps keys and numeric values",
                 "[api_wire_json]") {
    std::vector<helix::SensorInfo> sensors;
    json initial;
    api.get_sensors(
        [&](const std::vector<helix::SensorInfo>& s, const json& v) {
            sensors = s;
            initial = v;
        },
        nullptr);
    REQUIRE(client.reply_to_last(
        "server.sensors.list",
        {{"result",
          {{"sensors",
            {{"fs1",
              {{"friendly_name", "Filament"},
               {"type", "mcu"},
               {"values", {{"temp", {{"value", 21.5}}}, {"note", {{"value", "x"}}}}}}},
             {"junk", 4}}}}}}));
    REQUIRE(sensors.size() == 1);
    CHECK(sensors[0].id == "fs1");
    CHECK(sensors[0].friendly_name == "Filament");
    CHECK(sensors[0].type == "mcu");
    CHECK(sensors[0].value_keys == std::vector<std::string>{"note", "temp"});
    CHECK(initial == json{{"fs1", {{"temp", 21.5}}}});
}
