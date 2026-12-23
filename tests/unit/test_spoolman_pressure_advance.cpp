// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "moonraker_spoolman_api.h"
#include "printer_state.h"
#include "spool_tag_controller.h"
#include "spoolman_active_spool_sync.h"
#include "spoolman_types.h"
#include "tune_controller.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using nlohmann::json;

TEST_CASE("parse_extra_number reads Spoolman's JSON-encoded extra values", "[spoolman][pa_tune]") {
    const json extra = {{"pressure_advance", "0.042"},
                        {"as_text", "\"0.0315\""},
                        {"raw", 0.5},
                        {"words", "\"soft\""},
                        {"broken", "{"}};
    using helix::spoolman_detail::parse_extra_number;
    CHECK(*parse_extra_number(extra, "pressure_advance") == Catch::Approx(0.042));
    CHECK(*parse_extra_number(extra, "as_text") == Catch::Approx(0.0315));
    CHECK(*parse_extra_number(extra, "raw") == Catch::Approx(0.5));
    CHECK_FALSE(parse_extra_number(extra, "words"));
    CHECK_FALSE(parse_extra_number(extra, "broken"));
    CHECK_FALSE(parse_extra_number(extra, "missing"));
    CHECK_FALSE(parse_extra_number(json::array(), "pressure_advance"));
}

TEST_CASE("encode_extra_number quotes only for a text field", "[spoolman][pa_tune]") {
    using helix::spoolman_detail::encode_extra_number;
    CHECK(encode_extra_number("float", 0.042) == "0.0420");
    CHECK(encode_extra_number("integer", 1.0) == "1.0000");
    CHECK(encode_extra_number("text", 0.042) == "\"0.0420\"");
}

TEST_CASE("a spool's filament extra carries its saved pressure advance", "[spoolman][pa_tune]") {
    json spool = {{"id", 3},
                  {"filament", {{"id", 9}, {"extra", {{"pressure_advance", "0.0375"}}}}}};
    const SpoolInfo info = helix::spoolman_detail::parse_spool_info(spool);
    REQUIRE(info.pressure_advance);
    CHECK(*info.pressure_advance == Catch::Approx(0.0375f));

    spool["filament"]["extra"] = json::object();
    CHECK_FALSE(helix::spoolman_detail::parse_spool_info(spool).pressure_advance);
}

namespace {

/// The mock API with its first spool on a filament with a real id.
struct PaRig {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, state};
    MockSpoolmanServer& server = client.spoolman_mock();
    static constexpr int kFilament = 7;

    PaRig() {
        REQUIRE_FALSE(server.get_mock_spools().empty());
        server.get_mock_spools().front().filament_id = kFilament;
    }
    void request(const char* method, const std::string& path, json body) {
        json result;
        MoonrakerError err;
        REQUIRE(server.proxy(
            {{"request_method", method}, {"path", path}, {"body", std::move(body)}}, result, err));
    }
    void define_field(const char* key, const char* type) {
        request("POST", std::string("/v1/field/filament/") + key,
                {{"name", key}, {"field_type", type}});
    }
    /// Save @p k on the filament; whether it succeeded.
    bool save(double k) {
        bool ok = false;
        api.spoolman().set_spoolman_filament_extra_number(
            kFilament, kSpoolmanPaExtraKey, "Pressure advance", k, [&]() { ok = true; },
            [](const MoonrakerError&) {});
        return ok;
    }
};

} // namespace

TEST_CASE("saving a K defines the extra field once, then writes it", "[spoolman][pa_tune]") {
    PaRig rig;
    auto& server = rig.server;

    REQUIRE(rig.save(0.042));
    REQUIRE(server.defined_filament_fields.size() == 1);
    CHECK(server.defined_filament_fields[0].first == "pressure_advance");
    CHECK(server.defined_filament_fields[0].second["field_type"] == "float");
    REQUIRE_FALSE(server.filament_updates.empty());
    CHECK(server.filament_updates.back().data["extra"]["pressure_advance"] == "0.0420");

    // The value round-trips through the spool record.
    std::optional<SpoolInfo> fetched;
    const int spool_id = server.get_mock_spools().front().id;
    rig.api.spoolman().get_spoolman_spool(
        spool_id, [&](const std::optional<SpoolInfo>& s) { fetched = s; },
        [](const MoonrakerError&) {});
    REQUIRE(fetched);
    REQUIRE(fetched->pressure_advance);
    CHECK(*fetched->pressure_advance == Catch::Approx(0.042f));

    // A second save finds the field and does not redefine it.
    REQUIRE(rig.save(0.05));
    CHECK(server.defined_filament_fields.size() == 1);
    CHECK(server.filament_updates.back().data["extra"]["pressure_advance"] == "0.0500");
}

TEST_CASE("a field the user defined as text is written as text", "[spoolman][pa_tune]") {
    PaRig rig;
    auto& server = rig.server;

    rig.define_field(kSpoolmanPaExtraKey, "text");
    server.defined_filament_fields.clear();

    REQUIRE(rig.save(0.042));
    CHECK(server.defined_filament_fields.empty());
    CHECK(server.filament_updates.back().data["extra"]["pressure_advance"] == "\"0.0420\"");
}

TEST_CASE("saving a K keeps the filament's other extra fields", "[spoolman][pa_tune]") {
    PaRig rig;
    auto& server = rig.server;
    rig.define_field("drying_note", "text");
    rig.request("PATCH", "/v1/filament/" + std::to_string(PaRig::kFilament),
                {{"extra", {{"drying_note", "\"4h at 55\""}}}});

    REQUIRE(rig.save(0.042));
    const json& extra = server.filament_updates.back().data["extra"];
    CHECK(extra["drying_note"] == "\"4h at 55\"");
    CHECK(extra["pressure_advance"] == "0.0420");
}

TEST_CASE("a filament read back as no object is never written over", "[spoolman][pa_tune]") {
    PaRig rig;
    auto& server = rig.server;
    rig.define_field(kSpoolmanPaExtraKey, "float");
    server.next_filament_get_result = json::array();
    const size_t patches = server.filament_updates.size();
    bool failed = false;
    rig.api.spoolman().set_spoolman_filament_extra_number(
        PaRig::kFilament, kSpoolmanPaExtraKey, "Pressure advance", 0.042, []() {},
        [&](const MoonrakerError&) { failed = true; });
    CHECK(failed);
    CHECK(server.filament_updates.size() == patches);
}
