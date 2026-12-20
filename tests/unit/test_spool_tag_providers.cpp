// SPDX-License-Identifier: GPL-3.0-or-later
//
// The spool tag capability module against lanetag-klipper's contract vectors
// (tests/fixtures/lanetag/1.x, copied from lane-status-spec) and the cases the
// vectors leave out: partial frames, version gating and untrusted tag text.

#include "../test_helpers/golden_json.h"
#include "../test_helpers/sample_checks.h"
#include "mock/lanetag_mock_producer.h"
#include "printer_discovery.h"
#include "spool_tag_providers.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;
namespace st = helix::spool_tags;

namespace {

constexpr const char* kObject = "lanetag_klipper";

struct Vector {
    std::string name;
    json body;
};

std::vector<Vector> contract_vectors() {
    const std::filesystem::path dir =
        std::filesystem::path(helix::test::golden_path("lanetag/1.x", "x")).parent_path();
    std::vector<Vector> out;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() != ".json") {
            continue;
        }
        std::ifstream in(entry.path());
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        out.push_back({entry.path().stem().string(), json::parse(text, nullptr, false)});
    }
    return out;
}

/// 0xRRGGBB of a six-digit hex string, read independently of the module.
uint32_t rgb(const std::string& hex) {
    return static_cast<uint32_t>(std::strtoul(hex.c_str(), nullptr, 16));
}

/// Whether every key of @p frame's lanetag_klipper object that the state models reads in
/// @p s as the frame states it.
bool state_matches(const st::ScanState& s, const json& frame, std::string& why) {
    const auto it = frame.find(kObject);
    if (it == frame.end()) {
        return true;
    }
    const json& d = *it;
    if (d.contains("contract") && s.contract != d["contract"].get<std::string>()) {
        why = "contract";
        return false;
    }
    if (d.contains("pending") && s.pending != d["pending"].get<bool>()) {
        why = "pending";
        return false;
    }
    if (d.contains("screen") && s.screen != d["screen"].get<std::string>()) {
        why = "screen";
        return false;
    }
    if (d.contains("pa_override") && s.pa_override != d["pa_override"].get<bool>()) {
        why = "pa_override";
        return false;
    }
    if (d.contains("choices")) {
        const json& c = d["choices"];
        if (c.is_null() != !s.choices.has_value()) {
            why = "choices presence";
            return false;
        }
        if (!c.is_null()) {
            if (s.choices->create_spool != c["create_spool"].get<bool>() ||
                s.choices->slots.size() != c["slots"].size()) {
                why = "choices";
                return false;
            }
            for (std::size_t i = 0; i < c["slots"].size(); ++i) {
                const json& want = c["slots"][i];
                const st::Choice& got = s.choices->slots[i];
                if (got.slot != want["slot"].get<int>() ||
                    got.lane != want["lane"].get<std::string>() ||
                    got.label != want["label"].get<std::string>() ||
                    got.material != want["material"].get<std::string>() ||
                    got.color_rgb != rgb(want["color"].get<std::string>()) ||
                    got.loaded != want["loaded"].get<bool>()) {
                    why = "choice " + std::to_string(i);
                    return false;
                }
            }
        }
    }
    return true;
}

PrinterDiscovery discovery_with(std::vector<std::string> objects) {
    PrinterDiscovery hw;
    hw.set_printer_objects(std::move(objects));
    return hw;
}

/// Whether @p have holds everything @p want states: an object recursively by key (a key
/// that wants null may be absent), anything else equal.
bool partial_match(const json& have, const json& want) {
    if (!want.is_object() || !have.is_object()) {
        return have == want;
    }
    for (auto kv = want.begin(); kv != want.end(); ++kv) {
        const auto it = have.find(kv.key());
        if (it == have.end()) {
            if (!kv.value().is_null()) {
                return false;
            }
            continue;
        }
        if (!partial_match(*it, kv.value())) {
            return false;
        }
    }
    return true;
}

/// Whether the producer's status holds every key of @p want's lanetag_klipper object.
bool holds(const json& have, const json& want) {
    const auto it = want.find(kObject);
    return it == want.end() || partial_match(have, *it);
}

