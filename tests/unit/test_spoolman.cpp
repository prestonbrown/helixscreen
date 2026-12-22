// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_types.h" // SlotInfo, the target of apply_spool_to_slot
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_spoolman_api.h" // For spoolman_detail::parse_spool_info
#include "printer_state.h"
#include "spoolman_types.h" // For SpoolInfo, VendorInfo, FilamentInfo
#include "test_helpers/mock_client_subclass.h"

#include <algorithm>
#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;
TEST_CASE("SpoolInfo - remaining_percent and is_low", "[filament]") {
    // A zero or negative initial weight reads 0% rather than dividing by it, and
    // low means strictly under the threshold, 100g by default.
    struct Row {
        double initial, remaining, pct;
        std::optional<double> threshold;
        bool low;
    };
    const Row rows[] = {
        {1000, 500, 50, std::nullopt, false}, {1000, 0, 0, std::nullopt, true},
        {0, 99, 0, std::nullopt, true},       {-100, 100, 0, std::nullopt, false},
        {1000, 200, 20, 250.0, true},         {1000, 200, 20, 200.0, false},
    };
    for (const auto& row : rows) {
        INFO(row.remaining << "g of " << row.initial << "g against " << row.threshold.value_or(-1));
        SpoolInfo spool;
        spool.initial_weight_g = row.initial;
        spool.remaining_weight_g = row.remaining;
        CHECK(spool.remaining_percent() == Catch::Approx(row.pct).margin(0.001));
        CHECK((row.threshold ? spool.is_low(*row.threshold) : spool.is_low()) == row.low);
    }
}

TEST_CASE("Spoolman display names read vendor, filament name, material", "[filament]") {
    struct Row {
        std::string vendor, material, name;
        std::string spool, filament; // SpoolInfo's and FilamentInfo's display_name
    };
    const Row rows[] = {
        {"Polymaker", "PLA", "Jet Black", "Polymaker Jet Black PLA", "Polymaker Jet Black PLA"},
        {"eSUN", "PETG", "", "eSUN PETG", "eSUN PETG"},
        {"", "ABS", "Red", "Red ABS", "Red ABS"},
        {"", "", "", "Unknown Spool", "Unknown Filament"},
    };
    for (const auto& row : rows) {
        INFO("\"" << row.vendor << "\" \"" << row.material << "\" \"" << row.name << "\"");
        SpoolInfo spool;
        spool.vendor = row.vendor;
        spool.material = row.material;
        spool.filament_name = row.name;
        CHECK(spool.display_name() == row.spool);
        FilamentInfo filament;
        filament.vendor_name = row.vendor;
        filament.material = row.material;
        filament.filament_name = row.name;
        CHECK(filament.display_name() == row.filament);
    }

    VendorInfo vendor;
    CHECK(vendor.display_name() == "Unknown Vendor");
    vendor.name = "Hatchbox";
    CHECK(vendor.display_name() == "Hatchbox");
}

/// Answers the Spoolman status query with the reply a test hands it.
class StatusReplyClient : public helix::testing::MockClientSubclass {
  public:
    using MoonrakerClientMock::send_jsonrpc;

