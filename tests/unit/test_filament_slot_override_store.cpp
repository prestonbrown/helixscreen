// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The lane record store: Lane Status Surface §5 records in Moonraker's database, read
// whole and written through, with no local copy.
#include "../helix_test_fixture.h"
#include "../test_helpers/mock_printer.h"
#include "ams_types.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "moonraker_api_mock.h"
#include "moonraker_spoolman_api.h"
#include "spoolman_types.h"

#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ams::FilamentSlotOverride;
using helix::ams::FilamentSlotOverrideStore;
using helix::ams::LaneKeyStyle;
using nlohmann::json;

namespace {

FilamentSlotOverride polymaker_pla() {
    FilamentSlotOverride o;
    o.brand = "Polymaker";
    o.spool_name = "PolyTerra";
    o.material = "PLA";
    o.color_rgb = 0xFF5500;
    o.color_set = true;
    o.color_name = "Sunrise";
    o.spoolman_id = 42;
    o.spoolman_filament_id = 55;
    o.remaining_weight_g = 850.0f;
    o.total_weight_g = 1000.0f;
    o.catalog_id = "polymaker-polyterra-pla";
    o.product_name = "PolyTerra PLA";
    o.loaded = true;
    return o;
}

/// Run @p store's reload and return what it handed back.
std::unordered_map<int, helix::ams::LaneDataRecord> read_back(FilamentSlotOverrideStore& store) {
    std::unordered_map<int, helix::ams::LaneDataRecord> out;
    bool called = false;
    store.reload_async([&](std::unordered_map<int, helix::ams::LaneDataRecord> records) {
        out = std::move(records);
        called = true;
    });
    REQUIRE(called);
    return out;
}

} // namespace

// Record shape (Lane Status Surface §5)

TEST_CASE("a record HelixScreen writes carries the Lane Status Surface keys",
          "[filament_slot_override]") {
    const json j = helix::ams::to_lane_data_record(2, polymaker_pla());
    CHECK(j["lss_version"] == "0.1");
    CHECK(j["writer"] == "helixscreen");
    CHECK(j["lane"] == "2");
    CHECK(j["lane_name"] == "lane3");
    CHECK(j["loaded"] == true);
    CHECK(j["color"] == "#FF5500");
    CHECK(j["material"] == "PLA");
    CHECK(j["filament_type"] == "PLA");
    CHECK(j["vendor_name"] == "Polymaker");
    CHECK(j["name"] == "PolyTerra");
    CHECK(j["spool_id"] == 42);
    CHECK(j["spoolman_filament_id"] == 55);
    CHECK(j["remaining_weight_g"] == 850.0f);
    CHECK(j["total_weight_g"] == 1000.0f);
    CHECK(j["nozzle_temp"].is_number());
    CHECK(j["bed_temp"].is_number());
    CHECK(j["helix_color_name"] == "Sunrise");
    CHECK(j["helix_catalog_id"] == "polymaker-polyterra-pla");
    CHECK(j["helix_product_name"] == "PolyTerra PLA");
    // Spellings only older readers used are not written.
    CHECK_FALSE(j.contains("vendor"));
    CHECK_FALSE(j.contains("spool_name"));
    CHECK_FALSE(j.contains("helix_material"));
    CHECK_FALSE(j.contains("helix_declared"));
    CHECK_FALSE(j.contains("helix_locked_color"));
}

TEST_CASE("a record states unknown as null, never a placeholder", "[filament_slot_override]") {
    const json j = helix::ams::to_lane_data_record(0, FilamentSlotOverride{});
    for (const char* key : {"loaded", "color", "material", "filament_type", "vendor_name", "name",
                            "spool_id", "spoolman_filament_id", "filament_id", "nozzle_temp",
                            "bed_temp", "remaining_weight_g", "total_weight_g"}) {
        INFO(key);
        REQUIRE(j.contains(key));
        CHECK(j[key].is_null());
    }
    // HelixScreen's own keys are left out rather than nulled.
    CHECK_FALSE(j.contains("helix_color_name"));
    CHECK_FALSE(j.contains("helix_fingerprint"));
}

TEST_CASE("a tool changer's record names its lane by its T key", "[filament_slot_override]") {
    const json j = helix::ams::to_lane_data_record(1, FilamentSlotOverride{}, LaneKeyStyle::Tool);
    CHECK(j["lane"] == "1");
    CHECK(j["lane_name"] == "T1");
}

TEST_CASE("a record reads back as what was written", "[filament_slot_override]") {
    const FilamentSlotOverride o = polymaker_pla();
    const auto parsed = helix::ams::from_lane_data_record(helix::ams::to_lane_data_record(0, o));
    REQUIRE(parsed.has_value());
    const FilamentSlotOverride& r = parsed->second;
    CHECK(r.brand == o.brand);
    CHECK(r.spool_name == o.spool_name);
    CHECK(r.material == o.material);
    CHECK(r.color_set);
    CHECK(r.color_rgb == o.color_rgb);
    CHECK(r.color_name == o.color_name);
    CHECK(r.spoolman_id == o.spoolman_id);
    CHECK(r.spoolman_filament_id == o.spoolman_filament_id);
    CHECK(r.catalog_id == o.catalog_id);
    CHECK(r.product_name == o.product_name);
    CHECK(r.loaded == std::optional<bool>(true));
}

TEST_CASE("a record names a registry spool by its ref, and a Spoolman one by spool_id",
          "[filament_slot_override][local_spools]") {
    FilamentSlotOverride o = polymaker_pla();
    // With no registry spool the record has no such key.
    CHECK_FALSE(helix::ams::to_lane_data_record(0, o).contains("spool"));

    helix::set_spool_link(o, helix::LinkedSpool::local(7));
    const json j = helix::ams::to_lane_data_record(0, o);
    CHECK(j["spool"] == json{{"tracker", "local"}, {"id", "7"}});
    CHECK(j["spool_id"].is_null());
    const auto parsed = helix::ams::from_lane_data_record(j);
    REQUIRE(parsed.has_value());
    CHECK(parsed->second.local_spool_id == 7);
    CHECK(parsed->second.spoolman_id == 0);

    const auto read = [&](const json& ref, const json& spool_id) {
        json r = j;
        r["spool"] = ref;
        r["spool_id"] = spool_id;
        const auto back = helix::ams::from_lane_data_record(r);
        REQUIRE(back.has_value());
        return std::make_pair(back->second.local_spool_id, back->second.spoolman_id);
    };
    const auto none = std::make_pair(0, 0);
    CHECK(read({{"tracker", "spoolman"}, {"id", "7"}}, nullptr) == none);
    CHECK(read({{"tracker", "local"}, {"id", 7}}, nullptr) == none);
    CHECK(read({{"tracker", "local"}, {"id", "07"}}, nullptr) == none);
    CHECK(read({{"tracker", "local"}, {"id", "-7"}}, nullptr) == none);
    CHECK(read({{"tracker", "local"}, {"id", "99999999999"}}, nullptr) == none);
    CHECK(read("local", nullptr) == none);
    // A record stating both is linked to the Spoolman spool alone.
    CHECK(read({{"tracker", "local"}, {"id", "7"}}, 12) == std::make_pair(0, 12));
}

TEST_CASE("a record with no writer still reads, by its legacy spellings",
          "[filament_slot_override]") {
    const json legacy = {{"lane", "1"},
                         {"vendor", "Hatchbox"},
                         {"spool_name", "Basic"},
                         {"helix_material", "PETG-CF"},
                         {"material", "PETG"},
                         {"helix_spoolman_filament_id", 9},
                         {"spoolman_vendor_id", 4},
                         {"color_name", "Ink"},
                         {"color", "#112233"}};
    const auto parsed = helix::ams::from_lane_data_record(legacy);
    REQUIRE(parsed.has_value());
    CHECK(parsed->first == 1);
    const FilamentSlotOverride& r = parsed->second;
    CHECK(r.brand == "Hatchbox");
    CHECK(r.spool_name == "Basic");
    CHECK(r.material == "PETG-CF");
    CHECK(r.spoolman_filament_id == 9);
    CHECK(r.spoolman_vendor_id == 4);
    CHECK(r.color_name == "Ink");
    CHECK(r.color_rgb == 0x112233);
    CHECK_FALSE(r.loaded.has_value());
}

