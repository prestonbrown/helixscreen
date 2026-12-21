// SPDX-License-Identifier: GPL-3.0-or-later
//
// The local spool registry as a client reads it: records into SpoolInfo, the remaining-weight
// rule, the list a `spools` reply keeps, and the mock printer that serves one. Records come
// off a namespace any client can write, so most cases here are ways a record can be wrong.

#include "../test_helpers/golden_json.h"
#include "../test_helpers/scoped_env.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "spool_registry.h"

#include <cmath>
#include <fstream>
#include <limits>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;
namespace reg = helix::spool_registry;

namespace {

/// spool_3 of a registry vector: a PLA Basic of 1000 g with 100 g used.
json vector_record() {
    std::ifstream in(helix::test::golden_path("lanetag/1.x", "registry-edit-merges"));
    const json v = json::parse(in, nullptr, false);
    return v["registry_before"]["spool_3"];
}

/// A valid record of @p id that has @p used grams taken off a 1000 g spool.
json record(const std::string& id, double used = 100.0) {
    json r = vector_record();
    r["id"] = id;
    r["used_weight"] = used;
    return r;
}

/// A reply of the shape `spools` answers with.
json reply(int revision, bool full, json spools, json removed = json::array(),
           json lanes = json::object()) {
    return {{"revision", revision},
            {"full", full},
            {"spools", std::move(spools)},
            {"removed", std::move(removed)},
            {"lanes", std::move(lanes)}};
}

/// @p r with the member at @p path (a "/"-separated pointer) set to @p value.
json with(json r, const char* pointer, json value) {
    r[json::json_pointer(pointer)] = std::move(value);
    return r;
}

} // namespace

TEST_CASE("Spool registry: a record reads as the spool views draw it", "[spool_registry]") {
    const auto parsed = reg::parse_record(vector_record());
    REQUIRE(parsed);
    const SpoolInfo& s = parsed->info;
    CHECK(s.id == 3);
    CHECK(s.local_registry);
    CHECK(s.vendor == "Example");
    CHECK(s.material == "PLA");
    CHECK(s.filament_name == "PLA Basic");
    CHECK(s.color_hex == "1E88E5");
    CHECK(s.initial_weight_g == 1000.0);
    CHECK(s.remaining_weight_g == 900.0);
    CHECK(s.registered == "2026-12-18T20:00:00Z");
    CHECK(s.filament_id == 0);
    CHECK_FALSE(parsed->archived);
    CHECK(parsed->tags.empty());
    CHECK(parsed->ref() == helix::lane_tags::SpoolRef{"local", "3"});

    SECTION("what the record adds on top of a Spoolman spool") {
        json r = vector_record();
        r["tags"] = json::array({{{"uid", "04A1B2C3D4E5F6"}, {"format", "openspool"}}});
        r["last_lane"] = "lane2";
        r["archived"] = true;
        r["exported"] = {{"tracker", "spoolman"}, {"id", "12"}};
        r["spool_weight"] = 180;
        r["filament"]["multi_color_hexes"] = "FF0000,00FF00";
        r["filament"]["multi_color_direction"] = "longitudinal";
        r["filament"]["settings_extruder_temp"] = 215;
        r["filament"]["orca_filament_id"] = "OFDSrzZ8";
        const auto p = reg::parse_record(r);
        REQUIRE(p);
        CHECK(p->archived);
        CHECK(p->tags == std::vector<reg::Tag>{{"04A1B2C3D4E5F6", "openspool"}});
        CHECK(p->last_lane == "lane2");
        CHECK(p->exported == helix::lane_tags::SpoolRef{"spoolman", "12"});
        CHECK(p->info.spool_weight_g == 180.0);
        CHECK(p->info.multi_color_hexes == "FF0000,00FF00");
        CHECK(p->info.multi_color_direction == "longitudinal");
        CHECK(p->info.nozzle_temp_recommended == 215);
        CHECK(p->info.orca_filament_id == "OFDSrzZ8");
    }
    SECTION("a spool weight stated only by the vendor still counts") {
        const auto p =
            reg::parse_record(with(vector_record(), "/filament/vendor/empty_spool_weight", 230));
        REQUIRE(p);
        CHECK(p->info.spool_weight_g == 230.0);
    }
    SECTION("a maker nobody knows is an empty vendor") {
        const auto p = reg::parse_record(with(vector_record(), "/filament/vendor", nullptr));
        REQUIRE(p);
        CHECK(p->info.vendor.empty());
    }
    SECTION("a color that is not hex reads as unstated") {
        const auto p = reg::parse_record(with(vector_record(), "/filament/color_hex", "red"));
        REQUIRE(p);
        CHECK(p->info.color_hex.empty());
    }
}