/// Whether the registry keys a vector's `registry_after` lists hold: a record by the fields
/// it names, and a top-level key or a `lanes` entry that wants null is gone.
bool registry_holds(const json& have, const json& want) {
    for (auto kv = want.begin(); kv != want.end(); ++kv) {
        const auto it = have.find(kv.key());
        if (kv.value().is_null()) {
            if (it != have.end()) {
                return false;
            }
        } else if (it == have.end()) {
            return false;
        } else if (kv.key() == "lanes") {
            for (auto lane = kv.value().begin(); lane != kv.value().end(); ++lane) {
                const auto held = it->find(lane.key());
                const bool want_gone = lane.value().is_null();
                if (want_gone ? held != it->end() : (held == it->end() || *held != lane.value())) {
                    return false;
                }
            }
        } else if (!partial_match(*it, kv.value())) {
            return false;
        }
    }
    return true;
}

/// A source state after one frame of @p fields.
st::ScanState state_of(json fields) {
    st::ScanState s;
    st::apply(s, json{{kObject, std::move(fields)}});
    return s;
}

/// The scan a frame whose `last` is @p last reads as.
st::Scan scan_of(json last) {
    return state_of({{"contract", "1.0"}, {"last", std::move(last)}}).last.value_or(st::Scan{});
}

} // namespace

TEST_CASE("Spool tags: every contract vector's status frames read as the vector states them",
          "[spool_tags]") {
    const auto vectors = contract_vectors();
    REQUIRE(vectors.size() >= 29);
    helix::test::SampleChecks samples;
    std::size_t checks = 0;
    for (const auto& v : vectors) {
        REQUIRE_FALSE(v.body.is_discarded());
        st::ScanState s;
        std::string why;
        SAMPLE_CHECK(samples, st::apply(s, v.body["status"]), v.name);
        SAMPLE_CHECK(samples, st::active(s), v.name);
        SAMPLE_CHECK(samples, state_matches(s, v.body["status"], why), v.name + " status " + why);
        checks += 3;
        for (const auto& call : v.body["calls"]) {
            if (call.contains("advance") && call.contains("status")) {
                st::apply(s, call["status"]);
                SAMPLE_CHECK(samples, state_matches(s, call["status"], why),
                             v.name + " advance " + why);
                ++checks;
            }
        }
        st::apply(s, v.body["after"]);
        SAMPLE_CHECK(samples, state_matches(s, v.body["after"], why), v.name + " after " + why);
        ++checks;
    }
    samples.done(checks);
}

TEST_CASE("Spool tags: every call a contract vector makes for this screen is the call it builds",
          "[spool_tags]") {
    const st::ScanState s = state_of({{"contract", "1.0"}});
    REQUIRE(st::lease_client(s) == "helixscreen-native");
    helix::test::SampleChecks samples;
    std::size_t leases = 0;
    std::size_t consumed = 0;
    std::size_t assigns = 0;
    for (const auto& v : contract_vectors()) {
        for (const auto& call : v.body["calls"]) {
            // A call the producer refuses ("error": true) is one this build never sends.
            if (!call.contains("method") || call.contains("error")) {
                continue;
            }
            const std::string m = call["method"].get<std::string>();
            const json& p = call["params"];
            if (m == st::method(s, st::Call::Lease) &&
                p["client"].get<std::string>() == st::lease_client(s)) {
                SAMPLE_CHECK(samples, st::lease_params(s, p["lease"].get<int>()) == p, v.name);
                ++leases;
            } else if (m == st::method(s, st::Call::Consumed)) {
                const json& spool = p["spool"];
                const std::optional<helix::lane_tags::SpoolRef> ref =
                    spool.is_null() ? std::nullopt
                                    : std::optional<helix::lane_tags::SpoolRef>(
                                          {spool["tracker"].get<std::string>(),
                                           spool["id"].get<std::string>()});
                SAMPLE_CHECK(samples,
                             st::consumed_params(p["lane"].get<std::string>(),
                                                 p.contains("uid") ? p["uid"].get<std::string>()
                                                                   : std::string(),
                                                 ref) == p,
                             v.name);
                ++consumed;
            } else if (m == st::method(s, st::Call::Assign)) {
                SAMPLE_CHECK(samples, st::assign_params(p["slot"].get<int>()) == p, v.name);
                ++assigns;
            }
        }
    }
    CHECK(leases >= 3);
    CHECK(consumed >= 1);
    samples.done(leases + consumed + assigns);
}

