// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_file_roots.cpp
 * @brief Parsing of server.files.roots, against payloads measured on real printers
 *
 * The file manager's roots are the only thing on the HTTP API that names the
 * writable config directory in absolute terms. Every other signal is relative to
 * a config root we are trying to locate in the first place, which is what made
 * the Creality K2 case unsolvable: Moonraker reports a "moonraker.conf" that the
 * file API cannot serve, and nothing else in the API says where either lives.
 */

#include "../fake_moonraker_client.h"
#include "moonraker_file_api.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::parse_file_roots;
using helix::writable_root_path;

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

/// Captured from a stock Creality K1C (192.168.30.182) on 2026-08-14 — the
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