TEST_CASE("Spool registry: what is left is the full weight minus what was used",
          "[spool_registry]") {
    CHECK(reg::remaining_weight(1000, std::nullopt, 100) == 900.0);
    // The spool's own full weight beats its filament's.
    CHECK(reg::remaining_weight(800, 1000, 100) == 700.0);
    CHECK(reg::remaining_weight(std::nullopt, 500, 100) == 400.0);
    // Used past the full weight leaves 0, never a negative.
    CHECK(reg::remaining_weight(1000, std::nullopt, 1200) == 0.0);
    CHECK(reg::remaining_weight(std::nullopt, std::nullopt, 100) == std::nullopt);
    CHECK(reg::remaining_weight(std::nullopt, std::nullopt, 0) == std::nullopt);
}

TEST_CASE("Spool registry: a spool with no stated full weight has an unknown remaining weight",
          "[spool_registry]") {
    json r = vector_record();
    r["initial_weight"] = nullptr;
    r["filament"]["weight"] = nullptr;
    r["used_weight"] = 100;
    const auto p = reg::parse_record(r);
    REQUIRE(p);
    CHECK_FALSE(p->info.remaining_known());
    CHECK(p->info.remaining_weight_g == SpoolInfo::kRemainingUnknown);
    // Unknown is not low and not empty.
    CHECK_FALSE(p->info.is_low());
    CHECK(p->info.remaining_percent() == 0.0);

    // Fall back to the filament's weight when the spool states none of its own.
    r["filament"]["weight"] = 750;
    const auto q = reg::parse_record(r);
    REQUIRE(q);
    CHECK(q->info.remaining_weight_g == 650.0);
    CHECK(q->info.initial_weight_g == 750.0);

    SpoolInfo half;
    half.initial_weight_g = 1000;
    half.remaining_weight_g = 50;
    CHECK(half.remaining_known());
    CHECK(half.is_low());
    half.remaining_weight_g = 0;
    CHECK(half.remaining_known());
    CHECK(half.is_low());
}