TEST_CASE("Spool tags: a source speaks to this build only at contract major 1", "[spool_tags]") {
    CHECK(st::contract_supported("1.0"));
    CHECK(st::contract_supported("1.12"));
    CHECK_FALSE(st::contract_supported("2.0"));
    CHECK_FALSE(st::contract_supported("1"));
    CHECK_FALSE(st::contract_supported("1."));
    CHECK_FALSE(st::contract_supported("11.0"));
    CHECK_FALSE(st::contract_supported(""));

    CHECK(st::active(state_of({{"contract", "1.0"}, {"pending", false}})));
    // lanetag-klipper 0.13 publishes no contract: its own plugin keeps the screen.
    CHECK_FALSE(st::active(state_of({{"pending", false}, {"screen", ""}})));
    CHECK_FALSE(st::active(state_of({{"contract", "2.0"}})));
    CHECK_FALSE(st::active(state_of({{"contract", 1}})));
    CHECK_FALSE(st::active(st::ScanState{}));
}

TEST_CASE("Spool tags: this screen serves the source's object only once its contract reads",
          "[spool_tags]") {
    const auto live = state_of({{"contract", "1.0"}});
    CHECK(st::handles_object(live, kObject));
    CHECK_FALSE(st::handles_object(live, "ff_vds"));
    // Present but not speaking a contract this build reads: the source's plugin keeps it.
    CHECK_FALSE(st::handles_object(state_of({{"contract", "2.0"}}), kObject));
    CHECK_FALSE(st::handles_object(st::ScanState{}, kObject));
}

TEST_CASE("Spool tags: a printer subscribes the source's object only when it has one",
          "[spool_tags]") {
    const auto hw = discovery_with({"toolhead", "lanetag_klipper", "lane_tags lanetag_klipper"});
    CHECK(st::present(hw));
    CHECK(st::required_status_objects(hw) == json{{"lanetag_klipper", nullptr}});

    // The names lanetag-klipper used before 0.13 are other contracts.
    const auto old = discovery_with({"toolhead", "ff_nfc", "zmod_nfc"});
    CHECK_FALSE(st::present(old));
    CHECK(st::required_status_objects(old).empty());
}

TEST_CASE("Spool tags: a partial frame changes only the fields it carries", "[spool_tags]") {
    st::ScanState s =
        state_of({{"contract", "1.0"},
                  {"reader", "pn532"},
                  {"state", "connected"},
                  {"pending", true},
                  {"screen", "helixscreen-native"},
                  {"last", {{"uid", "04A1B2C3"}, {"title", "PLA Red"}}},
                  {"choices", {{"hint", ""}, {"create_spool", true}, {"slots", json::array()}}}});
    REQUIRE(s.last.has_value());
    REQUIRE(s.choices.has_value());

    st::apply(s, json{{kObject, {{"pending", false}, {"choices", nullptr}}}});
    CHECK_FALSE(s.pending);
    CHECK_FALSE(s.choices.has_value());
    CHECK(s.last->title == "PLA Red");
    CHECK(s.screen == "helixscreen-native");
    CHECK(s.reader_state == "connected");
    CHECK(st::active(s));

    st::apply(s, json{{kObject, {{"last", nullptr}}}});
    CHECK_FALSE(s.last.has_value());
    // A frame for other objects leaves the state alone.
    CHECK_FALSE(st::apply(s, json{{"toolhead", {{"position", json::array()}}}}));
    CHECK(s.screen == "helixscreen-native");
}

TEST_CASE("Spool tags: a write job reads in each of its states", "[spool_tags]") {
    const auto write_of = [](const char* state) {
        return state_of(
                   {{"contract", "1.0"},
                    {"write", {{"state", state}, {"title", "PETG Blue"}, {"message", "Hold"}}}})
            .write;
    };
    REQUIRE(write_of("waiting"));
    CHECK(write_of("waiting")->state == st::WriteState::Waiting);
    CHECK(write_of("done")->state == st::WriteState::Done);
    CHECK(write_of("failed")->state == st::WriteState::Failed);
    CHECK(write_of("waiting")->title == "PETG Blue");
    CHECK_FALSE(write_of("writing").has_value());
}

