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

#include "json_fwd.h"
#include "queued_job_options.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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