TEST_CASE("Spool registry: a record that breaks a rule is skipped", "[spool_registry]") {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    struct Bad {
        const char* what;
        const char* pointer;
        json value;
    };
    const std::vector<Bad> bad = {
        {"negative used weight", "/used_weight", -1},
        {"used weight NaN", "/used_weight", nan},
        {"used weight infinite", "/used_weight", inf},
        {"used weight text", "/used_weight", "100"},
        {"used weight null", "/used_weight", nullptr},
        {"negative initial weight", "/initial_weight", -5},
        {"negative spool weight", "/spool_weight", -5},
        {"density 0", "/filament/density", 0},
        {"density negative", "/filament/density", -1.2},
        {"density null", "/filament/density", nullptr},
        {"diameter 0", "/filament/diameter", 0},
        {"diameter NaN", "/filament/diameter", nan},
        {"negative filament weight", "/filament/weight", -1},
        {"negative empty spool weight", "/filament/vendor/empty_spool_weight", -1},
        {"temperature text", "/filament/settings_bed_temp", "hot"},
        {"id is a number", "/id", 3},
        {"id empty", "/id", ""},
        {"id with letters", "/id", "3a"},
        {"id zero", "/id", "0"},
        {"id with a leading zero", "/id", "03"},
        {"id past an int", "/id", "4294967296"},
        {"id negative", "/id", "-3"},
        {"archived text", "/archived", "false"},
        {"tags not a list", "/tags", "none"},
        {"tag without uid", "/tags", json::array({{{"format", "openspool"}}})},
        {"tag uid not hex", "/tags", json::array({{{"uid", "04ZZ"}, {"format", "x"}}})},
        {"tag uid too long", "/tags",
         json::array({{{"uid", std::string(34, 'A')}, {"format", "x"}}})},
        {"name over 256 bytes", "/filament/name", std::string(257, 'A')},
        {"comment over 1024 bytes", "/comment", std::string(1025, 'A')},
        {"location with a control character", "/location", "shelf\n2"},
        {"lot number not text", "/lot_nr", 12},
        {"first used not text", "/first_used", 12},
        {"last used not text", "/last_used", 12},
        {"registered not text", "/registered", 12},
        {"updated not text", "/updated", 12},
        {"comment with an escape", "/comment", "a\x1b[2J"},
        {"vendor name ill-formed", "/filament/vendor/name", "Ex\xFF"},
        {"vendor without a name", "/filament/vendor", json::object()},
        {"last lane not a lane name", "/last_lane", "lane 1"},
        {"exported not a ref", "/exported", "spoolman:3"},
        {"filament missing", "/filament", nullptr},
        {"direction unknown", "/filament/multi_color_direction", "diagonal"},
    };
    for (const auto& b : bad) {
        INFO(b.what);
        CHECK_FALSE(reg::parse_record(with(vector_record(), b.pointer, b.value)));
    }
    CHECK_FALSE(reg::parse_record(json::array()));
    CHECK_FALSE(reg::parse_record(json(nullptr)));
    json missing = vector_record();
    missing.erase("archived");
    CHECK_FALSE(reg::parse_record(missing));

    SECTION("the limits themselves are fine") {
        CHECK(reg::parse_record(with(vector_record(), "/filament/name", std::string(256, 'A'))));
        CHECK(reg::parse_record(with(vector_record(), "/comment", std::string(1024, 'A'))));
        CHECK(reg::parse_record(with(vector_record(), "/used_weight", 0)));
        // Used past the full weight is a spool that ran out, not a bad record.
        CHECK(reg::parse_record(with(vector_record(), "/used_weight", 5000)));
        CHECK(reg::parse_record(with(vector_record(), "/id", "2147483647")));
        // Keys a later minor adds, or an owner's own, ride along unread.
        CHECK(reg::parse_record(with(vector_record(), "/x_lanetag_note", "keep")));
    }
}

TEST_CASE("Spool registry: an id is a plain record number", "[spool_registry]") {
    CHECK(reg::parse_id("7") == 7);
    CHECK(reg::parse_id("2147483647") == 2147483647);
    CHECK_FALSE(reg::parse_id(""));
    CHECK_FALSE(reg::parse_id("0"));
    CHECK_FALSE(reg::parse_id("007"));
    CHECK_FALSE(reg::parse_id("2147483648"));
    CHECK_FALSE(reg::parse_id("1e3"));
    CHECK_FALSE(reg::parse_id("+4"));
    CHECK_FALSE(reg::parse_id(" 4"));
}

TEST_CASE("Spool registry: a list follows full and partial replies", "[spool_registry]") {
    reg::SpoolList list;
    CHECK_FALSE(list.since());

    REQUIRE(list.apply(reply(7, true, json::array({record("3"), record("4", 500)}), json::array(),
                             json{{"lane1", "3"}})));
    CHECK(list.since() == 7);
    REQUIRE(list.spools().size() == 2);
    CHECK(list.find(4)->info.remaining_weight_g == 500.0);
    CHECK(list.lanes() == std::map<std::string, int>{{"lane1", 3}});

    SECTION("a partial reply adds and replaces, and the removed ones go") {
        REQUIRE(list.apply(reply(9, false, json::array({record("4", 700), record("5")}),
                                 json::array({"3"}), json{{"lane2", "4"}})));
        CHECK(list.since() == 9);
        CHECK(list.find(3) == nullptr);
        CHECK(list.find(4)->info.remaining_weight_g == 300.0);
        CHECK(list.find(5) != nullptr);
        CHECK(list.lanes() == std::map<std::string, int>{{"lane2", 4}});
    }
    SECTION("a full reply drops what it does not list") {
        REQUIRE(list.apply(reply(12, true, json::array({record("8")}))));
        CHECK(list.spools().size() == 1);
        CHECK(list.find(8) != nullptr);
        CHECK(list.lanes().empty());
        CHECK(list.since() == 12);
    }
    SECTION("an archived record the reply carries is kept, flagged") {
        json archived = record("6");
        archived["archived"] = true;
        REQUIRE(list.apply(reply(8, false, json::array({archived}))));
        REQUIRE(list.find(6));
        CHECK(list.find(6)->archived);
    }
    SECTION("an update that fails drops the held spool instead of showing it out of date") {
        REQUIRE(list.apply(reply(8, false, json::array({with(record("3"), "/used_weight", -1)}))));
        CHECK(list.find(3) == nullptr);
        CHECK(list.find(4) != nullptr);
        CHECK(list.since() == 8);
    }
    SECTION("a bad record in a full reply is skipped and the rest are kept") {
        REQUIRE(list.apply(reply(
            10, true, json::array({with(record("3"), "/filament/density", 0), record("4")}))));
        CHECK(list.spools().size() == 1);
        CHECK(list.find(4) != nullptr);
    }
    SECTION("a lane entry whose name or id is not one is left out") {
        REQUIRE(list.apply(reply(11, false, json::array(), json::array(),
                                 json{{"lane1", "3"}, {"lane2", "x"}, {"l 3", "4"}})));
        CHECK(list.lanes() == std::map<std::string, int>{{"lane1", 3}});
    }
    SECTION("a reply that is not one changes nothing") {
        CHECK_FALSE(list.apply(json(nullptr)));
        CHECK_FALSE(list.apply(json{{"revision", 9}}));
        CHECK_FALSE(list.apply(json{{"revision", "9"}, {"full", true}, {"spools", json::array()}}));
        CHECK_FALSE(list.apply(json{{"revision", -1}, {"full", true}, {"spools", json::array()}}));
        CHECK_FALSE(list.apply(json{{"revision", 9}, {"full", true}, {"spools", "none"}}));
        CHECK(list.spools().size() == 2);
        CHECK(list.since() == 7);
    }
    SECTION("clear asks for everything again") {
        list.clear();
        CHECK(list.spools().empty());
        CHECK_FALSE(list.since());
    }
}