TEST_CASE("Spool tags: tag text is cut, cleaned and range-checked before anything keeps it",
          "[spool_tags]") {
    SECTION("text") {
        CHECK(st::clean_text(std::string(200, 'A')) == std::string(64, 'A'));
        // Two-byte characters: 32 fit, and the cut never splits one.
        std::string accents;
        for (int i = 0; i < 40; ++i) {
            accents += "\xC3\xA9";
        }
        CHECK(st::clean_text(accents).size() == 64);
        CHECK(st::clean_text("PLA\xFF") == "");
        CHECK(st::clean_text("PLA\nRed\x1B[2J") == "PLARed[2J");
    }
    SECTION("colors") {
        CHECK(st::parse_rgb("ff8000") == 0xFF8000u);
        CHECK_FALSE(st::parse_rgb("#FF8000"));
        CHECK_FALSE(st::parse_rgb("F80"));
        CHECK_FALSE(st::parse_rgb("GG0000"));
    }
    SECTION("a scan") {
        const st::Scan s = scan_of({{"uid", "04a1b2c3"},
                                    {"color", "red"},
                                    {"spool_id", -3},
                                    {"filament",
                                     {{"nozzle_min", 190},
                                      {"nozzle_max", 9999},
                                      {"bed_temp", -5},
                                      {"weight", 1000},
                                      {"extra_colors", {"00FF00", "nope"}}}}});
        CHECK(s.uid == "04A1B2C3");
        CHECK_FALSE(s.color_rgb);
        CHECK_FALSE(s.spoolman_id);
        REQUIRE(s.filament);
        CHECK(s.filament->nozzle_min_c == 190);
        CHECK_FALSE(s.filament->nozzle_max_c);
        CHECK_FALSE(s.filament->bed_c);
        CHECK(s.filament->weight_g == 1000.0f);
        CHECK(s.filament->extra_colors == std::vector<uint32_t>{0x00FF00});
        CHECK(scan_of({{"uid", "04:A1:B2"}}).uid.empty());
        // Integers past an int read as unstated, never wrapped to a small value.
        const st::Scan huge = scan_of({{"spool_id", json::parse("4294967297")},
                                       {"filament", {{"nozzle_min", json::parse("4294967496")}}}});
        CHECK_FALSE(huge.spoolman_id);
        REQUIRE(huge.filament);
        CHECK_FALSE(huge.filament->nozzle_min_c);
    }
    SECTION("an offered slot") {
        const auto c = state_of({{"contract", "1.0"},
                                 {"choices",
                                  {{"slots",
                                    {{{"slot", 1}, {"lane", "lane 1"}, {"color", "FF0000"}},
                                     {{"slot", -1}, {"lane", "lane2"}},
                                     {{"slot", json::parse("4294967299")}, {"lane", "lane4"}},
                                     {{"lane", "lane3"}}}}}}})
                           .choices;
        REQUIRE(c);
        // A lane name the spec does not allow never matches; a slot no call could name
        // is dropped.
        REQUIRE(c->slots.size() == 1);
        CHECK(c->slots[0].lane.empty());
        CHECK(c->slots[0].color_rgb == 0xFF0000u);
    }
}

