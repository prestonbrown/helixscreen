// SPDX-License-Identifier: GPL-3.0-or-later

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
using helix::parse_file_roots;
using helix::PrinterState;
using helix::writable_root_path;
using nlohmann::json;

// The JSON the Moonraker API files put on the wire, and the members they read back.
//
// Each case sends one request through a recording client and compares the params
// with the exact object Moonraker expects, or feeds a reply through the parser and
// compares what came out. The file, job, queue, history and database requests, the
// restart and gcode requests and the sensor list are covered.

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
               json::array(
                   {{{"relative_path", ".thumbs/a.png"}, {"width", 32}, {"height", "48"}},
                    {{"relative_path", "/etc/elsewhere.png"}},
                    {{"relative_path", "/home/mks/printer_data/gcodes/../b.png"}},
                    {{"relative_path", "/home/mks/printer_data/gcodes/.thumbs/b/plate_.png"}}})}}}};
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
        CHECK(resolve_thumbnail_path(md.thumbnails[1].relative_path, "b") ==
              ".thumbs/b/plate_.png");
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

// Parsing of server.files.roots, against payloads measured on real printers
//
// The file manager's roots are the only thing on the HTTP API that names the
// writable config directory in absolute terms. Every other signal is relative to
// a config root we are trying to locate in the first place, which is what made
// the Creality K2 case unsolvable: Moonraker reports a "moonraker.conf" that the
// file API cannot serve, and nothing else in the API says where either lives.

namespace {

/// Captured from a stock Creality K2 Plus (192.168.30.196) on 2026-08-14.
/// Its moonraker.conf lives in /usr/share/moonraker, i.e. under no root at all.
const char* kK2Roots = R"({"result":[
  {"name":"config","path":"/mnt/UDISK/printer_data/config","permissions":"rw"},
  {"name":"logs","path":"/mnt/UDISK/printer_data/logs","permissions":"r"},
  {"name":"gcodes","path":"/mnt/UDISK/printer_data/gcodes","permissions":"rw"},
  {"name":"config_examples","path":"/usr/share/moonraker/config_examples","permissions":"r"},
  {"name":"docs","path":"/usr/share/moonraker/docs","permissions":"r"}
]})";

/// Captured from a stock Creality K1C (192.168.30.182) on 2026-08-14, the
/// working control, where moonraker.conf IS under the config root.
const char* kK1Roots = R"({"result":[
  {"name":"config","path":"/usr/data/printer_data/config","permissions":"rw"},
  {"name":"logs","path":"/usr/data/printer_data/logs","permissions":"r"},
  {"name":"gcodes","path":"/usr/data/printer_data/gcodes","permissions":"rw"}
]})";

} // namespace

TEST_CASE("parse_file_roots reads roots, their writability and the config path", "[file_roots]") {
    // A JSON-RPC response arrives as the whole envelope; a caller of the HTTP form
    // may have unwrapped it. A root with no permissions field is not assumed
    // writable: a write into a read-only root would report success.
    const struct {
        const char* name;
        const char* response;
        size_t roots;
        const char* writable_names; // the roots writable() accepts, space separated
        const char* config_path;
    } rows[] = {
        {"K2", kK2Roots, 5, "config gcodes", "/mnt/UDISK/printer_data/config"},
        {"K1", kK1Roots, 3, "config gcodes", "/usr/data/printer_data/config"},
        {"bare array", R"([{"name":"config","path":"/c","permissions":"rw"}])", 1, "config", "/c"},
        {"no permissions field", R"({"result":[{"name":"config","path":"/c"}]})", 1, "", ""},
        {"unusable entries", R"({"result":[
            {"name":"config","permissions":"rw"},
            {"path":"/orphan","permissions":"rw"},
            {"name":"gcodes","path":"/g","permissions":"rw"},
            "not-an-object",
            {"name":"logs","path":123,"permissions":"r"}
          ]})",
         1, "gcodes", ""},
        {"error object", R"({"result":{"error":"nope"}})", 0, "", ""},
        {"null", "null", 0, "", ""},
        {"number", "7", 0, "", ""},
        {"no result key", R"({"no_result":1})", 0, "", ""},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto roots = parse_file_roots(json::parse(r.response));
        CHECK(roots.size() == r.roots);
        std::string writable;
        for (const auto& root : roots) {
            if (root.writable()) {
                writable += (writable.empty() ? "" : " ") + root.name;
            }
        }
        CHECK(writable == r.writable_names);
        CHECK(writable_root_path(roots, "config") == r.config_path);
        // A read-only or absent root yields nothing to write to
        CHECK(writable_root_path(roots, "logs").empty());
        CHECK(writable_root_path(roots, "timelapse").empty());
        CHECK(writable_root_path(roots, "").empty());
    }
}

// Moonraker answers an unknown method with an error, which reads exactly like a
// firmware with no roots endpoint, so the method name is pinned here.
TEST_CASE("get_file_roots asks Moonraker for server.files.roots", "[file_roots]") {
    helix::test::FakeMoonrakerClient client;
    client.respond_to("server.files.roots", json::parse(kK2Roots));
    MoonrakerFileAPI files(client);

    std::vector<FileRoot> got;
    bool errored = false;
    files.get_file_roots([&got](const std::vector<FileRoot>& r) { got = r; },
                         [&errored](const MoonrakerError&) { errored = true; });

    CHECK(client.rpc_count("server.files.roots") == 1);
    CHECK_FALSE(errored);
    REQUIRE(got.size() == 5);
    CHECK(helix::writable_root_path(got, "config") == "/mnt/UDISK/printer_data/config");
}