    helix::RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms,
                 bool silent,
                 std::optional<helix::rpc_error_policy::CallerIntent> intent) override {
        if (method == "server.spoolman.status") {
            success_cb(reply);
            return 1;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    json reply = json::object();
};

TEST_CASE("The Spoolman status query answers a reply it cannot read without throwing",
          "[filament][mock][1293]") {
    // A result that is no object reads as not connected, and so does a flag that is
    // neither a boolean nor a spelling of one. The spool id is read only where it is
    // a number.
    struct Odd {
        json reply;
        bool connected;
    };
    const Odd odd = GENERATE_COPY(values<Odd>({
        {json{{"result", "ok"}}, false},
        {json{{"result", nullptr}}, false},
        {json{{"result", json::array()}}, false},
        {json{{"result", {{"spoolman_connected", json::object()}}}}, false},
        {json{{"result", {{"spoolman_connected", true}, {"spool_id", "seven"}}}}, true},
    }));
    CAPTURE(odd.reply.dump());
    helix::testing::ShutdownFirst<StatusReplyClient> client;
    client.reply = odd.reply;
    MoonrakerSpoolmanAPI api(client);

    bool called = false;
    bool connected = !odd.connected;
    int active_spool_id = -1;
    api.get_spoolman_status(
        [&](bool c, int id) {
            called = true;
            connected = c;
            active_spool_id = id;
        },
        [](const MoonrakerError&) { FAIL("Error callback should not be called"); });

    REQUIRE(called);
    CHECK(connected == odd.connected);
    CHECK(active_spool_id == 0);
}

/// The mock printer and the API the Spoolman calls go through.
struct SpoolmanApiFixture {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, state};
};

TEST_CASE_METHOD(SpoolmanApiFixture,
                 "The mock keeps a created vendor, filament and spool until it is deleted",
                 "[filament][mock]") {
    auto fail = [](const MoonrakerError& err) { FAIL(err.message); };
    auto spool_by_id = [&](int id) {
        std::optional<SpoolInfo> found;
        api.spoolman().get_spoolman_spools(
            [&](const std::vector<SpoolInfo>& spools) {
                for (const auto& s : spools)
                    if (s.id == id)
                        found = s;
            },
            fail);
        return found;
    };

    VendorInfo vendor;
    api.spoolman().create_spoolman_vendor(
        {{"name", "Test Vendor"}}, [&](const VendorInfo& v) { vendor = v; }, fail);
    REQUIRE(vendor.id > 0);
    CHECK(vendor.name == "Test Vendor");

    FilamentInfo filament;
    api.spoolman().create_spoolman_filament(
        {{"vendor_id", vendor.id},
         {"material", "PETG"},
         {"name", "Blue PETG"},
         {"color_hex", "#0077B6"},
         {"density", 1.27},
         {"diameter", 1.75}},
        [&](const FilamentInfo& f) { filament = f; }, fail);
    REQUIRE(filament.id > 0);
    CHECK(filament.material == "PETG");
    CHECK(filament.filament_name == "Blue PETG");
    CHECK(filament.color_hex == "#0077B6");

    std::vector<int> listed;
    api.spoolman().get_spoolman_filaments(
        [&](const std::vector<FilamentInfo>& list) {
            for (const auto& f : list)
                listed.push_back(f.id);
        },
        fail);
    CHECK(std::count(listed.begin(), listed.end(), filament.id) == 1);

    SpoolInfo spool;
    api.spoolman().create_spoolman_spool(
        {{"filament_id", 1}, {"initial_weight", 800.0}, {"spool_weight", 200.0}},
        [&](const SpoolInfo& s) { spool = s; }, fail);
    REQUIRE(spool.id > 0);
    CHECK(spool.initial_weight_g == Catch::Approx(800.0));
    CHECK(spool.spool_weight_g == Catch::Approx(200.0));
    REQUIRE(spool_by_id(spool.id));

    bool updated = false;
    api.spoolman().update_spoolman_spool(
        spool.id, {{"remaining_weight", 42.0}, {"filament_id", filament.id}},
        [&]() { updated = true; }, fail);
    REQUIRE(updated);
    CHECK(spool_by_id(spool.id)->remaining_weight_g == Catch::Approx(42.0));
    CHECK(spool_by_id(spool.id)->filament_id == filament.id);

    bool deleted = false;
    api.spoolman().delete_spoolman_spool(spool.id, [&]() { deleted = true; }, fail);
    REQUIRE(deleted);
    CHECK_FALSE(spool_by_id(spool.id));

    // A second delete answers Spoolman's 404, as Moonraker relays it.
    MoonrakerError got;
    api.spoolman().delete_spoolman_spool(
        spool.id, []() { FAIL("success should not be called"); },
        [&](const MoonrakerError& err) { got = err; });
    CHECK(got.code == -32601);
    CHECK(got.message == "Not Found");
    CHECK(got.is_not_found());
}