TEST_CASE("a numeric filament_id is Spoolman's filament id", "[filament_slot_override]") {
    // Happy Hare writes Spoolman's filament id there (Lane Status Surface §7).
    const auto parsed = helix::ams::from_lane_data_record(json{{"lane", "0"}, {"filament_id", 17}});
    REQUIRE(parsed.has_value());
    CHECK(parsed->second.spoolman_filament_id == 17);
    CHECK(parsed->second.spoolman_orca_filament_id.empty());
}

TEST_CASE("another tool's matchable material reads when no precise type is stated",
          "[filament_slot_override]") {
    const auto parsed = helix::ams::from_lane_data_record(json{{"lane", "0"}, {"material", "ABS"}});
    REQUIRE(parsed.has_value());
    CHECK(parsed->second.material == "ABS");
}

TEST_CASE("a material Orca cannot match leaves material null and keeps the precise type",
          "[filament_slot_override]") {
    FilamentSlotOverride o;
    o.material = "PPS-CF";
    const json j = helix::ams::to_lane_data_record(0, o);
    CHECK(j["material"].is_null());
    CHECK(j["filament_type"] == "PPS-CF");
}

TEST_CASE("a lane record files whole as the Record source", "[filament_slot_override][lane]") {
    const helix::ams::Observation obs = helix::ams::record_observation(polymaker_pla());
    CHECK(obs.source == helix::ams::ObservationSource::Record);
    CHECK(obs.brand == std::optional<std::string>("Polymaker"));
    CHECK(obs.spoolman_id == std::optional<int>(42));
    CHECK(obs.remaining_weight_g == std::optional<float>(850.0f));

    // Unknown is unobserved, so it states nothing over another source.
    const helix::ams::Observation blank = helix::ams::record_observation(FilamentSlotOverride{});
    CHECK_FALSE(blank.brand.has_value());
    CHECK_FALSE(blank.color_rgb.has_value());
    CHECK_FALSE(blank.spoolman_id.has_value());
    CHECK_FALSE(blank.remaining_weight_g.has_value());
}

// Writing and reading the database

TEST_CASE("a save writes the record under the slot's key with a scan time",
          "[filament_slot_override]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    bool ok = false;
    store.save_async(0, polymaker_pla(), [&](bool success, std::string) { ok = success; });
    REQUIRE(ok);
    const json stored = printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(stored.is_object());
    CHECK(stored["writer"] == "helixscreen");
    CHECK(stored["vendor_name"] == "Polymaker");
    CHECK(stored["scan_time"].is_string());
}

TEST_CASE("a save the database refuses reports an error and writes nothing",
          "[filament_slot_override]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    printer.client.fail_next("server.database.post_item");
    bool done = false;
    bool ok = true;
    store.save_async(0, polymaker_pla(), [&](bool success, std::string) {
        ok = success;
        done = true;
    });
    REQUIRE(done);
    CHECK_FALSE(ok);
    CHECK(printer.client.mock_db_get("lane_data", "lane1").is_null());
}

TEST_CASE("a clear deletes the slot's record and leaves the others", "[filament_slot_override]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    store.save_async(0, polymaker_pla(), nullptr);
    store.save_async(1, polymaker_pla(), nullptr);
    bool ok = false;
    store.clear_async(0, [&](bool success, std::string) { ok = success; });
    CHECK(ok);
    CHECK(printer.client.mock_db_get("lane_data", "lane1").is_null());
    CHECK_FALSE(printer.client.mock_db_get("lane_data", "lane2").is_null());
}

TEST_CASE("a write that lands tells the store's owner to read again", "[filament_slot_override]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    int written = 0;
    store.set_on_written([&written]() { ++written; });
    store.save_async(0, polymaker_pla(), nullptr);
    CHECK(written == 1);
    store.clear_async(0, nullptr);
    CHECK(written == 2);
    printer.client.fail_next("server.database.post_item");
    store.save_async(0, polymaker_pla(), nullptr);
    CHECK(written == 2);
}

TEST_CASE("a read hands back every record, matched by its lane field", "[filament_slot_override]") {
    MockPrinter printer;
    printer.client.mock_db_set("lane_data", "gate_0", json{{"lane", "3"}, {"material", "ABS"}});
    printer.client.mock_db_set("lane_data", "seated", json(2));
    FilamentSlotOverrideStore store(&printer.api, "ace");
    const auto records = read_back(store);
    REQUIRE(records.size() == 1);
    REQUIRE(records.count(3) == 1);
    CHECK(records.at(3).record.material == "ABS");
}

TEST_CASE("two records naming one slot: the one under our key wins", "[filament_slot_override]") {
    const json doc = {{"T0", {{"lane", "0"}, {"material", "PLA"}}},
                      {"lane1", {{"lane", "0"}, {"material", "PETG"}}}};
    auto tool = helix::ams::parse_namespace_document(doc, LaneKeyStyle::Tool);
    REQUIRE(tool.count(0) == 1);
    CHECK(tool.at(0).record.material == "PLA");
    auto lane = helix::ams::parse_namespace_document(doc, LaneKeyStyle::Lane);
    REQUIRE(lane.count(0) == 1);
    CHECK(lane.at(0).record.material == "PETG");
}

TEST_CASE("a namespace nothing has written reads as empty", "[filament_slot_override]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    CHECK(read_back(store).empty());
}

TEST_CASE("a read the database refuses calls the failure path", "[filament_slot_override]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    printer.client.fail_next("server.database.get_item");
    int read = 0;
    int failed = 0;
    store.reload_async([&](std::unordered_map<int, helix::ams::LaneDataRecord>) { ++read; },
                       [&]() { ++failed; });
    CHECK(read == 0);
    CHECK(failed == 1);
}

// The writer rule (Lane Status Surface S2)

TEST_CASE("a record another producer writes is never overwritten",
          "[filament_slot_override][writer_rule]") {
    MockPrinter printer;
    const json theirs = {{"lane", "0"}, {"writer", "openams_spoolman"}, {"spool_id", 7}};
    printer.client.mock_db_set("lane_data", "lane1", theirs);
    FilamentSlotOverrideStore store(&printer.api, "openams");
    store.adopt_read(read_back(store));

    bool ok = true;
    std::string error;
    store.save_async(0, polymaker_pla(), [&](bool success, std::string err) {
        ok = success;
        error = std::move(err);
    });
    CHECK_FALSE(ok);
    CHECK(error.find("openams_spoolman") != std::string::npos);
    CHECK(printer.client.mock_db_get("lane_data", "lane1") == theirs);

    ok = true;
    store.clear_async(0, [&](bool success, std::string) { ok = success; });
    CHECK_FALSE(ok);
    CHECK(printer.client.mock_db_get("lane_data", "lane1") == theirs);
}

TEST_CASE("a legacy record and one of our own are ours to replace",
          "[filament_slot_override][writer_rule]") {
    MockPrinter printer;
    printer.client.mock_db_set("lane_data", "lane1", json{{"lane", "0"}, {"material", "ABS"}});
    printer.client.mock_db_set("lane_data", "lane2",
                               json{{"lane", "1"}, {"writer", "helixscreen"}});
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    store.adopt_read(read_back(store));
    int saved = 0;
    for (int slot : {0, 1}) {
        store.save_async(slot, polymaker_pla(),
                         [&](bool success, std::string) { saved += success ? 1 : 0; });
    }
    CHECK(saved == 2);
}

