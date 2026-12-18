// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "test_helpers/scoped_env.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

namespace {

bool lists_ff_vds(MoonrakerClientMock& mock) {
    // hardware() returns a copy: hold it, or printer_objects() dangles.
    const auto hardware = mock.hardware();
    const auto& objs = hardware.printer_objects();
    return std::find(objs.begin(), objs.end(), "ff_vds") != objs.end();
}

json status_via(MoonrakerClientMock& mock, const char* method) {
    json response;
    mock.send_jsonrpc(method, json{{"objects", {{"ff_vds", nullptr}}}},
                      [&response](const json& r) { response = r; });
    REQUIRE(response.contains("result"));
    return response["result"]["status"];
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "ff_vds mock: unset leaves no ff_vds anywhere",
                 "[mock][ff_vds]") {
    helix::ScopedEnv env("HELIX_MOCK_FF_VDS", nullptr);
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    CHECK_FALSE(lists_ff_vds(mock));
    CHECK(mock.impl().ff_vds_status().empty());
    for (const char* method : {"printer.objects.query", "printer.objects.subscribe"}) {
        CAPTURE(method);
        CHECK_FALSE(status_via(mock, method).contains("ff_vds"));
    }
    // Without the module the commands are not ours.
    mock.gcode_script("VDS_DRY CHAMBER=A TEMP=55 MINUTES=480");
    CHECK(mock.impl().ff_vds_status().empty());
}

TEST_CASE_METHOD(HelixTestFixture,
                 "ff_vds mock: discovery lists it and both paths report idle chambers",
                 "[mock][ff_vds]") {
    helix::ScopedEnv env("HELIX_MOCK_FF_VDS", "1");
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    CHECK(lists_ff_vds(mock));
    for (const char* method : {"printer.objects.query", "printer.objects.subscribe"}) {
        CAPTURE(method);
        const json vds = status_via(mock, method)["ff_vds"];
        CHECK(vds["connected"] == true);
        CHECK(vds["max_temp"] == 85);
        CHECK(vds["max_minutes"] == 2880);
        CHECK(vds["config"]["E"] == 50);
        CHECK(vds["chamber_a"]["state"] == "idle");
        CHECK(vds["chamber_b"]["temperature"] == 24);
        CHECK(vds["chamber_b"]["humidity"] == 40);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "ff_vds mock: VDS_DRY, VDS_STOP and the simulation",
                 "[mock][ff_vds]") {
    helix::ScopedEnv env("HELIX_MOCK_FF_VDS", "1");
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    auto& impl = mock.impl();

    mock.gcode_script("VDS_DRY CHAMBER=A TEMP=55 MINUTES=480");
    json a = impl.ff_vds_status()["chamber_a"];
    CHECK(a["state"] == "drying");
    CHECK(a["drying"] == true);
    CHECK(a["remaining_minutes"] == 480);
    CHECK(impl.ff_vds_status()["chamber_b"]["state"] == "idle");

    // 100 s: +10 C toward 55, humidity and the timer move by one minute and a bit.
    impl.service_ff_vds(60.0);
    impl.service_ff_vds(40.0);
    a = impl.ff_vds_status()["chamber_a"];
    CHECK(a["temperature"] == 34);
    CHECK(a["humidity"] == 38);
    CHECK(a["remaining_minutes"] == 478);

    // The temperature stops at the target.
    impl.service_ff_vds(1000.0);
    CHECK(impl.ff_vds_status()["chamber_a"]["temperature"] == 55);

    mock.gcode_script("VDS_STOP CHAMBER=A");
    a = impl.ff_vds_status()["chamber_a"];
    CHECK(a["state"] == "idle");
    CHECK(a["remaining_minutes"] == 0);
}

TEST_CASE_METHOD(HelixTestFixture, "ff_vds mock: a chamber goes idle when its time runs out",
                 "[mock][ff_vds]") {
    helix::ScopedEnv env("HELIX_MOCK_FF_VDS", "1");
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    auto& impl = mock.impl();

    mock.gcode_script("VDS_DRY CHAMBER=BOTH TEMP=45 MINUTES=60");
    CHECK(impl.ff_vds_status()["chamber_a"]["state"] == "drying");
    CHECK(impl.ff_vds_status()["chamber_b"]["state"] == "drying");
    impl.service_ff_vds(60.0 * 59);
    CHECK(impl.ff_vds_status()["chamber_a"]["remaining_minutes"] == 1);
    impl.service_ff_vds(60.0 * 2);
    for (const char* chamber : {"chamber_a", "chamber_b"}) {
        CAPTURE(chamber);
        const json c = impl.ff_vds_status()[chamber];
        CHECK(c["state"] == "idle");
        CHECK(c["remaining_minutes"] == 0);
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "ff_vds mock: out-of-range arguments answer an error and change nothing",
                 "[mock][ff_vds]") {
    helix::ScopedEnv env("HELIX_MOCK_FF_VDS", "1");
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    auto& impl = mock.impl();
    const json before = impl.ff_vds_status();

    for (const char* bad :
         {"VDS_DRY CHAMBER=A TEMP=90 MINUTES=480", "VDS_DRY CHAMBER=A TEMP=44 MINUTES=480",
          "VDS_DRY CHAMBER=A TEMP=55 MINUTES=59", "VDS_DRY CHAMBER=A TEMP=55 MINUTES=2881",
          "VDS_DRY CHAMBER=C TEMP=55 MINUTES=480", "VDS_DRY CHAMBER=A MINUTES=480",
          "VDS_AUTO_DEHUMIDIFY CHAMBER=A ENABLE=2"}) {
        CAPTURE(bad);
        mock.gcode_script(bad);
        CHECK(impl.ff_vds_status() == before);
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "ff_vds mock: VDS_AUTO_DEHUMIDIFY runs a wet chamber and ENABLE=0 stops it",
                 "[mock][ff_vds]") {
    helix::ScopedEnv env("HELIX_MOCK_FF_VDS", "1");
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    auto& impl = mock.impl();

    // Chamber A sits at 40 % under its 50 % limit; B at 40 % is over its 30 % limit.
    mock.gcode_script("VDS_AUTO_DEHUMIDIFY CHAMBER=BOTH ENABLE=1");
    json st = impl.ff_vds_status();
    CHECK(st["chamber_a"]["humidity_mode"] == true);
    CHECK(st["chamber_a"]["state"] == "idle");
    CHECK(st["chamber_b"]["state"] == "dehumidifying");

    mock.gcode_script("VDS_AUTO_DEHUMIDIFY CHAMBER=B ENABLE=0");
    st = impl.ff_vds_status();
    CHECK(st["chamber_b"]["humidity_mode"] == false);
    CHECK(st["chamber_b"]["state"] == "idle");

    // ENABLE=0 also stops a running dry.
    mock.gcode_script("VDS_DRY CHAMBER=A TEMP=55 MINUTES=480");
    mock.gcode_script("VDS_AUTO_DEHUMIDIFY CHAMBER=A ENABLE=0");
    CHECK(impl.ff_vds_status()["chamber_a"]["state"] == "idle");
}

TEST_CASE_METHOD(HelixTestFixture, "ff_vds mock: offline and fault modes", "[mock][ff_vds]") {
    {
        helix::ScopedEnv env("HELIX_MOCK_FF_VDS", "offline");
        MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
        const json st = mock.impl().ff_vds_status();
        CHECK(st["connected"] == false);
        CHECK(st["error"] == "no answer on /dev/ttyUSB0");
        CHECK(st["chamber_a"].is_null());
        mock.gcode_script("VDS_DRY CHAMBER=A TEMP=55 MINUTES=480");
        CHECK(mock.impl().ff_vds_status() == st);
    }
    {
        helix::ScopedEnv env("HELIX_MOCK_FF_VDS", "fault");
        MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
        const json st = mock.impl().ff_vds_status();
        CHECK(st["connected"] == true);
        CHECK(st["chamber_b"]["faults"] == json::array({"thermistor"}));
        CHECK(st["chamber_b"]["fault_codes"] == json::array({"E007"}));
        CHECK(st["chamber_a"]["faults"].empty());
    }
}

TEST_CASE_METHOD(HelixTestFixture, "ff_vds mock: it is listed whatever the AMS mock mode",
                 "[mock][ff_vds]") {
    helix::ScopedEnv vds("HELIX_MOCK_FF_VDS", "1");
    for (const char* ams : {"none", "afc"}) {
        CAPTURE(ams);
        helix::ScopedEnv mode("HELIX_MOCK_AMS", ams);
        MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
        CHECK(lists_ff_vds(mock));
        json response;
        mock.send_jsonrpc("printer.objects.list", json::object(),
                          [&response](const json& r) { response = r; });
        REQUIRE(response.contains("result"));
        const auto& objs = response["result"]["objects"];
        CHECK(std::find(objs.begin(), objs.end(), "ff_vds") != objs.end());
    }
}