// Spoolman serializes every optional numeric as present-but-null, and carries one
// integer per heater, which fills both ends of the slot's range.
TEST_CASE("parse_spool_info reads temperatures, ids and the initial weight (#1087)",
          "[filament][parsing][spoolman]") {
    struct Row {
        const char* name;
        const char* json;
        int id, filament_id, vendor_id;
        int nozzle, bed;
        double initial_g;
    };
    const Row rows[] = {
        {"set", R"({"id": 7, "initial_weight": 800,
                    "filament": {"id": 3, "weight": 1000, "vendor": {"id": 5},
                                 "settings_extruder_temp": 240, "settings_bed_temp": 80}})",
         7, 3, 5, 240, 80, 800},
        {"null", R"({"id": null, "initial_weight": null,
                     "filament": {"id": null, "weight": 750, "vendor": {"id": null},
                                  "settings_extruder_temp": null, "settings_bed_temp": null}})",
         0, 0, 0, 0, 0, 750},
        {"absent", R"({"id": 9, "remaining_weight": 600, "used_weight": 150, "filament": {}})", 9,
         0, 0, 0, 0, 750},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const SpoolInfo info = spoolman_detail::parse_spool_info(nlohmann::json::parse(row.json));
        CHECK(info.id == row.id);
        CHECK(info.filament_id == row.filament_id);
        CHECK(info.vendor_id == row.vendor_id);
        CHECK(info.nozzle_temp_recommended == row.nozzle);
        CHECK(info.bed_temp_recommended == row.bed);
        CHECK(info.initial_weight_g == Catch::Approx(row.initial_g));

        SlotInfo slot;
        apply_spool_to_slot(slot, info);
        CHECK(slot.nozzle_temp_min == row.nozzle);
        CHECK(slot.nozzle_temp_max == row.nozzle);
        CHECK(slot.bed_temp == row.bed);
    }
}

TEST_CASE_METHOD(SpoolmanApiFixture,
                 "get_spoolman_filaments reads Spoolman's single temperature onto the range",
                 "[filament][parsing][spoolman]") {
    client.spoolman_mock().get_mock_spools().clear();
    client.spoolman_mock().add_vendor(1, "Polymaker");
    client.spoolman_mock().add_filament(100, 1, "PETG", "FF0000");

    // The server stores one value; seed it through the PATCH Spoolman accepts.
    bool patched = false;
    api.spoolman().update_spoolman_filament(
        100, {{"settings_extruder_temp", 240}, {"settings_bed_temp", 80}},
        [&]() { patched = true; }, [](const MoonrakerError&) {});
    REQUIRE(patched);

    std::vector<FilamentInfo> got;
    api.spoolman().get_spoolman_filaments([&](const std::vector<FilamentInfo>& f) { got = f; },
                                          [](const MoonrakerError&) {});
    REQUIRE_FALSE(got.empty());
    CHECK(got[0].id == 100);
    CHECK(got[0].nozzle_temp_min == 240);
    CHECK(got[0].nozzle_temp_max == 240);
    CHECK(got[0].bed_temp_min == 80);
    CHECK(got[0].bed_temp_max == 80);
}