TEST_CASE("a save or clear the store refuses names its slot to the owner",
          "[filament_slot_override][writer_rule]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    std::vector<int> refused;
    store.set_on_write_failed([&refused](int slot) { refused.push_back(slot); });
    // Nothing has been read yet, so no write may go out.
    store.require_read_before_write();

    bool ok = true;
    store.save_async(2, polymaker_pla(), [&](bool success, std::string) { ok = success; });
    CHECK_FALSE(ok);
    ok = true;
    store.clear_async(3, [&](bool success, std::string) { ok = success; });
    CHECK_FALSE(ok);

    // The save's own callback ran first, then the owner heard which slot it was.
    CHECK(refused == std::vector<int>{2, 3});
}

// Extras namespaces (AFC, Happy Hare)

TEST_CASE("an extras namespace stores only what firmware cannot hold",
          "[filament_slot_override][extras]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "afc", LaneKeyStyle::Lane,
                                    "helix-screen-afc-overrides");
    REQUIRE(store.holds_extras_only());
    store.save_async(0, polymaker_pla(), nullptr);
    const json stored = printer.client.mock_db_get("helix-screen-afc-overrides", "lane1");
    REQUIRE(stored.is_object());
    CHECK(stored["vendor_name"] == "Polymaker");
    CHECK(stored["name"] == "PolyTerra");
    CHECK(stored["helix_color_name"] == "Sunrise");
    CHECK(stored["helix_catalog_id"] == "polymaker-polyterra-pla");
    CHECK(stored["total_weight_g"] == 1000.0f);
    CHECK(stored["spool_id"].is_null());
    CHECK(stored["material"].is_null());
    CHECK(stored["color"].is_null());
    CHECK(stored["remaining_weight_g"].is_null());
}

TEST_CASE("an extras record's spool id, material and colour are ignored on read",
          "[filament_slot_override][extras]") {
    MockPrinter printer;
    printer.client.mock_db_set("helix-screen-hh-overrides", "lane1",
                               json{{"lane", "0"},
                                    {"spool_id", 12},
                                    {"material", "PETG"},
                                    {"color", "#00FF00"},
                                    {"vendor", "Sunlu"}});
    FilamentSlotOverrideStore store(&printer.api, "happyhare", LaneKeyStyle::Lane,
                                    "helix-screen-hh-overrides");
    const auto records = read_back(store);
    REQUIRE(records.count(0) == 1);
    const FilamentSlotOverride& r = records.at(0).record;
    CHECK(r.brand == "Sunlu");
    CHECK(r.spoolman_id == 0);
    CHECK(r.material.empty());
    CHECK_FALSE(r.color_set);
}

TEST_CASE("an extras record keeps the registry spool firmware has no field for",
          "[filament_slot_override][extras][local_spools]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "afc", LaneKeyStyle::Lane,
                                    "helix-screen-afc-overrides");
    FilamentSlotOverride o = polymaker_pla();
    helix::set_spool_link(o, helix::LinkedSpool::local(7));
    store.save_async(0, o, nullptr);
    CHECK(printer.client.mock_db_get("helix-screen-afc-overrides", "lane1")["spool"]["id"] == "7");
    CHECK(read_back(store).at(0).record.local_spool_id == 7);
}

// The persist tail

TEST_CASE("persist_staged_override saves only a slot that holds a record",
          "[filament_slot_override]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    std::mutex mutex;
    std::unordered_map<int, FilamentSlotOverride> overrides;
    overrides[1] = polymaker_pla();
    helix::ams::persist_staged_override(&store, mutex, overrides, 1, "[test]", "Override");
    CHECK_FALSE(printer.client.mock_db_get("lane_data", "lane2").is_null());
    helix::ams::persist_staged_override(&store, mutex, overrides, 0, "[test]", "Override");
    CHECK(printer.client.mock_db_get("lane_data", "lane1").is_null());
}

TEST_CASE_METHOD(HelixTestFixture, "a failed write withdraws the lane's pending edit",
                 "[filament_slot_override][lane][pending]") {
    helix::ams::reset_lane_sources();
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    const helix::ams::LaneId lane = helix::ams::lane_id_for(0, 0);
    helix::ams::Observation edit(helix::ams::ObservationSource::Pending);
    edit.material = "PETG";
    helix::ams::file_pending(lane, edit);
    REQUIRE(helix::ams::lane_sources(lane).pending.has_value());

    SECTION("a refused write") {
        printer.client.fail_next("server.database.post_item");
        helix::ams::save_override_async(&store, 0, polymaker_pla(), "[test]", "Override", lane);
        CHECK_FALSE(helix::ams::lane_sources(lane).pending.has_value());
    }
    SECTION("a refused write of the slot's staged record") {
        printer.client.fail_next("server.database.post_item");
        std::mutex mutex;
        std::unordered_map<int, FilamentSlotOverride> overrides;
        overrides[0] = polymaker_pla();
        helix::ams::persist_staged_override(&store, mutex, overrides, 0, "[test]", "Override",
                                            lane);
        CHECK_FALSE(helix::ams::lane_sources(lane).pending.has_value());
    }
    SECTION("a write that lands leaves it for the echo") {
        helix::ams::save_override_async(&store, 0, polymaker_pla(), "[test]", "Override", lane);
        CHECK(helix::ams::lane_sources(lane).pending.has_value());
    }
    helix::ams::reset_lane_sources();
}

// Mirror

TEST_CASE("FillUnsetOnly fills a blank record and leaves a set one",
          "[filament_slot_override][mirror]") {
    std::unordered_map<int, FilamentSlotOverride> overrides;
    CHECK(helix::ams::mirror_firmware_to_lane_data(nullptr, overrides, 0, 0x000000, "PLA", true,
                                                   helix::ams::MirrorPolicy::FillUnsetOnly,
                                                   "[test]"));
    CHECK(overrides[0].color_set);
    CHECK(overrides[0].color_rgb == 0x000000);
    CHECK(overrides[0].material == "PLA");
    CHECK_FALSE(helix::ams::mirror_firmware_to_lane_data(
        nullptr, overrides, 0, 0x00FF00, "PETG", true, helix::ams::MirrorPolicy::FillUnsetOnly,
        "[test]"));
    CHECK(overrides[0].material == "PLA");
}

TEST_CASE("a firmware reading of no colour never becomes a record's colour",
          "[filament_slot_override][mirror]") {
    // A cleared CFS bay reads "-1", which parses to kAmsDefaultSlotColor.
    for (const auto policy :
         {helix::ams::MirrorPolicy::FillUnsetOnly, helix::ams::MirrorPolicy::OverwriteAlways}) {
        std::unordered_map<int, FilamentSlotOverride> overrides;
        (void)helix::ams::mirror_firmware_to_lane_data(
            nullptr, overrides, 0, helix::kAmsDefaultSlotColor, "PLA", true, policy, "[test]");
        CHECK_FALSE(overrides[0].color_set);
        CHECK(overrides[0].material == "PLA");
    }
}

TEST_CASE("OverwriteAlways follows firmware, and an empty slot is no signal",
          "[filament_slot_override][mirror]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    std::unordered_map<int, FilamentSlotOverride> overrides;
    overrides[0] = polymaker_pla();
    CHECK(helix::ams::mirror_firmware_to_lane_data(&store, overrides, 0, 0x0000FF, "PETG", true,
                                                   helix::ams::MirrorPolicy::OverwriteAlways,
                                                   "[test]"));
    CHECK(overrides[0].material == "PETG");
    CHECK(printer.client.mock_db_get("lane_data", "lane1")["color"] == "#0000FF");
    // Steady state: nothing to write.
    CHECK_FALSE(helix::ams::mirror_firmware_to_lane_data(
        &store, overrides, 0, 0x0000FF, "PETG", true, helix::ams::MirrorPolicy::OverwriteAlways,
        "[test]"));
    CHECK_FALSE(helix::ams::mirror_firmware_to_lane_data(
        &store, overrides, 1, 0x0000FF, "PETG", false, helix::ams::MirrorPolicy::OverwriteAlways,
        "[test]"));
    CHECK(overrides.count(1) == 0);
}

