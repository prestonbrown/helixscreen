// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_config_path_candidates.cpp
 * @brief Resolving a filename Moonraker reported to a path the file API takes
 *
 * server.config names each loaded file relative to the root config's directory,
 * or by absolute path outside it; the file API addresses files under its
 * "config" root. K1 and U1 report names under that root, K2 a vendor file the
 * API does not serve, AD5M another tree whose tail is served. So the result is
 * a list of candidates, and a speculative one needs an exact content match
 * before anything is written.
 */

#include "moonraker_config_manager.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::MoonrakerConfigManager;

TEST_CASE("candidate_config_paths ranks the paths a reported filename may be served under",
          "[config_candidates][speculative]") {
    const char* const k2_root = "/mnt/UDISK/printer_data/config";
    struct Row {
        const char* reported;
        const char* root; // "": none reported
        std::vector<std::string> expected;
        bool speculative;
    };
    const Row rows[] = {
        {"moonraker.conf", "/usr/data/printer_data/config", {"moonraker.conf"}, false},
        {"extended/moonraker/04_remote_screen.cfg",
         "/oem/printer_data/config",
         {"extended/moonraker/04_remote_screen.cfg"},
         false},
        {"sub/helixscreen.conf", "", {"sub/helixscreen.conf"}, false},
        // Under the root: the prefix is stripped, a trailing slash or not.
        {"/usr/data/printer_data/config/sub/dir/x.conf",
         "/usr/data/printer_data/config",
         {"sub/dir/x.conf"},
         false},
        {"/opt/config/helixscreen.conf", "/opt/config/", {"helixscreen.conf"}, false},
        // Outside the root: the tail after the last "config", then the basename, once each.
        {"/root/printer_data/config/moonraker.conf", "/opt/config", {"moonraker.conf"}, true},
        {"/root/printer_data/config/mod_data/user.moonraker.conf",
         "/opt/config",
         {"mod_data/user.moonraker.conf", "user.moonraker.conf"},
         true},
        {"/config/printer_data/config/mod_data/x.conf",
         "/opt/config",
         {"mod_data/x.conf", "x.conf"},
         true},
        {"/usr/share/moonraker/moonraker.conf", k2_root, {"moonraker.conf"}, true},
        {"/root/printer_data/config/moonraker.conf", "", {"moonraker.conf"}, true},
        // A lookalike sibling of the root is outside it.
        {"/mnt/UDISK/printer_data/config_backup/helixscreen.conf",
         k2_root,
         {"helixscreen.conf"},
         true},
        // A traversal never becomes a write target.
        {"../outside.conf", k2_root, {}, false},
        {"/mnt/UDISK/printer_data/config/../evil.conf", k2_root, {}, false},
        {"/root/printer_data/config/../evil.conf", "/opt/config", {}, false},
        {"/root/printer_data/config/mod_data/../../evil.conf", "/opt/config", {}, false},
        // Nothing that names a file.
        {"", "/opt/config", {}, false},
        {"   ", "/opt/config", {}, false},
        {"/", "/opt/config", {}, true},
        {"/opt/config", "/opt/config", {}, false},
        {"/opt/config/", "/opt/config", {}, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.reported, row.root);
        CHECK(MoonrakerConfigManager::candidate_config_paths(row.reported, row.root) ==
              row.expected);
        CHECK(MoonrakerConfigManager::candidates_are_speculative(row.reported, row.root) ==
              row.speculative);
    }
}