TEST_CASE("Spool registry: a list keeps no more records than a registry holds",
          "[spool_registry]") {
    json many = json::array();
    for (std::size_t i = 1; i <= reg::kMaxSpools + 20; ++i) {
        many.push_back(record(std::to_string(i)));
    }
    reg::SpoolList list;
    REQUIRE(list.apply(reply(1, true, many)));
    CHECK(list.spools().size() == reg::kMaxSpools);
}

TEST_CASE("Spool registry: the mock printer serves the registry in place of Spoolman",
          "[spool_registry]") {
    helix::ScopedEnv lanetag("HELIX_MOCK_LANETAG", "registry");
    helix::ScopedEnv spoolman("HELIX_MOCK_SPOOLMAN", nullptr);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24, 100.0);
    auto& impl = client.impl();

    CHECK_FALSE(impl.is_mock_spoolman_enabled());
    const json status = impl.lanetag_status();
    CHECK(status["registry"] == "active");
    CHECK(status["contract"] == "1.1");

    const auto read = impl.call_lanetag("spools", json::object());
    REQUIRE(read.ok);
    reg::SpoolList list;
    REQUIRE(list.apply(read.result));
    // Six records, one archived: the default list leaves it out.
    CHECK(list.spools().size() == 5);
    CHECK(list.since() == status["registry_revision"].get<int>());
    CHECK(list.lanes().size() == 2);
    CHECK(list.lanes().at("lane1") == 1);
    const auto archived = list.apply(impl.call_lanetag("spools", json{{"archived", true}}).result);
    CHECK(archived);
    CHECK(list.spools().size() == 6);

    bool multi_color = false;
    bool nearly_empty = false;
    for (const auto& [id, rec] : list.spools()) {
        multi_color = multi_color || rec.info.is_multi_color();
        nearly_empty =
            nearly_empty || (rec.info.remaining_known() && rec.info.remaining_weight_g < 50);
    }
    CHECK(multi_color);
    CHECK(nearly_empty);
}

TEST_CASE("Spool registry: plain lanetag mode keeps Spoolman and has no registry",
          "[spool_registry]") {
    helix::ScopedEnv lanetag("HELIX_MOCK_LANETAG", "1");
    helix::ScopedEnv spoolman("HELIX_MOCK_SPOOLMAN", nullptr);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24, 100.0);
    CHECK(client.impl().is_mock_spoolman_enabled());
    const json status = client.impl().lanetag_status();
    CHECK(status["contract"] == "1.0");
    CHECK_FALSE(status.contains("registry"));
    CHECK_FALSE(client.impl().call_lanetag("spools", json::object()).ok);
}