// Temperatures and fingerprints

TEST_CASE("resolved_temps preserves explicit values, falls back to material DB",
          "[filament_slot_override]") {
    using helix::ams::FilamentSlotOverride;
    using helix::ams::resolved_temps;

    SECTION("explicit values pass through unchanged") {
        FilamentSlotOverride o;
        o.material = "PLA"; // PLA defaults differ; explicit must win
        o.bed_temp = 65;
        o.nozzle_temp = 220;
        auto r = resolved_temps(o);
        CHECK(r.bed_temp == 65);
        CHECK(r.nozzle_temp == 220);
    }

    SECTION("zero fields fall back to material DB") {
        FilamentSlotOverride o;
        o.material = "PETG"; // PETG defaults: bed 80, nozzle ~245
        auto r = resolved_temps(o);
        CHECK(r.bed_temp == 80);
        CHECK(r.nozzle_temp == 245);
    }

    SECTION("partial fields: explicit bed, fallback nozzle") {
        FilamentSlotOverride o;
        o.material = "PETG";
        o.bed_temp = 70; // explicit
        // nozzle_temp = 0 → fallback
        auto r = resolved_temps(o);
        CHECK(r.bed_temp == 70);     // user wins
        CHECK(r.nozzle_temp == 245); // material DB
    }

    SECTION("no material → no fallback, both stay 0") {
        FilamentSlotOverride o;
        // material empty
        auto r = resolved_temps(o);
        CHECK(r.bed_temp == 0);
        CHECK(r.nozzle_temp == 0);
    }

    SECTION("unknown material → no fallback, both stay 0") {
        FilamentSlotOverride o;
        o.material = "ZZZ_NOT_A_REAL_MATERIAL";
        auto r = resolved_temps(o);
        CHECK(r.bed_temp == 0);
        CHECK(r.nozzle_temp == 0);
    }

    SECTION("material change picks up new defaults — no stale carry-over") {
        // The point of resolving at emit time, not stamping the override at
        // set time: changing material from PLA → PETG must reflect PETG's
        // defaults on the next resolved_temps() call. Storing fallback values
        // on the struct would freeze PLA's 60°C with the new PETG material.
        FilamentSlotOverride o;
        o.material = "PLA";
        auto pla = resolved_temps(o);
        CHECK(pla.bed_temp == 60); // PLA default

        o.material = "PETG";
        auto petg = resolved_temps(o);
        CHECK(petg.bed_temp == 80); // PETG default — fresh, not stale PLA
    }
}

TEST_CASE("SlotFingerprintTracker seeds baselines and confirms through a sink",
          "[filament_slot_override][ams]") {
    helix::ams::SlotFingerprintTracker tracker;

    // Seeding fills only a slot with no baseline, never with an empty value.
    tracker.seed_baseline(0, "A");
    CHECK(tracker.baseline(0) == "A");
    tracker.seed_baseline(0, "B"); // a live observation outranks a stored one
    CHECK(tracker.baseline(0) == "A");
    tracker.seed_baseline(1, "");
    CHECK_FALSE(tracker.baseline(1).has_value());

    std::vector<std::pair<int, std::string>> seen;
    tracker.set_baseline_sink(
        [&seen](int slot, const std::string& fp) { seen.emplace_back(slot, fp); });

    using helix::ams::FingerprintEvent;
    CHECK(tracker.observe(1, "X") == FingerprintEvent::Baseline);
    CHECK(tracker.observe(1, "X") == FingerprintEvent::Unchanged);
    CHECK(tracker.observe(1, "Z") == FingerprintEvent::Changed);
    CHECK(tracker.baseline(1) == "Z");
    CHECK(tracker.observe(1, "") == FingerprintEvent::NoSignal);

    // Confirmations only: Baseline and Unchanged. Changed and NoSignal stay
    // silent.
    REQUIRE(seen.size() == 2);
    CHECK(seen[0] == std::make_pair(1, std::string("X")));
    CHECK(seen[1] == std::make_pair(1, std::string("X")));
}

// Callbacks outlive the store

TEST_CASE("a save or clear answered after its store is gone still reports, without the store",
          "[filament_slot_override][lifetime]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    bool fired = false;
    bool ok = false;
    int written = 0;
    int failed_slot = -1;
    const auto make_store = [&]() {
        auto store = std::make_unique<FilamentSlotOverrideStore>(&api, "tc", LaneKeyStyle::Tool);
        store->set_on_written([&written]() { ++written; });
        store->set_on_write_failed([&failed_slot](int slot) { failed_slot = slot; });
        return store;
    };
    const auto report = [&](bool success, const std::string&) {
        fired = true;
        ok = success;
    };

    SECTION("a save that lands") {
        mock_printer.client.defer_next("server.database.post_item");
        make_store()->save_async(0, polymaker_pla(), report);
        mock_printer.client.fire_deferred("server.database.post_item");
        CHECK(ok);
        CHECK(written == 1);
    }
    SECTION("a save the database refuses") {
        mock_printer.client.defer_next("server.database.post_item");
        make_store()->save_async(1, polymaker_pla(), report);
        mock_printer.client.fire_deferred_error("server.database.post_item",
                                                MoonrakerError::unknown("internal"));
        CHECK_FALSE(ok);
        CHECK(failed_slot == 1);
    }
    SECTION("a clear") {
        mock_printer.client.defer_next("server.database.delete_item");
        make_store()->clear_async(0, report);
        mock_printer.client.fire_deferred("server.database.delete_item");
        CHECK(ok);
        CHECK(written == 1);
    }
    CHECK(fired);
}

TEST_CASE("clearing a record that is not there succeeds; a missing method does not",
          "[filament_slot_override]") {
    MockPrinter mock_printer;
    FilamentSlotOverrideStore store(&mock_printer.api, "ifs");
    std::optional<bool> ok;
    const auto clear = [&]() {
        ok.reset();
        store.clear_async(3, [&](bool success, const std::string&) { ok = success; });
        REQUIRE(ok.has_value());
        return *ok;
    };

    CHECK(clear()); // nothing stored under the key

    MoonrakerError missing_key;
    missing_key.code = -32601;
    missing_key.message = "Key 'lane4' in namespace 'lane_data' not found";
    mock_printer.client.fail_next("server.database.delete_item", missing_key);
    CHECK(clear());

    MoonrakerError http_404;
    http_404.code = 404;
    http_404.message = "Key 'lane4' not found";
    mock_printer.client.fail_next("server.database.delete_item", http_404);
    CHECK(clear());

    MoonrakerError no_method;
    no_method.code = -32601;
    no_method.message = "Method not found";
    mock_printer.client.fail_next("server.database.delete_item", no_method);
    CHECK_FALSE(clear());
}

// The seated slot (AD5X boot)

TEST_CASE("the seated slot saves, loads and clears beside the lane records",
          "[filament_slot_override][seated]") {
    MockPrinter mock_printer;
    FilamentSlotOverrideStore store(&mock_printer.api, "ifs");
    CHECK_FALSE(store.load_seated_slot_blocking().has_value());

    bool ok = false;
    store.save_seated_slot_async(2, [&](bool success, std::string) { ok = success; });
    REQUIRE(ok);
    CHECK(mock_printer.client.mock_db_get("helix-screen", "ifs_seated") == 2);
    CHECK(mock_printer.client.mock_db_get("lane_data", "seated").is_null());
    store.save_async(0, polymaker_pla(), nullptr);
    CHECK(store.load_seated_slot_blocking() == 2);
    // The sibling key is not a lane.
    const auto records = read_back(store);
    CHECK(records.size() == 1);
    CHECK(records.count(0) == 1);

    ok = false;
    store.clear_seated_slot_async([&](bool success, std::string) { ok = success; });
    CHECK(ok);
    CHECK_FALSE(store.load_seated_slot_blocking().has_value());
}

