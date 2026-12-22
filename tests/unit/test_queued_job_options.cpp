// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_queued_job_options.cpp
 * @brief Pure encode/decode/prune rules for the per-job queue option store,
 * plus the automatic_transition parse off Moonraker's server.config.
 *
 * Run with: ./build/bin/helix-tests "[job_queue][options]"
 *
 * No fixture: everything here is a free function over json. The wiring that
 * pushes these values through the Moonraker database and the queue refresh
 * is covered separately in test_queued_job_options_store.cpp.
 */

#include "job_queue_state.h"
#include "json_fwd.h"
#include "queued_job_options.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::queue::QueuedJobOptions;
using helix::queue::QueuedJobOptionsMap;

namespace {

QueuedJobOptions sample_entry() {
    return QueuedJobOptions{"benchy_v2.gcode", {{"skip_beam", true}, {"soak", false}}};
}

QueuedJobOptionsMap sample_map() {
    QueuedJobOptionsMap m;
    m["0001"] = sample_entry();
    m["0002"] = QueuedJobOptions{"cube.gcode", {{"skip_beam", false}}};
    return m;
}

} // namespace

TEST_CASE("queued job entry decode treats malformed shapes as defaults", "[job_queue][options]") {
    struct Row {
        json in;
        std::string filename; ///< a wrong member type reads the whole entry as default
    };
    const Row rows[] = {
        {json::array({"x"}), ""},
        {json("garbage"), ""},
        {json(nullptr), ""},
        {json::object(), ""},
        {json{{"filename", 7}, {"options", json::object()}}, ""},
        {json{{"filename", "b.gcode"}, {"options", 7}}, ""},
        {json{{"filename", "c.gcode"}, {"options", {{"y", "yes"}}}}, ""},
        {json{{"filename", "a.gcode"}}, "a.gcode"}, // a missing options member is valid
    };
    for (const auto& row : rows) {
        CAPTURE(row.in.dump());
        const auto decoded = helix::queue::decode_queued_job_entry(row.in);
        CHECK(decoded.filename == row.filename);
        CHECK(decoded.options.empty());
    }
}

TEST_CASE("queued job options map decode keeps only well-formed rows", "[job_queue][options]") {
    // The parent key's value: one child per stored job.
    json mixed;
    mixed["good"] = {{"filename", "a.gcode"}, {"options", {{"x", true}}}};
    mixed["not_an_object"] = "oops";
    mixed["no_filename_key"] = {{"options", json::object()}};
    mixed["options_not_object"] = {{"filename", "b.gcode"}, {"options", 7}};
    mixed["option_not_bool"] = {{"filename", "c.gcode"}, {"options", {{"y", "yes"}}}};

    const auto decoded = helix::queue::decode_queued_job_options(mixed);
    REQUIRE(decoded.size() == 1);
    CHECK(decoded.count("good") == 1);
    CHECK(decoded.at("good").filename == "a.gcode");
    CHECK(decoded.at("good").options.at("x") == true);

    // Non-object parents decode to an empty map.
    CHECK(helix::queue::decode_queued_job_options(json::array({"0001"})).empty());
    CHECK(helix::queue::decode_queued_job_options(json::object()).empty());
}

TEST_CASE("stale_queued_job_option_ids names stored ids absent from the queue",
          "[job_queue][options]") {
    using helix::queue::stale_queued_job_option_ids;
    const auto stored = sample_map();

    SECTION("nothing stale") {
        CHECK(stale_queued_job_option_ids(stored, {"0002", "0001"}).empty());
    }

    SECTION("empty store is never stale") {
        CHECK(stale_queued_job_option_ids({}, {}).empty());
        CHECK(stale_queued_job_option_ids({}, {"0001"}).empty());
    }

    SECTION("one job left the queue") {
        const auto stale = stale_queued_job_option_ids(stored, {"0002"});
        REQUIRE(stale.size() == 1);
        CHECK(stale[0] == "0001");
    }

    SECTION("empty queue makes every stored id stale") {
        const auto stale = stale_queued_job_option_ids(stored, {});
        REQUIRE(stale.size() == 2);
        // Key order: the store is a std::map
        CHECK(stale[0] == "0001");
        CHECK(stale[1] == "0002");
    }
}

namespace {

helix::JobQueueEntry entry(const char* job_id, const char* filename) {
    return {job_id, filename, 0.0, 0.0};
}

} // namespace

TEST_CASE("find_new_job_id recovers the id added between two queue snapshots",
          "[job_queue][options]") {
    struct Row {
        const char* name;
        std::vector<std::string> before;
        std::vector<helix::JobQueueEntry> after;
        std::string found; ///< "" = none
    };
    const std::vector<std::string> before = {"0001", "0002"};
    const auto a = entry("0001", "a.gcode");
    const auto b = entry("0002", "b.gcode");
    const auto x = entry("0003", "x.gcode");
    const Row rows[] = {
        {"one new id", before, {a, b, x}, "0003"},
        {"unchanged queue", before, {a, b}, ""},
        {"empty before, one entry", {}, {entry("0007", "only.gcode")}, "0007"},
        // Another client queued concurrently: saved options must not attach to the wrong job.
        {"two new ids: refuse to guess", before, {a, b, x, entry("0004", "y.gcode")}, ""},
        {"one removed while ours was added", before, {b, x}, "0003"},
        {"duplicate filename", before, {a, b, entry("0009", "b.gcode")}, "0009"},
        {"empty everything", {}, {}, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(helix::queue::find_new_job_id(row.before, row.after).value_or("") == row.found);
    }
}

TEST_CASE("automatic_transition parse off server.config", "[job_queue][options]") {
    struct Row {
        const char* result; ///< the response's "result"; nullptr = no result at all
        bool expected;
    };
    const Row rows[] = {
        {R"({"config": {"job_queue": {"automatic_transition": true}}})", true},
        {R"({"config": {"job_queue": {"automatic_transition": false}}})", false},
        {R"({"config": {"file_manager": {}}})", false},
        {R"({"config": {"job_queue": {"job_transition_delay": 0.5}}})", false},
        {R"({"debug": {}})", false},
        {R"({"config": {"job_queue": {"automatic_transition": "yes"}}})", false},
        {nullptr, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.result);
        json response = json::object();
        if (row.result) {
            response["result"] = json::parse(row.result, nullptr, false);
            REQUIRE(response["result"].is_object());
        }
        CHECK(helix::parse_automatic_transition(response) == row.expected);
    }
}