TEST_CASE("Spool tags: every registry call a contract vector makes is the call it builds",
          "[spool_tags]") {
    const st::ScanState s = state_of({{"contract", "1.1"}});
    helix::test::SampleChecks samples;
    std::map<std::string, std::size_t> seen;
    const auto id_of = [](const json& p) { return p["id"].get<std::string>(); };
    for (const auto& v : contract_vectors()) {
        for (const auto& call : v.body["calls"]) {
            if (!call.contains("method")) {
                continue;
            }
            const std::string m = call["method"].get<std::string>();
            const json& p = call["params"];
            json built;
            if (m == st::method(s, st::Call::Spools)) {
                built = st::spools_params(
                    p.contains("since") ? std::optional<int>(p["since"].get<int>()) : std::nullopt,
                    p.value("archived", false));
            } else if (m == st::method(s, st::Call::Spool)) {
                built = st::spool_params(id_of(p));
            } else if (m == st::method(s, st::Call::SpoolSet)) {
                built = st::spool_set_params(
                    p.contains("id") ? std::optional(id_of(p)) : std::nullopt, p["set"]);
            } else if (m == st::method(s, st::Call::SpoolLane)) {
                built = st::spool_lane_params(p["lane"].get<std::string>(),
                                              p["id"].is_null() ? std::nullopt
                                                                : std::optional(id_of(p)));
            } else if (m == st::method(s, st::Call::SpoolArchive)) {
                built = st::spool_archive_params(id_of(p), p["archived"].get<bool>());
            } else if (m == st::method(s, st::Call::SpoolDelete)) {
                built = st::spool_params(id_of(p));
            } else if (m == st::method(s, st::Call::CreateSpool)) {
                built = st::create_spool_params(p.value("uid", ""));
            } else {
                continue;
            }
            // A set a vector sends with `used_weight` is a case this build never builds.
            if (call.contains("error") && p.contains("set") && p["set"].contains("used_weight")) {
                continue;
            }
            SAMPLE_CHECK(samples, built == p, v.name + " " + m);
            ++seen[m];
        }
    }
    for (const auto* name : {"spools", "spool", "spool_set", "spool_lane", "spool_archive",
                             "spool_delete", "create_spool"}) {
        CHECK(seen["printer.lanetag_klipper." + std::string(name)] >= 1);
    }
    std::size_t built = 0;
    for (const auto& entry : seen) {
        built += entry.second;
    }
    samples.done(built);

    CHECK(st::method(s, st::Call::ExportSpoolman) == "printer.lanetag_klipper.export_spoolman");
    CHECK(st::export_params({}) == json::object());
    CHECK(st::export_params({"3", "5"}) == json{{"ids", {"3", "5"}}});
    CHECK(st::spools_params(std::nullopt, false) == json::object());
    CHECK(st::spools_params(0, true) == json{{"since", 0}, {"archived", true}});
    SECTION("a weight edit never carries used_weight") {
        const json set = {{"remaining_weight", 640}, {"used_weight", 3}, {"comment", "x"}};
        CHECK(st::spool_set_params("3", set) ==
              json{{"id", "3"}, {"set", {{"remaining_weight", 640}, {"comment", "x"}}}});
        CHECK(st::spool_set_params(std::nullopt, json{{"comment", "x"}}) ==
              json{{"set", {{"comment", "x"}}}});
    }
}

TEST_CASE("Spool tags: the registry state, its revision and a tag's spool ref read as stated",
          "[spool_tags]") {
    const auto registry_of = [](json fields) { return state_of(std::move(fields)).registry; };
    CHECK(registry_of({{"contract", "1.1"}}) == st::RegistryState::Off);
    CHECK(registry_of({{"registry", "off"}}) == st::RegistryState::Off);
    CHECK(registry_of({{"registry", "active"}}) == st::RegistryState::Active);
    CHECK(registry_of({{"registry", "spoolman"}}) == st::RegistryState::Spoolman);
    CHECK(registry_of({{"registry", "other_owner"}}) == st::RegistryState::OtherOwner);
    CHECK(registry_of({{"registry", "unavailable"}}) == st::RegistryState::Unavailable);
    // A state a later contract adds, or a value of the wrong type, never reads as active.
    CHECK(registry_of({{"registry", "shared"}}) == st::RegistryState::Unavailable);
    CHECK(registry_of({{"registry", true}}) == st::RegistryState::Unavailable);

    st::ScanState s = state_of({{"registry", "active"}, {"registry_revision", 7}});
    CHECK(s.registry_revision == 7);
    st::apply(s, json{{kObject, {{"registry_revision", nullptr}}}});
    CHECK_FALSE(s.registry_revision);
    CHECK(s.registry == st::RegistryState::Active);
    const st::ScanState negative = state_of({{"registry_revision", -1}});
    CHECK_FALSE(negative.registry_revision);

    SECTION("the spool a tag is linked to") {
        CHECK(scan_of({{"spool_ref", {{"tracker", "local"}, {"id", "4"}}}}).spool_ref ==
              helix::lane_tags::SpoolRef{"local", "4"});
        CHECK_FALSE(scan_of({{"spool_ref", nullptr}}).spool_ref);
        CHECK_FALSE(scan_of({{"uid", "04A1"}}).spool_ref);
        CHECK_FALSE(scan_of({{"spool_ref", {{"tracker", "local"}, {"id", ""}}}}).spool_ref);
        CHECK_FALSE(scan_of({{"spool_ref", {{"tracker", "Loc al"}, {"id", "4"}}}}).spool_ref);
        CHECK_FALSE(scan_of({{"spool_ref", {{"tracker", "local"}, {"id", 4}}}}).spool_ref);
        CHECK_FALSE(scan_of({{"spool_ref", {{"tracker", "local"}, {"id", "4\n"}}}}).spool_ref);
    }
}