TEST_CASE("the seated slot's blocking read holds out its whole timeout when no reply comes",
          "[filament_slot_override][seated]") {
    MockPrinter printer;
    printer.client.mock_db_set("helix-screen", "ifs_seated", json(2));
    constexpr std::chrono::milliseconds kTimeout(40);
    FilamentSlotOverrideStore store(&printer.api, "ifs", LaneKeyStyle::Lane,
                                    helix::ams::kLaneDataNamespace, kTimeout);
    printer.client.defer_next("server.database.get_item");

    const auto started = std::chrono::steady_clock::now();
    const std::optional<int> seated = store.load_seated_slot_blocking();
    const auto held = std::chrono::steady_clock::now() - started;

    CHECK_FALSE(seated.has_value());
    // Load can only make the read run longer, never shorter, so a read that
    // gave up before its timeout fails on any machine.
    CHECK(std::chrono::duration<double, std::milli>(held).count() >= kTimeout.count());
    // The wait also ends at that timeout: it is over long before the five
    // seconds a store built without one holds out for.
    CHECK(held < kTimeout + std::chrono::seconds(2));
}

TEST_CASE("the seated slot's blocking read waits for a reply that comes late",
          "[filament_slot_override][seated]") {
    MockPrinter printer;
    printer.client.mock_db_set("helix-screen", "ifs_seated", json(2));
    FilamentSlotOverrideStore store(&printer.api, "ifs");
    printer.client.defer_next("server.database.get_item");

    // The reply comes from another thread once the read has asked for it.
    // Nothing a test can reach says when the reader has started to wait, so
    // this case asks only that a reply delivered during the read is taken;
    // that the read waits at all is the case above, which needs no timing.
    constexpr int kRequestSpins = 10000000;
    bool answered = false;
    std::thread late([&] {
        for (int spins = 0;
             spins < kRequestSpins && printer.client.call_count("server.database.get_item") == 0;
             ++spins) {
            std::this_thread::yield();
        }
        answered = printer.client.call_count("server.database.get_item") > 0;
        if (answered) {
            printer.client.fire_deferred("server.database.get_item");
        }
    });
    const std::optional<int> seated = store.load_seated_slot_blocking();
    late.join();
    REQUIRE(answered);

    CHECK(seated == 2);
}

TEST_CASE("an older seated value moves to HelixScreen's key, and leaves only once that is saved",
          "[filament_slot_override][seated]") {
    MockPrinter mock_printer;
    mock_printer.client.mock_db_set("lane_data", "seated", json(2));
    FilamentSlotOverrideStore store(&mock_printer.api, "ifs");

    SECTION("the new key's save fails: the old value stays") {
        mock_printer.client.fail_next("server.database.post_item");
        CHECK(store.load_seated_slot_blocking() == 2);
        CHECK(mock_printer.client.mock_db_get("lane_data", "seated") == 2);
        CHECK(mock_printer.client.mock_db_get("helix-screen", "ifs_seated").is_null());
    }
    SECTION("the new key is saved: the old value goes") {
        CHECK(store.load_seated_slot_blocking() == 2);
        CHECK(mock_printer.client.mock_db_get("helix-screen", "ifs_seated") == 2);
        CHECK(mock_printer.client.mock_db_get("lane_data", "seated").is_null());
    }
}

TEST_CASE("HelixScreen's own keys live outside the lane records' namespace",
          "[filament_slot_override][seated]") {
    MockPrinter mock_printer;
    FilamentSlotOverrideStore store(&mock_printer.api, "cfs");

    bool saved = false;
    store.save_key_async("helix_flag", true, [&](bool ok, std::string) { saved = ok; });
    REQUIRE(saved);
    CHECK(mock_printer.client.mock_db_get("helix-screen", "helix_flag") == true);
    CHECK(mock_printer.client.mock_db_get("lane_data", "helix_flag").is_null());

    nlohmann::json read;
    store.load_key_async("helix_flag", [&](nlohmann::json value) { read = std::move(value); });
    CHECK(read == true);

    bool cleared = false;
    store.clear_key_async("helix_flag", [&](bool ok, std::string) { cleared = ok; });
    CHECK(cleared);
    read = "unread";
    store.load_key_async("helix_flag", [&](nlohmann::json value) { read = std::move(value); });
    CHECK(read.is_null());
}

TEST_CASE("a seated index kept among the lane records moves to HelixScreen's key",
          "[filament_slot_override][seated]") {
    MockPrinter mock_printer;
    mock_printer.client.mock_db_set("lane_data", "seated", json(3));
    FilamentSlotOverrideStore store(&mock_printer.api, "ifs");

    CHECK(store.load_seated_slot_blocking() == 3);
    CHECK(mock_printer.client.mock_db_get("helix-screen", "ifs_seated") == 3);
    CHECK(mock_printer.client.mock_db_get("lane_data", "seated").is_null());
}

TEST_CASE("a store with no API reports failure for the seated slot and never blocks",
          "[filament_slot_override][seated]") {
    FilamentSlotOverrideStore store(nullptr, "ifs");
    CHECK_FALSE(store.load_seated_slot_blocking().has_value());
    std::optional<bool> saved;
    store.save_seated_slot_async(1, [&](bool ok, std::string) { saved = ok; });
    CHECK(saved == false);
    std::optional<bool> cleared;
    store.clear_seated_slot_async([&](bool ok, std::string) { cleared = ok; });
    CHECK(cleared == false);
}

// Orca's filament_id

namespace {

/// A Spoolman spool whose filament carries @p orca_extra as its
/// orca_filament_id extra, the way Spoolman serves it.
json spool_with_orca_extra(const json& orca_extra) {
    return {{"id", 42},
            {"filament",
             {{"id", 55},
              {"material", "ABS"},
              {"vendor", {{"id", 3}, {"name", "Bambu Lab"}}},
              {"extra", {{"orca_filament_id", orca_extra}}}}}};
}

/// The record a lane linked to @p spool_json persists, with @p catalog_id as
/// the user's catalog pick.
FilamentSlotOverride linked_record(const json& spool_json, const std::string& catalog_id) {
    helix::SlotInfo slot;
    apply_spool_to_slot(slot, helix::spoolman_detail::parse_spool_info(spool_json));
    slot.catalog_id = catalog_id;
    return helix::ams::user_override_from_slot_info(slot, nullptr);
}

} // namespace

TEST_CASE("a linked spool's Orca id is the lane's filament_id and reads back",
          "[filament_slot_override][orca][spoolman]") {
    const FilamentSlotOverride ovr =
        linked_record(spool_with_orca_extra("\"OGFL99\""), "bambu-lab-bambu-abs");
    REQUIRE(ovr.spoolman_orca_filament_id == "OGFL99");
    const json wire = helix::ams::to_lane_data_record(0, ovr);
    // The spool's own id outranks the catalog product's ("OFhuaUQB").
    CHECK(wire["filament_id"] == "OGFL99");
    CHECK(wire["helix_filament_id_source"] == "spoolman");

    const auto parsed = helix::ams::from_lane_data_record(wire);
    REQUIRE(parsed.has_value());
    CHECK(parsed->second.spoolman_orca_filament_id == "OGFL99");
    CHECK(helix::ams::record_observation(parsed->second).spoolman_orca_filament_id == "OGFL99");

    SECTION("without the source marker it is another tool's id, not ours") {
        json foreign = wire;
        foreign.erase("helix_filament_id_source");
        const auto read = helix::ams::from_lane_data_record(foreign);
        REQUIRE(read.has_value());
        CHECK(read->second.spoolman_orca_filament_id.empty());
    }
}