// spool_name means a filament name (docs/specs/filament_slots.md: distinct from
// vendor and material). Spoolman's arrives as filament.name.
TEST_CASE("apply_spool_to_slot hands the slot the real filament name",
          "[filament][spoolman][regression]") {
    const SpoolInfo spool = spoolman_detail::parse_spool_info(nlohmann::json::parse(R"({
        "id": 42,
        "filament": {
            "id": 12,
            "name": "Ambrosia Pink",
            "material": "PLA",
            "multi_color_hexes": "#D4AF37,#C0C0C0",
            "vendor": {"id": 4, "name": "Polymaker"}
        }
    })"));

    SlotInfo slot;
    apply_spool_to_slot(slot, spool);

    CHECK(slot.spool_name == "Ambrosia Pink");
    CHECK(slot.brand == "Polymaker");
    CHECK(slot.material == "PLA");
    CHECK(slot.spoolman_id == 42);
    CHECK(slot.multi_color_hexes == "#D4AF37,#C0C0C0");

    // Blank is the unset sentinel the slot/override merge expects.
    SpoolInfo bare;
    bare.vendor = "eSUN";
    bare.material = "PETG";
    SlotInfo bare_slot;
    apply_spool_to_slot(bare_slot, bare);
    CHECK(bare_slot.spool_name.empty());
}

static std::vector<SpoolInfo> make_filter_test_spools() {
    std::vector<SpoolInfo> spools;

    SpoolInfo s1;
    s1.id = 1;
    s1.vendor = "Polymaker";
    s1.material = "PLA";
    s1.filament_name = "Jet Black";
    s1.location = "Shelf A";
    spools.push_back(s1);

    SpoolInfo s2;
    s2.id = 2;
    s2.vendor = "eSUN";
    s2.material = "PETG";
    s2.filament_name = "Blue";
    spools.push_back(s2);

    SpoolInfo s3;
    s3.id = 3;
    s3.vendor = "Polymaker";
    s3.material = "ASA";
    s3.filament_name = "Red";
    s3.location = "Shelf A";
    spools.push_back(s3);

    SpoolInfo s4;
    s4.id = 42;
    s4.vendor = "Hatchbox";
    s4.material = "PLA";
    s4.filament_name = "White";
    spools.push_back(s4);

    return spools;
}

// Spools: #1 Polymaker PLA Jet Black (Shelf A), #2 eSUN PETG Blue, #3 Polymaker
// ASA Red (Shelf A), #42 Hatchbox PLA White. Every term must match (AND), case
// is ignored, and a term matches by substring or, failing that, within an edit
// distance that tightens to one edit for three-character terms.
TEST_CASE("filter_spools matches every term against id, vendor, material, name and location",
          "[filament][filter]") {
    const auto spools = make_filter_test_spools();
    struct Row {
        const char* query;
        std::vector<int> ids;
    };
    const Row rows[] = {
        {"", {1, 2, 3, 42}},
        {"   ", {1, 2, 3, 42}},
        {"PLA", {1, 42}},
        {"polymaker", {1, 3}},
        {"polymaker pla", {1}},
        {"ESUN petg", {2}},
        {"#42", {42}},
        {"42", {42}},
        {"blue", {2}},
        {"nonexistent", {}},
        {"shelf", {1, 3}},
        {"shelf pla", {1}},
        {"hatchbox", {42}}, // a spool with no location still matches
        {"poly", {1, 3}},
        // Typos: a dropped letter, a wrong letter, a transposition.
        {"polmaker", {1, 3}},
        {"peyg", {2}},
        {"htachbox", {42}},
        {"polmaker pla", {1}},
        {"pls", {1, 42}},
        {"xya", {}},
        {"xyz", {}},
    };
    for (const auto& row : rows) {
        INFO("query \"" << row.query << "\"");
        std::vector<int> got;
        for (const auto& s : filter_spools(spools, row.query))
            got.push_back(s.id);
        CHECK(got == row.ids);
    }
    CHECK(filter_spools(std::vector<SpoolInfo>{}, "PLA").empty());
}

