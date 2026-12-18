// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_zoffset.cpp
 * @brief Web Setup's Z offset by material: the screen's rows and setup in the page's own
 *        words, every value inside the keypad's bounds before any save is queued, saves
 *        answered through polling, and a revert that writes the old offsets back the
 *        same way, for the printer they were made on.
 */

#include "ui_settings_material_z_offset.h"

#include "web_setup_settings.h"
#include "web_setup_zoffset.h"

#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using json = nlohmann::json;

namespace {

/// A printer whose saves finish when the case says so.
struct FakePrinter {
    int status = 2;
    bool loaded = true;
    bool supervised = false;
    std::pair<bool, bool> later{false, false};
    std::map<std::string, int> stored;
    std::vector<std::pair<std::string, double>> saves;
    std::vector<ZOffsetEndpoint::Done> waiting;
    bool enabled = false;
    bool pa_ready = true;
    bool pa_enabled = false;
    std::string printer = "p1";

    ZOffsetEndpoint::Env env() {
        ZOffsetEndpoint::Env e;
        e.read_xml = read_ui_xml;
        e.translate = [](const std::string& s) { return s; };
        e.status = [this] { return status; };
        e.table_loaded = [this] { return loaded; };
        e.firmware_supervised = [this] { return supervised; };
        e.later_steps = [this] { return later; };
        e.macro_line = "MACRO LINE";
        e.slicer_line = "SLICER LINE";
        e.materials = [] { return std::vector<std::string>{"DEFAULT", "PLA", "PETG"}; };
        e.stored_microns = [this](const std::string& m) -> std::optional<int> {
            const auto it = stored.find(m);
            return it == stored.end() ? std::nullopt : std::optional<int>(it->second);
        };
        e.note = [](const std::string& m) { return "note " + m; };
        e.save = [this](const std::string& m, double mm, ZOffsetEndpoint::Done done) {
            saves.emplace_back(m, mm);
            waiting.push_back([this, m, mm, done](bool ok, const std::string& message) {
                if (ok) {
                    stored[m] = static_cast<int>(mm * 1000.0 + (mm < 0 ? -0.5 : 0.5));
                }
                done(ok, message);
            });
        };
        e.enabled = [this] { return enabled; };
        e.set_enabled = [this](bool on) { enabled = on; };
        e.pa_ready = [this] { return pa_ready; };
        e.pa_enabled = [this] { return pa_enabled; };
        e.set_pa_enabled = [this](bool on) { pa_enabled = on; };
        e.printer_id = [this] { return printer; };
        return e;
    }

    /// The printer answers every save waiting.
    void finish(bool ok = true) {
        auto now = std::move(waiting);
        waiting.clear();
        for (auto& w : now) {
            w(ok, ok ? "Saved" : "Refused");
        }
    }
};

struct ZOffsetFixture {
    FakePrinter printer;
    ZOffsetEndpoint endpoint{printer.env()};

    json call(SetupRoute route, const std::string& body, int& status) {
        const SetupReply r = endpoint.handle(route, body);
        status = r.status;
        return json::parse(r.body, nullptr, false);
    }
};

} // namespace