TEST_CASE("with no live link or no usable Orca id, the catalog's filament_id stands",
          "[filament_slot_override][orca][spoolman]") {
    SECTION("an unlinked record") {
        FilamentSlotOverride ovr =
            linked_record(spool_with_orca_extra("\"OGFL99\""), "bambu-lab-bambu-abs");
        ovr.spoolman_id = 0;
        const json wire = helix::ams::to_lane_data_record(0, ovr);
        CHECK(wire["filament_id"] == "OFhuaUQB");
        CHECK_FALSE(wire.contains("helix_filament_id_source"));
    }
    SECTION("an unusable Orca id") {
        const json extra = GENERATE(json("123"), json(123), json("\"\""), json("\"GFL99\""),
                                    json("\"55\""), json("\"P bad\""), json("P123abcd"));
        const FilamentSlotOverride ovr =
            linked_record(spool_with_orca_extra(extra), "bambu-lab-bambu-abs");
        CHECK(ovr.spoolman_orca_filament_id.empty());
        CHECK(helix::ams::to_lane_data_record(0, ovr)["filament_id"] == "OFhuaUQB");
    }
}

TEST_CASE("a lane with no product id names its family's Generic preset",
          "[filament_slot_override][orca]") {
    // Orca reads filament_id and never vendor_name: a null one makes it pick
    // the first visible preset of the type, of any brand.
    const auto wire_for = [](const std::string& material, const std::string& catalog_id = {}) {
        FilamentSlotOverride ovr;
        ovr.material = material;
        ovr.brand = "Eryone";
        ovr.catalog_id = catalog_id;
        return helix::ams::to_lane_data_record(0, ovr);
    };
    SECTION("an uncatalogued spool") {
        const json wire = wire_for("ASA");
        CHECK(wire["filament_id"] == "OFLPAxz3");
        CHECK(wire.value("helix_filament_id_source", "") == "generic");
    }
    SECTION("the precise type's own Generic preset first") {
        CHECK(wire_for("PLA Silk")["filament_id"] == "OFesA6rF");
        CHECK(wire_for("PETG HF")["filament_id"] == "OF7lOgYF");
        CHECK(wire_for("PA-CF")["filament_id"] == "OFQLcbps");
    }
    SECTION("else the matchable type's") {
        CHECK(wire_for("ABS+")["filament_id"] == "OFY9muEs");
        CHECK(wire_for("ASA-GF")["filament_id"] == "OFLPAxz3");
    }
    SECTION("a catalog product with no Orca id of its own") {
        const json wire = wire_for("ASA-GF", "generic-asa-gf");
        CHECK(wire["filament_id"] == "OFLPAxz3");
        CHECK(wire.value("helix_filament_id_source", "") == "generic");
    }
    SECTION("a family with no Generic preset stays null") {
        const std::string material = GENERATE("ABS-GF", "PPS-CF", "");
        const json wire = wire_for(material);
        CHECK(wire["filament_id"].is_null());
        CHECK_FALSE(wire.contains("helix_filament_id_source"));
    }
    SECTION("the family id is recomputed on emit, never read back as the spool's") {
        const auto parsed = helix::ams::from_lane_data_record(wire_for("ASA"));
        REQUIRE(parsed.has_value());
        CHECK(parsed->second.spoolman_orca_filament_id.empty());
        CHECK(parsed->second.catalog_id.empty());
    }
}

TEST_CASE("a stored color name made of the derived vocabulary is recomputed from the hex",
          "[filament_slot_override][color]") {
    const auto read = [](const std::string& name) {
        const auto parsed = helix::ams::from_lane_data_record(
            json{{"lane", "2"}, {"color", "#1A1A1A"}, {"helix_color_name", name}});
        REQUIRE(parsed.has_value());
        return parsed->second;
    };
    SECTION("a derived name is dropped, and the next write omits it") {
        const FilamentSlotOverride o = read("Dark Gray");
        CHECK(o.color_name.empty());
        CHECK(o.color_rgb == 0x1A1A1Au);
        CHECK_FALSE(helix::ams::to_lane_data_record(2, o).contains("helix_color_name"));
    }
    SECTION("a product's color name is kept") {
        const FilamentSlotOverride o = read("Galaxy Black");
        CHECK(o.color_name == "Galaxy Black");
        CHECK(helix::ams::to_lane_data_record(2, o)["helix_color_name"] == "Galaxy Black");
    }
}

// The record a user edit builds

TEST_CASE("a user edit's record keeps a chosen colour and refuses the no-colour sentinel",
          "[filament_slot_override]") {
    helix::SlotInfo info;
    SECTION("pure black is a colour a user can choose") {
        info.color_rgb = 0x000000;
        const auto ovr = helix::ams::user_override_from_slot_info(info, nullptr);
        CHECK(ovr.color_set);
        CHECK(ovr.color_rgb == 0x000000u);
    }
    SECTION("the default-slot grey is no colour, but its name is the user's text") {
        info.color_rgb = 0x808080;
        info.color_name = "Warm Grey";
        const auto ovr = helix::ams::user_override_from_slot_info(info, nullptr);
        CHECK_FALSE(ovr.color_set);
        CHECK(ovr.color_name == "Warm Grey");
    }
}

TEST_CASE("a user edit's record carries the prior record's bookkeeping forward",
          "[filament_slot_override]") {
    helix::SlotInfo edited;
    edited.brand = "Draft";
    edited.material = "PETG";
    FilamentSlotOverride prior;
    prior.fingerprint = "PLA|Polymaker|PolyLite Orange|FF5500";
    CHECK(helix::ams::user_override_from_slot_info(edited, &prior).fingerprint ==
          prior.fingerprint);
    CHECK(helix::ams::user_override_from_slot_info(edited, nullptr).fingerprint.empty());
}

TEST_CASE("a user edit's record takes the nozzle midpoint and clears temps the slot lacks",
          "[filament_slot_override]") {
    FilamentSlotOverride o;
    helix::SlotInfo info;
    SECTION("a range gives its midpoint") {
        info.bed_temp = 60;
        info.nozzle_temp_min = 200;
        info.nozzle_temp_max = 220;
        helix::ams::populate_temps_from_slot_info(o, info);
        CHECK(o.bed_temp == 60);
        CHECK(o.nozzle_temp == 210);
    }
    SECTION("a single value, or a min alone, is that value") {
        info.nozzle_temp_min = 215;
        info.nozzle_temp_max = GENERATE(215, 0);
        helix::ams::populate_temps_from_slot_info(o, info);
        CHECK(o.nozzle_temp == 215);
    }
    SECTION("the catalog's recommendation inside the range wins over the midpoint") {
        info.nozzle_temp_min = 200;
        info.nozzle_temp_max = 240;
        info.nozzle_temp_recommended = 205;
        helix::ams::populate_temps_from_slot_info(o, info);
        CHECK(o.nozzle_temp == 205);
    }
    SECTION("a recommendation outside the range falls back to the midpoint") {
        info.nozzle_temp_min = 200;
        info.nozzle_temp_max = 220;
        info.nozzle_temp_recommended = 260;
        helix::ams::populate_temps_from_slot_info(o, info);
        CHECK(o.nozzle_temp == 210);
    }
    SECTION("no temps clear stale ones so the material table can answer") {
        o.bed_temp = 99;
        o.nozzle_temp = 99;
        helix::ams::populate_temps_from_slot_info(o, info);
        CHECK(o.bed_temp == 0);
        CHECK(o.nozzle_temp == 0);
    }
}