TEST_CASE("Spool tags: the mock producer answers every contract vector as lanetag-klipper does",
          "[spool_tags]") {
    helix::test::SampleChecks samples;
    std::size_t checks = 0;
    std::size_t registry_cases = 0;
    for (const auto& v : contract_vectors()) {
        helix::mock::LanetagMockProducer producer;
        producer.seed(v.body["status"][kObject]);
        const bool registry_case = v.body.contains("registry_before");
        if (registry_case) {
            producer.seed_registry(v.body["registry_before"]);
            ++registry_cases;
        }
        if (v.body.contains("scan") && !v.body["scan"].is_null()) {
            producer.scan(v.body["scan"]);
        }
        for (const auto& call : v.body["calls"]) {
            if (call.contains("advance")) {
                producer.advance(call["advance"].get<double>());
                if (call.contains("status")) {
                    SAMPLE_CHECK(samples, holds(producer.status(), call["status"]),
                                 v.name + " after advance");
                    ++checks;
                }
                continue;
            }
            const std::string method = call["method"].get<std::string>();
            const json before = producer.registry();
            const auto reply = producer.call(method.substr(method.rfind('.') + 1), call["params"]);
            if (call.contains("error")) {
                SAMPLE_CHECK(samples, !reply.ok, v.name + " refuses " + call["params"].dump());
                SAMPLE_CHECK(samples, producer.registry() == before,
                             v.name + " leaves the registry alone for " + call["params"].dump());
                ++checks;
            } else {
                SAMPLE_CHECK(samples, (reply.ok && partial_match(reply.result, call["result"])),
                             v.name + " " + call["params"].dump() + " -> " + reply.result.dump());
            }
            ++checks;
        }
        SAMPLE_CHECK(samples, holds(producer.status(), v.body["after"]), v.name + " after");
        SAMPLE_CHECK(samples,
                     producer.lane_data_written() == v.body["lane_data_written"].get<bool>(),
                     v.name + " lane_data");
        checks += 2;
        if (registry_case) {
            SAMPLE_CHECK(samples, registry_holds(producer.registry(), v.body["registry_after"]),
                         v.name + " registry after: " + producer.registry().dump());
            ++checks;
        }
    }
    CHECK(registry_cases >= 12);
    samples.done(checks);
}

TEST_CASE("Spool tags: the registry's copy to Spoolman reads as stated, its text cleaned",
          "[spool_tags]") {
    using Phase = st::RegistryExport::Phase;
    const auto export_of = [](json v) {
        return state_of({{"contract", "1.1"}, {"registry_export", std::move(v)}}).registry_export;
    };
    CHECK_FALSE(export_of(nullptr));

    const auto running = export_of({{"state", "running"}, {"done", 2}, {"total", 5}});
    REQUIRE(running);
    CHECK(running->phase == Phase::Running);
    CHECK(running->done == 2);
    CHECK(running->total == 5);

    // Done never counts past the total, and a count that is no number reads as 0.
    const auto skewed = export_of({{"state", "running"}, {"done", 9}, {"total", 5}});
    CHECK(skewed->done == 5);
    const auto strange = export_of({{"state", "done"}, {"done", "many"}, {"total", -3}});
    CHECK(strange->done == 0);
    CHECK(strange->total == 0);

    const auto failed = export_of(
        {{"state", "failed"}, {"done", 1}, {"total", 3}, {"message", "Spoolman said\nno"}});
    REQUIRE(failed);
    CHECK(failed->phase == Phase::Failed);
    CHECK(failed->message == "Spoolman saidno");

    // A state this build does not know is no export at all.
    CHECK_FALSE(export_of({{"state", "paused"}}));
    CHECK_FALSE(export_of({{"done", 1}}));
    CHECK_FALSE(export_of("running"));
}