TEST_CASE_METHOD(ZOffsetFixture,
                 "web zoffset: GET shows the rows when ready and the page's setup step when not",
                 "[web_setup][web_zoffset]") {
    printer.stored["PLA"] = -50;
    int status = 0;
    json j = call(SetupRoute::GetZOffset, "", status);
    REQUIRE(status == 200);
    CHECK(j["status"] == "ready");
    REQUIRE(j["materials"].size() == 3);
    CHECK(j["materials"][0]["label"] == "Any other material"); // the page's row label
    CHECK(j["materials"][0]["offset_mm"].is_null());
    CHECK(j["materials"][1]["offset_mm"] == -0.05);
    CHECK(j["max_mm"] == settings::kMaterialZOffsetMaxMm);
    CHECK(j["setup"].empty());

    // The page's later steps, while it still shows them, with their lines of code.
    printer.later = {true, true};
    j = call(SetupRoute::GetZOffset, "", status);
    REQUIRE(j["setup"].size() == 2);
    CHECK(j["setup"][0]["text"] ==
          *xml_node_text(read_ui_xml, "material_z_offset_overlay", "step_print_start"));
    CHECK(j["setup"][0]["code"] == "MACRO LINE");
    CHECK(j["setup"][1]["code"] == "SLICER LINE");
    printer.later = {false, false};

    const auto step = xml_node_text(read_ui_xml, "material_z_offset_overlay", "step_install");
    REQUIRE(step.has_value());
    printer.status = 0;
    j = call(SetupRoute::GetZOffset, "", status);
    CHECK(j["materials"].empty());
    REQUIRE(j["setup"].size() == 1);
    CHECK(j["setup"][0]["text"] == *step);

    // Firmware that supervises HelixScreen brings the macros: no install step.
    printer.supervised = true;
    j = call(SetupRoute::GetZOffset, "", status);
    CHECK(j["setup"].empty());
}

TEST_CASE_METHOD(ZOffsetFixture, "web zoffset: values outside the keypad's rules queue nothing",
                 "[web_setup][web_zoffset]") {
    int status = 0;
    for (const char* body :
         {R"({"offsets":{"PLA":1.001}})", R"({"offsets":{"PLA":-1.5}})",
          R"({"offsets":{"PLA":1e300}})", R"({"offsets":{"PLA":99999999999999999999}})",
          R"({"offsets":{"PLA":-15}})", R"({"offsets":{"PLA":"0.1"}})",
          R"({"offsets":{"PLA":null}})", R"({"offsets":{"NYLON":0.1}})", R"({"enabled":"yes"})"}) {
        CAPTURE(body);
        call(SetupRoute::ApplyZOffset, body, status);
        CHECK(status == 400);
    }
    printer.status = 1;
    call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":0.1}})", status);
    CHECK(status == 409);
    CHECK(printer.saves.empty());
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "web zoffset: a save is answered by polling until the printer's queue finishes",
                 "[web_setup][web_zoffset]") {
    int status = 0;
    json j = call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":-0.0504,"PETG":0.12}})", status);
    CHECK(status == 202);
    CHECK(j["pending"] == 2);
    REQUIRE(printer.saves.size() == 2);
    // Kept to the keypad's three decimals.
    CHECK(printer.saves[0].second == -0.05);

    call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":0.2}})", status);
    CHECK(status == 409);
    CHECK(call(SetupRoute::GetZOffset, "", status)["pending"] == 2);

    printer.finish();
    j = call(SetupRoute::GetZOffset, "", status);
    CHECK(j["pending"] == 0);
    REQUIRE(j["results"].size() == 2);
    CHECK(j["results"][0]["message"] == "Saved");
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "web zoffset: revert writes the old offsets back the same way, for the same "
                 "printer",
                 "[web_setup][web_zoffset]") {
    printer.stored["PLA"] = -50;
    int status = 0;
    call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":0.1,"PETG":0.2},"enabled":true})", status);
    printer.finish();
    REQUIRE(printer.stored["PLA"] == 100);
    REQUIRE(printer.enabled);

    const json j = call(SetupRoute::RevertZOffset, "", status);
    CHECK(status == 202);
    // PETG had no entry, and the screen cannot remove one.
    CHECK(j["skipped"] == json::array({"PETG"}));
    printer.finish();
    CHECK(printer.stored["PLA"] == -50);
    CHECK_FALSE(printer.enabled);

    call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":0.3}})", status);
    printer.finish();
    printer.printer = "p2";
    call(SetupRoute::RevertZOffset, "", status);
    CHECK(status == 409);
    CHECK(printer.stored["PLA"] == 300);
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "web zoffset: a save that finishes after the printer changed reaches nothing",
                 "[web_setup][web_zoffset]") {
    int status = 0;
    call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":0.1}})", status);
    endpoint.forget();
    printer.finish();
    const json j = call(SetupRoute::GetZOffset, "", status);
    CHECK(j["pending"] == 0);
    CHECK(j["results"].empty());
    CHECK_FALSE(endpoint.can_revert());
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "web zoffset: refused until the printer can store offsets and has read them",
                 "[web_setup][web_zoffset]") {
    int status = 0;
    printer.loaded = false;
    call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":0.1}})", status);
    CHECK(status == 409);
    printer.loaded = true;
    printer.pa_ready = false;
    call(SetupRoute::ApplyZOffset, R"({"pa_enabled":true})", status);
    CHECK(status == 400);
    CHECK(printer.saves.empty());
    CHECK_FALSE(printer.pa_enabled);
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "web zoffset: an empty POST keeps the revert, and a revert waits for saves",
                 "[web_setup][web_zoffset]") {
    printer.stored["PLA"] = -50;
    int status = 0;
    call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":0.1}})", status);
    // Still saving: the revert would race the save it reverts.
    call(SetupRoute::RevertZOffset, "", status);
    CHECK(status == 409);
    printer.finish();
    call(SetupRoute::ApplyZOffset, "{}", status);
    CHECK(status == 200);
    // The revert is still the PLA one: it writes the old value back.
    call(SetupRoute::RevertZOffset, "", status);
    CHECK(status == 202);
    printer.finish();
    CHECK(printer.stored["PLA"] == -50);
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "web zoffset: revert leaves an offset the screen saved since, and says so",
                 "[web_setup][web_zoffset]") {
    printer.stored["PLA"] = -50;
    int status = 0;
    call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":0.1}})", status);
    printer.finish();
    printer.stored["PLA"] = 150; // the screen's keypad, after the browser
    const size_t saves = printer.saves.size();
    const json j = call(SetupRoute::RevertZOffset, "", status);
    CHECK(status == 200);
    CHECK(j["changed_on_device"] == json::array({"PLA"}));
    CHECK(printer.saves.size() == saves);
    CHECK(printer.stored["PLA"] == 150);
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "web zoffset: a stored offset outside the bound is shown as out of range",
                 "[web_setup][web_zoffset]") {
    printer.stored["PLA"] = 2500;
    printer.stored["PETG"] = -1000;
    int status = 0;
    const json j = call(SetupRoute::GetZOffset, "", status);
    CHECK(j["materials"][1]["offset_mm"] == 2.5);
    CHECK(j["materials"][1]["out_of_range"] == true);
    CHECK(j["materials"][2]["out_of_range"] == false);
}