// Fingerprints persist through the record

TEST_CASE("fingerprint persistence seeds from records and saves a baseline into the record",
          "[filament_slot_override][fingerprint]") {
    MockPrinter mock_printer;
    auto store = std::make_unique<FilamentSlotOverrideStore>(&mock_printer.api, "ifs");
    std::unordered_map<int, FilamentSlotOverride> overrides;
    FilamentSlotOverride with_fp = polymaker_pla();
    with_fp.fingerprint = "PLA|Polymaker|PolyLite Orange|FF5500";
    overrides[0] = with_fp;
    FilamentSlotOverride without_fp;
    without_fp.brand = "Bambu";
    overrides[1] = without_fp;

    helix::ams::SlotFingerprintTracker tracker;
    helix::ams::bind_fingerprint_persistence(tracker, store, overrides);
    REQUIRE(tracker.baseline(0) == "PLA|Polymaker|PolyLite Orange|FF5500");
    CHECK_FALSE(tracker.baseline(1).has_value());

    CHECK(tracker.observe(1, "1,2,3,4") == helix::ams::FingerprintEvent::Baseline);
    CHECK(overrides[1].fingerprint == "1,2,3,4");
    const json lane2 = mock_printer.client.mock_db_get("lane_data", "lane2");
    REQUIRE(lane2.is_object());
    CHECK(lane2["helix_fingerprint"] == "1,2,3,4");
    // And it reads back onto the record.
    CHECK(read_back(*store).at(1).record.fingerprint == "1,2,3,4");

    // A change does not persist: the clear that follows it deletes the record.
    CHECK(tracker.observe(0, "PETG|Bambu|Basic Green|00FF00") ==
          helix::ams::FingerprintEvent::Changed);
    CHECK(overrides[0].fingerprint == "PLA|Polymaker|PolyLite Orange|FF5500");
    // A slot with no record saves nothing.
    CHECK(tracker.observe(2, "9,9,9,9") == helix::ams::FingerprintEvent::Baseline);
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane3").is_null());
}

// Spoolman's word on a linked spool amends the stored record

TEST_CASE("a Spoolman fetch amends the linked lane's record and keeps its colour",
          "[filament_slot_override][spoolman][1653]") {
    using helix::ams::Observation;
    using helix::ams::ObservationSource;
    using helix::ams::persist_override_external_identity;

    std::unordered_map<int, FilamentSlotOverride> overrides;
    FilamentSlotOverride linked;
    linked.spoolman_id = 42;
    linked.brand = "Polymaker";
    linked.material = "PLA";
    linked.spool_name = "PolyLite PLA";
    linked.color_rgb = 0xBCBCBC;
    linked.color_set = true;
    linked.remaining_weight_g = 730.0f;
    linked.catalog_id = "sunlu-pla-plus-2-0";
    linked.spoolman_orca_filament_id = "OGFL99";

    Observation spoolman(ObservationSource::Spoolman);
    spoolman.spoolman_id = 42;
    spoolman.spoolman_filament_id = 55;
    spoolman.brand = "Sunlu";
    spoolman.material = "PETG";
    spoolman.spool_name = "PLA Plus";
    spoolman.spoolman_vendor_id = 9;
    spoolman.color_rgb = 0xFF0000u;

    SECTION("the server's identity lands; colour, weight and the pick stand") {
        overrides[0] = linked;
        CHECK(persist_override_external_identity(nullptr, overrides, 0, spoolman, "[test]"));
        const FilamentSlotOverride& amended = overrides.at(0);
        CHECK(amended.brand == "Sunlu");
        CHECK(amended.material == "PETG");
        CHECK(amended.spool_name == "PLA Plus");
        CHECK(amended.spoolman_vendor_id == 9);
        CHECK(amended.spoolman_filament_id == 55);
        // A filament that no longer names an Orca preset takes the id away.
        CHECK(amended.spoolman_orca_filament_id.empty());
        CHECK(amended.color_rgb == 0xBCBCBCu);
        CHECK(amended.remaining_weight_g == Catch::Approx(730.0f));
        CHECK(amended.catalog_id == "sunlu-pla-plus-2-0");
        // Unchanged a second time: nothing to write.
        CHECK_FALSE(persist_override_external_identity(nullptr, overrides, 0, spoolman, "[test]"));
    }
    SECTION("a record with no colour takes the spool's") {
        linked.color_set = false;
        overrides[0] = linked;
        CHECK(persist_override_external_identity(nullptr, overrides, 0, spoolman, "[test]"));
        CHECK(overrides.at(0).color_rgb == 0xFF0000u);
    }
    SECTION("a record naming no spool takes the lane's link and its Orca id to lane_data") {
        MockPrinter mock_printer;
        FilamentSlotOverrideStore store(&mock_printer.api, "ifs");
        linked.spoolman_id = 0;
        linked.spoolman_orca_filament_id.clear();
        overrides[0] = linked;
        spoolman.spoolman_orca_filament_id = "OFHmPYRy";
        CHECK(persist_override_external_identity(&store, overrides, 0, spoolman, "[test]"));
        CHECK(overrides.at(0).spoolman_id == 42);
        const json stored = mock_printer.client.mock_db_get("lane_data", "lane1");
        CHECK(stored["spool_id"] == 42);
        CHECK(stored["filament_id"] == "OFHmPYRy");
        CHECK(stored["helix_spool_link"] == "adopted");

        // The tag reader later links the lane to another spool.
        Observation next(ObservationSource::Spoolman);
        next.spoolman_id = 43;
        next.material = "PETG";
        next.spoolman_orca_filament_id = "OGFG99";
        next.remaining_weight_g = 900.0f;
        CHECK(persist_override_external_identity(&store, overrides, 0, next, "[test]"));
        const FilamentSlotOverride& relinked = overrides.at(0);
        CHECK(relinked.spoolman_id == 43);
        CHECK(relinked.catalog_id.empty());
        CHECK(relinked.remaining_weight_g == Catch::Approx(900.0f));
        const json restored = mock_printer.client.mock_db_get("lane_data", "lane1");
        CHECK(restored["spool_id"] == 43);
        CHECK(restored["filament_id"] == "OGFG99");
    }
    SECTION("a user edit keeps an adopted spool adopted, and picking a spool makes it the user's") {
        linked.spool_link_adopted = true;
        helix::SlotInfo same;
        same.spoolman_id = 42;
        same.material = "PLA";
        CHECK(helix::ams::user_override_from_slot_info(same, &linked).spool_link_adopted);
        helix::SlotInfo picked = same;
        picked.spoolman_id = 43;
        CHECK_FALSE(helix::ams::user_override_from_slot_info(picked, &linked).spool_link_adopted);
    }
    SECTION("a record naming no spool takes the registry link the lane reports") {
        linked.spoolman_id = 0;
        overrides[0] = linked;
        Observation registry(ObservationSource::Spoolman);
        registry.local_spool_id = 7;
        registry.material = "PLA";
        CHECK(persist_override_external_identity(nullptr, overrides, 0, registry, "[test]"));
        CHECK(overrides.at(0).local_spool_id == 7);
        CHECK(overrides.at(0).spoolman_id == 0);
        CHECK(overrides.at(0).spool_link_adopted);
        // Said again, it has nothing new.
        CHECK_FALSE(persist_override_external_identity(nullptr, overrides, 0, registry, "[test]"));
    }
    SECTION("a registry spool the user picked is not replaced by another the lane reports") {
        helix::set_spool_link(linked, helix::LinkedSpool::local(7));
        overrides[0] = linked;
        Observation other(ObservationSource::Spoolman);
        other.local_spool_id = 8;
        other.material = "PETG";
        CHECK_FALSE(persist_override_external_identity(nullptr, overrides, 0, other, "[test]"));
        CHECK(overrides.at(0).local_spool_id == 7);
        CHECK(overrides.at(0).material == "PLA");
    }
    SECTION("a user edit keeps an adopted registry spool adopted, and picking another does not") {
        helix::set_spool_link(linked, helix::LinkedSpool::local(7));
        linked.spool_link_adopted = true;
        helix::SlotInfo same;
        helix::set_spool_link(same, helix::LinkedSpool::local(7));
        same.material = "PLA";
        CHECK(helix::ams::user_override_from_slot_info(same, &linked).spool_link_adopted);
        helix::SlotInfo picked = same;
        helix::set_spool_link(picked, helix::LinkedSpool::local(8));
        CHECK_FALSE(helix::ams::user_override_from_slot_info(picked, &linked).spool_link_adopted);
    }
    SECTION("a record naming another spool, or no record, is left alone") {
        linked.spoolman_id = 7;
        overrides[0] = linked;
        CHECK_FALSE(persist_override_external_identity(nullptr, overrides, 0, spoolman, "[test]"));
        CHECK(overrides.at(0).material == "PLA");
        CHECK_FALSE(persist_override_external_identity(nullptr, overrides, 1, spoolman, "[test]"));
        CHECK(overrides.count(1) == 0);
    }
    SECTION("with a store, the amended record is written") {
        MockPrinter mock_printer;
        FilamentSlotOverrideStore store(&mock_printer.api, "ifs");
        overrides[0] = linked;
        CHECK(persist_override_external_identity(&store, overrides, 0, spoolman, "[test]"));
        CHECK(mock_printer.client.mock_db_get("lane_data", "lane1")["vendor_name"] == "Sunlu");
    }
}