TEST_CASE("filter_spools gives the inline result over prebuilt or stale searchable text",
          "[filament][filter]") {
    const auto spools = make_filter_test_spools();
    std::vector<std::string> prebuilt;
    for (const auto& s : spools)
        prebuilt.push_back(build_searchable_text(s));
    // Wrong size, as after the inventory changed since the precompute.
    const std::vector<std::string> stale(2, "#1 whatever");

    auto ids = [](const std::vector<SpoolInfo>& found) {
        std::vector<int> out;
        for (const auto& s : found)
            out.push_back(s.id);
        return out;
    };
    for (const char* q : {"", "poly", "polymeker", "#42", "polymaker shelf", "zzz nothing"}) {
        INFO("query: " << q);
        CHECK(ids(filter_spools(spools, q, prebuilt)) == ids(filter_spools(spools, q)));
        CHECK(ids(filter_spools(spools, q, stale)) == ids(filter_spools(spools, q)));
    }
}

namespace {

/// Build a spool with explicit timestamps for ordering tests.
SpoolInfo dated_spool(int id, const std::string& last_used, const std::string& registered) {
    SpoolInfo s;
    s.id = id;
    s.last_used = last_used;
    s.registered = registered;
    return s;
}

} // namespace

// The key is max(last_used, registered), so a never-used spool competes on its
// registration date. Equal keys go by id, higher first.
TEST_CASE("sort_spools_by_recency puts the most recently used or registered spool first (#1071)",
          "[filament][spoolman][sort]") {
    struct Row {
        const char* name;
        std::vector<SpoolInfo> spools;
        std::vector<int> want;
    };
    const Row rows[] = {
        {"a newly added never-used spool",
         {dated_spool(11, "2026-07-18T09:00:00", "2026-01-02T00:00:00"),
          dated_spool(21, "", "2026-07-19T08:00:00")},
         {21, 11}},
        {"a used spool over an older-registered unused one",
         {dated_spool(30, "", "2026-07-15T00:00:00"),
          dated_spool(31, "2026-07-19T00:00:00", "2026-03-01T00:00:00")},
         {31, 30}},
        {"registration after its own last use",
         {dated_spool(40, "", "2026-05-01T00:00:00"),
          dated_spool(42, "2026-01-01T00:00:00", "2026-06-01T00:00:00")},
         {42, 40}},
        {"undated and unreadable ones last, however old the dated one",
         {dated_spool(60, "", ""), dated_spool(61, "", "not-a-timestamp"),
          dated_spool(62, "", "2020-01-01T00:00:00")},
         {62, 61, 60}},
        {"ties in any fetch order",
         {dated_spool(3, "", "2026-05-05T00:00:00"), dated_spool(1, "", "2026-05-05T00:00:00"),
          dated_spool(2, "", "2026-05-05T00:00:00")},
         {3, 2, 1}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto spools = row.spools;
        sort_spools_by_recency(spools);
        std::vector<int> got;
        for (const auto& s : spools)
            got.push_back(s.id);
        CHECK(got == row.want);
    }
}

TEST_CASE("parse_spool_timestamp handles the timestamp shapes Spoolman emits",
          "[filament][spoolman][sort]") {
    // Naive and explicit-UTC forms of the same instant agree.
    const auto naive = parse_spool_timestamp("2026-07-19T12:34:56");
    const auto zulu = parse_spool_timestamp("2026-07-19T12:34:56Z");
    REQUIRE(naive.has_value());
    REQUIRE(zulu.has_value());
    CHECK(*naive == *zulu);

    // Fractional seconds are accepted and truncated.
    const auto frac = parse_spool_timestamp("2026-07-19T12:34:56.123456Z");
    REQUIRE(frac.has_value());
    CHECK(*frac == *zulu);

    // A +02:00 offset is two hours EARLIER in UTC than the same wall-clock in Z.
    const auto plus2 = parse_spool_timestamp("2026-07-19T12:34:56+02:00");
    REQUIRE(plus2.has_value());
    CHECK(*plus2 == *zulu - 2 * 3600);

    // This is exactly the case string comparison gets wrong: lexically
    // "...56+02:00" > "...56Z" is false, yet the +02:00 instant is earlier.
    // Parsing gives the correct relation regardless of suffix.
    const auto minus5 = parse_spool_timestamp("2026-07-19T12:34:56-05:00");
    REQUIRE(minus5.has_value());
    CHECK(*minus5 == *zulu + 5 * 3600);

    // Junk and empties yield nullopt rather than a bogus epoch.
    CHECK_FALSE(parse_spool_timestamp("").has_value());
    CHECK_FALSE(parse_spool_timestamp("nope").has_value());
    CHECK_FALSE(parse_spool_timestamp("2026-07-19").has_value()); // date only, too short
}

TEST_CASE("parse_external_filament reads Spoolman's ExternalFilament shape",
          "[spoolman][spoolman_db]") {
    using helix::spoolman_detail::parse_external_filament;

    SECTION("a single-colour entry") {
        auto f = parse_external_filament(nlohmann::json::parse(R"({
            "id": "polymaker_pla_polyliteplablack_1000_175_n", "manufacturer": "Polymaker",
            "name": "PolyLite PLA Black", "material": "PLA", "density": 1.24, "weight": 1000,
            "spool_weight": 140, "diameter": 1.75, "color_hex": "1A1A1A",
            "extruder_temp": 210, "bed_temp": 60, "translucent": false, "glow": false
        })"));
        REQUIRE(f.has_value());
        CHECK(f->id == "polymaker_pla_polyliteplablack_1000_175_n");
        CHECK(f->manufacturer == "Polymaker");
        CHECK(f->name == "PolyLite PLA Black");
        CHECK(f->material == "PLA");
        CHECK(f->color_hex == "1A1A1A");
        CHECK(f->color_hexes.empty());
        CHECK(f->density == Catch::Approx(1.24f));
        CHECK(f->diameter == Catch::Approx(1.75f));
        CHECK(f->weight == Catch::Approx(1000.0f));
        CHECK(f->spool_weight == Catch::Approx(140.0f));
        CHECK(f->extruder_temp == 210);
        CHECK(f->bed_temp == 60);
    }

    SECTION("a multi-colour entry with the optional fields omitted") {
        // Spoolman serves the catalog with response_model_exclude_none.
        auto f = parse_external_filament(nlohmann::json::parse(R"({
            "id": "esun_silkpla_rainbow", "manufacturer": "eSUN", "name": "Silk PLA Rainbow",
            "material": "PLA", "density": 1.24, "weight": 1000, "diameter": 1.75,
            "color_hexes": ["E53935", "FFEB3B"], "multi_color_direction": "coaxial",
            "translucent": false, "glow": false
        })"));
        REQUIRE(f.has_value());
        CHECK(f->color_hex.empty());
        CHECK(f->color_hexes == std::vector<std::string>{"E53935", "FFEB3B"});
        CHECK(f->multi_color_direction == "coaxial");
        CHECK(f->spool_weight == 0.0f);
        CHECK(f->extruder_temp == 0);
        CHECK(f->bed_temp == 0);
    }

    SECTION("malformed entries never throw") {
        CHECK_FALSE(parse_external_filament(nlohmann::json::array()).has_value());
        CHECK_FALSE(parse_external_filament(nlohmann::json("x")).has_value());
        CHECK_FALSE(parse_external_filament(nlohmann::json::object()).has_value());
        CHECK_FALSE(parse_external_filament({{"id", 12}, {"name", "numeric id"}}).has_value());

        std::optional<ExternalFilament> f;
        REQUIRE_NOTHROW(f = parse_external_filament({{"id", "odd"},
                                                     {"manufacturer", nullptr},
                                                     {"density", "heavy"},
                                                     {"extruder_temp", nullptr},
                                                     {"color_hexes", {"FF0000", 7, nullptr}}}));
        REQUIRE(f.has_value());
        CHECK(f->manufacturer.empty());
        CHECK(f->density == 0.0f);
        CHECK(f->extruder_temp == 0);
        CHECK(f->color_hexes == std::vector<std::string>{"FF0000"});
    }
}

TEST_CASE_METHOD(SpoolmanApiFixture,
                 "search_spoolman_external_filaments searches the catalog through the proxy",
                 "[spoolman][spoolman_db]") {
    size_t found = 0;
    api.spoolman().search_spoolman_external_filaments(
        "pla", 2, [&](const std::vector<ExternalFilament>& r) { found = r.size(); },
        [](const MoonrakerError& err) { FAIL(err.message); });
    CHECK(found == 2);

    // An older server answers not-found.
    client.spoolman_mock().set_external_search_supported(false);
    MoonrakerError got;
    api.spoolman().search_spoolman_external_filaments(
        "poly", 25, [](const std::vector<ExternalFilament>&) { FAIL("no route"); },
        [&](const MoonrakerError& err) { got = err; });
    CHECK(got.is_not_found());

    // Spoolman not connected leaves the method itself missing, which is not a not-found.
    client.set_mock_spoolman_enabled(false);
    got = {};
    api.spoolman().search_spoolman_external_filaments(
        "poly", 25, [](const std::vector<ExternalFilament>&) { FAIL("no spoolman"); },
        [&](const MoonrakerError& err) { got = err; });
    CHECK(got.code == -32601);
    CHECK_FALSE(got.is_not_found());
}

TEST_CASE("Spoolman currency setting decodes its JSON-encoded value",
          "[filament][spoolman][price]") {
    // Spoolman stores every setting value as JSON text, so the code arrives quoted.
    CHECK(spoolman_detail::parse_spoolman_currency(
              json{{"value", "\"EUR\""}, {"is_set", false}, {"type", "string"}}) == "EUR");
    CHECK(spoolman_detail::parse_spoolman_currency(json{{"value", "\"USD\""}}) == "USD");

    // Unquoted, missing or not an object: no currency rather than a guess.
    CHECK(spoolman_detail::parse_spoolman_currency(json{{"value", "EUR"}}).empty());
    CHECK(spoolman_detail::parse_spoolman_currency(json{{"value", "12"}}).empty());
    CHECK(spoolman_detail::parse_spoolman_currency(json::object()).empty());
    CHECK(spoolman_detail::parse_spoolman_currency(json::array()).empty());
}

TEST_CASE("A spool's price falls back to its filament's", "[filament][spoolman][price]") {
    json spool = {{"id", 7}, {"price", 24.5}, {"filament", {{"id", 3}, {"price", 19.99}}}};
    SpoolInfo own = spoolman_detail::parse_spool_info(spool);
    CHECK(own.effective_price() == Catch::Approx(24.5));

    // Spoolman leaves the spool's price null when the filament's applies.
    spool["price"] = nullptr;
    SpoolInfo inherited = spoolman_detail::parse_spool_info(spool);
    CHECK(inherited.price == 0);
    CHECK(inherited.effective_price() == Catch::Approx(19.99));

    spool["filament"]["price"] = nullptr;
    CHECK(spoolman_detail::parse_spool_info(spool).effective_price() == 0);
}

TEST_CASE("Spool prices format in the configured currency", "[filament][spoolman][price]") {
    CHECK(format_price_with_currency(24.5, "USD") == "$24.50");
    CHECK(format_price_with_currency(24.5, "EUR") == "\xE2\x82\xAC"
                                                     "24.50");
    CHECK(format_price_with_currency(24.5, "gbp") == "\xC2\xA3"
                                                     "24.50");
    // Yen and won have no minor unit.
    CHECK(format_price_with_currency(2500, "JPY") == "\xC2\xA5"
                                                     "2500");
    CHECK(format_price_with_currency(30000, "KRW") == "30000 KRW");
    // A code without a symbol the fonts carry follows the amount.
    CHECK(format_price_with_currency(31.9, "CHF") == "31.90 CHF");
    // No currency known: the bare amount.
    CHECK(format_price_with_currency(24.5, "") == "24.50");
    // No price: nothing to show.
    CHECK(format_price_with_currency(0, "EUR").empty());
    CHECK(format_price_with_currency(-1, "EUR").empty());
}