TEST_CASE("material zoffset: one bound and one rounding for the keypad and the browser",
          "[web_zoffset][material_zoffset]") {
    // Preston, 2026-12-01: 1 mm either side, on the screen and from a browser.
    CHECK(settings::kMaterialZOffsetMaxMm == 1.0);
    CHECK(settings::zoffset_in_range(1000));
    CHECK(settings::zoffset_in_range(-1000));
    CHECK_FALSE(settings::zoffset_in_range(1001));
    CHECK(settings::zoffset_microns(0.0504) == 50);
    CHECK(settings::zoffset_microns(0.0005) == 1);
    CHECK(settings::zoffset_microns(-0.0005) == -1);
}

TEST_CASE("material zoffset: the screen marks a stored value outside the bound",
          "[web_zoffset][material_zoffset]") {
    CHECK(settings::zoffset_value_text(50) == "+0.050 mm");
    CHECK(settings::zoffset_value_text(-2500).find("-2.500 mm") == 0);
    CHECK(settings::zoffset_value_text(-2500) != "-2.500 mm");
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "web zoffset: a save that failed is not reported as changed on the device",
                 "[web_setup][web_zoffset]") {
    printer.stored["PLA"] = -50;
    int status = 0;
    call(SetupRoute::ApplyZOffset, R"({"offsets":{"PLA":0.1}})", status);
    printer.finish(false);
    REQUIRE(printer.stored["PLA"] == -50);
    const json j = call(SetupRoute::RevertZOffset, "", status);
    CHECK(status == 200);
    CHECK(j["changed_on_device"].empty());
}