TEST_CASE("a bypass spool of the registry keeps its link through its lane record and back",
          "[filament_slot_override][bypass][local_spools]") {
    helix::SlotInfo spool;
    spool.material = "PLA";
    spool.brand = "Polymaker";
    helix::set_spool_link(spool, helix::LinkedSpool::local(7));
    spool.spoolman_orca_filament_id = "OGFL99";

    const FilamentSlotOverride record = helix::ams::external_lane_record(spool);
    CHECK(record.local_spool_id == 7);
    CHECK(record.spoolman_id == 0);

    const helix::SlotInfo back = helix::ams::external_spool_from_record(record);
    CHECK(back.local_spool_id == 7);
    CHECK(back.spoolman_id == 0);

    // Two bypass spools that differ only in the registry spool are two spools.
    FilamentSlotOverride other = record;
    helix::set_spool_link(other, helix::LinkedSpool::local(8));
    CHECK_FALSE(helix::ams::same_bypass_spool(record, other));
    CHECK(helix::ams::same_bypass_spool(record, record));
}

TEST_CASE("a registry spool's Orca preset id is marked as the registry's own",
          "[filament_slot_override][orca_id][local_spools]") {
    FilamentSlotOverride o = polymaker_pla();
    o.spoolman_orca_filament_id = "OGFL99";

    helix::set_spool_link(o, helix::LinkedSpool::local(7));
    const auto local = helix::ams::orca_filament_id_for(o);
    CHECK(local.id == "OGFL99");
    REQUIRE(local.source != nullptr);
    CHECK(std::string(local.source) == "local");

    helix::set_spool_link(o, helix::LinkedSpool::spoolman(42));
    const auto spoolman = helix::ams::orca_filament_id_for(o);
    CHECK(spoolman.id == "OGFL99");
    REQUIRE(spoolman.source != nullptr);
    CHECK(std::string(spoolman.source) == "spoolman");
}

TEST_CASE("an Orca filament id is usable only as one token naming a preset",
          "[spoolman][orca_id]") {
    for (const char* id : {"OFDSrzZ8", "P123abcd", "my_id-2", "a", "gf1"}) {
        CAPTURE(id);
        CHECK(helix::is_usable_orca_filament_id(id));
    }
    // empty and all digits are no preset; a dot, space or line break marks a display
    // name; GF is a Bambu catalog code Orca's Bambu agent alone translates
    for (const char* id : {"", "55", "1.5", "P bad", "P\n123", "GFA00", "GF", "\xC3\xA9"}) {
        CAPTURE(id);
        CHECK_FALSE(helix::is_usable_orca_filament_id(id));
    }
}

// Lane pressure advance

TEST_CASE("a lane's pressure advance round-trips through its record",
          "[filament_slot_override][lane_pa]") {
    FilamentSlotOverride o = polymaker_pla();
    o.pressure_advance = 0.032f;
    o.pressure_advance_nozzle_mm = 0.4;
    o.pressure_advance_source = "calibration";
    const json wire = helix::ams::to_lane_data_record(0, o);
    CHECK(wire["pressure_advance"] == 0.032);
    CHECK(wire["pressure_advance_nozzle_mm"] == 0.4);
    CHECK(wire["pressure_advance_source"] == "calibration");

    const auto parsed = helix::ams::from_lane_data_record(wire);
    REQUIRE(parsed.has_value());
    CHECK(parsed->second.pressure_advance == std::optional<float>(0.032f));
    CHECK(parsed->second.pressure_advance_nozzle_mm == std::optional<double>(0.4));
    CHECK(parsed->second.pressure_advance_source == "calibration");
}

TEST_CASE("an unset pressure advance is null on the wire and unset on read",
          "[filament_slot_override][lane_pa]") {
    const json wire = helix::ams::to_lane_data_record(0, polymaker_pla());
    for (const char* key :
         {"pressure_advance", "pressure_advance_source", "pressure_advance_nozzle_mm"}) {
        INFO(key);
        REQUIRE(wire.contains(key));
        CHECK(wire[key].is_null());
    }
    const auto parsed = helix::ams::from_lane_data_record(wire);
    REQUIRE(parsed.has_value());
    CHECK_FALSE(parsed->second.pressure_advance.has_value());
}

TEST_CASE("a pressure advance outside 0 to 2 reads as unset, with its nozzle and source",
          "[filament_slot_override][lane_pa]") {
    for (const double bad : {-0.01, 2.5, 50.0}) {
        INFO(bad);
        const auto parsed =
            helix::ams::from_lane_data_record(json{{"lane", "0"},
                                                   {"pressure_advance", bad},
                                                   {"pressure_advance_source", "user"},
                                                   {"pressure_advance_nozzle_mm", 0.4}});
        REQUIRE(parsed.has_value());
        CHECK_FALSE(parsed->second.pressure_advance.has_value());
        CHECK_FALSE(parsed->second.pressure_advance_nozzle_mm.has_value());
        CHECK(parsed->second.pressure_advance_source.empty());
    }
    const auto zero =
        helix::ams::from_lane_data_record(json{{"lane", "0"}, {"pressure_advance", 0.0}});
    REQUIRE(zero.has_value());
    CHECK(zero->second.pressure_advance == std::optional<float>(0.0f));
}

TEST_CASE("an extras namespace keeps a lane's pressure advance",
          "[filament_slot_override][extras][lane_pa]") {
    MockPrinter printer;
    FilamentSlotOverrideStore store(&printer.api, "afc", LaneKeyStyle::Lane,
                                    "helix-screen-afc-overrides");
    REQUIRE(store.holds_extras_only());
    FilamentSlotOverride o = polymaker_pla();
    o.pressure_advance = 0.045f;
    o.pressure_advance_nozzle_mm = 0.6;
    o.pressure_advance_source = "user";
    store.save_async(0, o, nullptr);
    const json stored = printer.client.mock_db_get("helix-screen-afc-overrides", "lane1");
    REQUIRE(stored.is_object());
    CHECK(stored["pressure_advance"] == 0.045);
    CHECK(stored["pressure_advance_nozzle_mm"] == 0.6);
    CHECK(stored["pressure_advance_source"] == "user");
}
