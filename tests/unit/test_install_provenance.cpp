// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/helix_install_roots.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "../test_helpers/unique_temp_dir.h"
#include "install_provenance.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

TEST_CASE("Install provenance: a marker reports only an allowlisted word", "[telemetry][session]") {
    namespace ip = helix::install_provenance;
    const auto dir = std::filesystem::temp_directory_path() /
                     ("helix_provenance_" + std::to_string(::getpid()) + "_marker");
    std::filesystem::create_directories(dir);
    const auto write = [&](const std::string& body) {
        std::ofstream(dir / ip::kMarkerFile, std::ios::trunc) << body;
    };

    CHECK(std::string(ip::read_install_source(dir.string())) == "unknown");
    write("kiauh\n");
    CHECK(std::string(ip::read_install_source(dir.string())) == "kiauh");
    write("helper-script");
    CHECK(std::string(ip::read_install_source(dir.string())) == "helper-script");
    write("/home/alice/secret\n");
    CHECK(std::string(ip::read_install_source(dir.string())) == "unknown");
    write("KIAUH\n");
    CHECK(std::string(ip::read_install_source(dir.string())) == "unknown");
    write("");
    CHECK(std::string(ip::read_install_source(dir.string())) == "unknown");

    std::filesystem::remove_all(dir);
}

TEST_CASE("Install provenance: the host mod comes from its filesystem marker",
          "[telemetry][session]") {
    namespace ip = helix::install_provenance;
    const auto root = std::filesystem::temp_directory_path() /
                      ("helix_provenance_" + std::to_string(::getpid()) + "_root");
    const auto with = [&](const std::string& path) {
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        std::filesystem::create_directories((root / path).parent_path());
        std::ofstream(root / path) << "";
        return std::string(ip::detect_host_mod(root.string()));
    };

    CHECK(with("nothing/here") == "none");
    CHECK(with("ZMOD") == "zmod");
    CHECK(with("opt/config/mod/.shell/common.sh") == "forge_x");
    CHECK(with("usr/data/config/mod/.shell/platform.sh") == "forge_x");
    CHECK(with("root/printer_software/klipper") == "klipper_mod");
    CHECK(with("usr/bin/update-cosmos") == "cosmos");
    CHECK(with("etc/hooks/lmd.d/30-helixscreen.sh") == "paxx");
    CHECK(with("usr/data/pellcorp/k1") == "simple_af");
    CHECK(with("useremain/rinkhals/.version") == "rinkhals");

    std::filesystem::remove_all(root);
}

namespace {

/// A host under a temp root: installs (a tree with bin/helix-screen) and the
/// service definitions that start them.
struct ServiceHost {
    ServiceHost() : root(helix::test::unique_temp_dir("helix_service_host")) {}
    ~ServiceHost() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    ServiceHost(const ServiceHost&) = delete;
    ServiceHost& operator=(const ServiceHost&) = delete;

    /// An install at @p dir (a host path); returns where it sits under the root.
    std::string install(const std::string& dir) const {
        std::filesystem::create_directories(root + dir + "/bin");
        std::ofstream(root + dir + "/bin/helix-screen") << "";
        return root + dir;
    }

    void write(const std::string& path, const std::string& body) const {
        std::filesystem::create_directories(std::filesystem::path(root + path).parent_path());
        std::ofstream(root + path) << body;
    }

    void unit(const std::string& dir) const {
        write("/etc/systemd/system/helixscreen.service",
              "[Service]\nUser=biqu\nWorkingDirectory=" + dir + "\nExecStart=" + dir +
                  "/bin/helix-launcher.sh\n");
    }

    void init_script(const std::string& name, const std::string& daemon_dir_line) const {
        write("/etc/init.d/" + name,
              "#!/bin/sh\nNAME=\"helixscreen\"\n" + daemon_dir_line +
                  "\nif [ ! -x x ]; then\n    DAEMON_DIR=\"$_self_dir\"\nfi\n");
    }

    std::string root;
};

} // namespace

TEST_CASE("Install provenance: the service definitions name the install roots they start",
          "[install_provenance][side_install]") {
    namespace ip = helix::install_provenance;
    ServiceHost host;
    using Roots = std::vector<std::string>;

    CHECK(ip::service_install_roots(host.root).empty());

    host.unit("/home/biqu/helixscreen");
    // The installer's own spelling, its trailing comment, and an assignment in a
    // branch that only names a variable.
    host.init_script("S99helixscreen",
                     "DAEMON_DIR=\"/usr/data/helixscreen\"  # Updated by installer");
    host.init_script("S50other", "DAEMON_DIR=\"/opt/other\"");
    host.init_script(".S80helixscreen.bak", "DAEMON_DIR=/opt/backup");
    CHECK(ip::service_install_roots(host.root) ==
          Roots{"/home/biqu/helixscreen", "/usr/data/helixscreen"});

    SECTION("a bare or single-quoted value") {
        host.init_script("S99helixscreen", "DAEMON_DIR=/mnt/UDISK/helixscreen # k2");
        host.init_script("helixscreen", "DAEMON_DIR='/srv/helixscreen'");
        CHECK(ip::service_install_roots(host.root) ==
              Roots{"/home/biqu/helixscreen", "/mnt/UDISK/helixscreen", "/srv/helixscreen"});
    }

    SECTION("the unit's last WorkingDirectory= is the one systemd uses") {
        host.write("/etc/systemd/system/helixscreen.service",
                   "[Service]\nWorkingDirectory=/opt/helixscreen\nWorkingDirectory=/srv/hs\n");
        CHECK(ip::service_install_roots(host.root) == Roots{"/srv/hs", "/usr/data/helixscreen"});
    }

    SECTION("a template placeholder names nothing") {
        host.unit("@@INSTALL_DIR@@");
        host.init_script("S99helixscreen", "NAME=x");
        CHECK(ip::service_install_roots(host.root).empty());
    }
}

TEST_CASE("Install provenance: only the install a service starts is the printer's",
          "[install_provenance][side_install]") {
    namespace ip = helix::install_provenance;
    ServiceHost host;
    const std::string installed = host.install("/home/biqu/helixscreen");
    const std::string beside = host.install("/home/biqu/helixscreen-pf3d");

    SECTION("no service definition: nothing else claims the printer") {
        CHECK(ip::service_claim(beside, host.root) == ip::ServiceClaim::NamesNoInstall);
        CHECK(ip::is_printers_install(beside, host.root));
    }

    SECTION("the unit starts the installed tree, not the copy beside it") {
        host.unit("/home/biqu/helixscreen");
        CHECK(ip::service_claim(installed, host.root) == ip::ServiceClaim::NamesThisTree);
        CHECK(ip::service_claim(beside, host.root) == ip::ServiceClaim::NamesAnotherInstall);
        CHECK(ip::is_printers_install(installed, host.root));
        CHECK_FALSE(ip::is_printers_install(beside, host.root));
        // A running tree that could not be resolved keeps today's behavior.
        CHECK(ip::service_claim("", host.root) == ip::ServiceClaim::NamesNoInstall);
        // A source checkout run against the printer is no install of its own.
        CHECK_FALSE(ip::is_printers_install(host.root + "/home/biqu/src", host.root));
    }

    SECTION("an init script's DAEMON_DIR decides the same way") {
        host.init_script("S99helixscreen", "DAEMON_DIR=\"/home/biqu/helixscreen\"");
        CHECK(ip::is_printers_install(installed, host.root));
        CHECK_FALSE(ip::is_printers_install(beside, host.root));
    }

    SECTION("the same tree through a link is the same install") {
        host.unit("/home/biqu/helixscreen");
        std::filesystem::create_directory_symlink(installed, host.root + "/home/biqu/hs-link");
        CHECK(ip::is_printers_install(host.root + "/home/biqu/hs-link", host.root));
    }

    SECTION("a definition naming a tree that is gone claims nothing") {
        host.unit("/home/biqu/helixscreen-moved");
        CHECK(ip::service_claim(beside, host.root) == ip::ServiceClaim::NamesNoInstall);
    }

    SECTION("a stale definition does not outvote the one naming this tree") {
        host.unit("/home/biqu/helixscreen-pf3d");
        host.init_script("S99helixscreen", "DAEMON_DIR=\"/home/biqu/helixscreen\"");
        CHECK(ip::is_printers_install(beside, host.root));
    }
}

TEST_CASE_METHOD(TelemetryTestFixture, "Session event: carries the stored install source",
                 "[telemetry][session]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.record_session();
    std::ofstream(temp_dir() / helix::install_provenance::kMarkerFile) << "kiauh\n";
    tm.record_session();
    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 2);

    CHECK(snapshot[0]["app"]["install_source"] == "unknown");
    CHECK(snapshot[1]["app"]["install_source"] == "kiauh");
    CHECK(snapshot[1]["app"]["host_mod"] ==
          std::string(helix::install_provenance::detect_host_mod()));
}

// Every platform's install root must be searchable
//
// `helix::kInstallRoots` is what a log tail, a crash-file read and a local
// installer search use to find an install they did not start from. A platform
// missing from it is a device whose logs and crash.txt cannot be recovered from
// a debug bundle, and nothing about that failure is visible from the device -
// the bundle uploads successfully with the field simply absent.
//
// `assets/config/platforms.json` is the list of platforms that ship, so it is
// the thing to check against.

using json = nlohmann::json;

namespace {

json load_manifest() {
    std::filesystem::path path =
        std::filesystem::current_path() / "assets" / "config" / "platforms.json";
    INFO("manifest path: " << path.string());
    REQUIRE(std::filesystem::exists(path));
    std::ifstream f(path);
    REQUIRE(f.good());
    json j;
    f >> j;
    return j;
}

bool searchable(const std::string& root) {
    return std::any_of(std::begin(helix::kInstallRoots), std::end(helix::kInstallRoots),
                       [&](const char* known) { return root == known; });
}

bool is_state_root(const std::string& root) {
    return std::any_of(std::begin(helix::kStateRoots), std::end(helix::kStateRoots),
                       [&](const char* known) { return root == known; });
}

} // namespace

TEST_CASE("every root the platform manifest names is one the app looks in",
          "[install-roots][manifest]") {
    const json manifest = load_manifest();
    const auto platforms = manifest.find("platforms");
    REQUIRE(platforms != manifest.end());

    for (auto it = platforms->begin(); it != platforms->end(); ++it) {
        const json& storage = it.value()["storage"];
        CAPTURE(it.key());

        // A relocated platform leaves devices at previous_root until each is migrated. A
        // discovered root is resolved at runtime and has nothing fixed to list.
        for (const char* key : {"root", "previous_root"}) {
            const std::string root = storage.value(key, "");
            if (root.empty() || root[0] != '/')
                continue;
            CAPTURE(key, root);
            CHECK(searchable(root));
        }
        for (const char* key : {"state_root", "previous_state_root"}) {
            const std::string root = storage.value(key, "");
            if (root.empty() || root[0] != '/')
                continue;
            CAPTURE(key, root);
            CHECK(is_state_root(root));
        }
        if (!storage.contains("root_by_firmware"))
            continue;
        for (auto fw = storage["root_by_firmware"].begin(); fw != storage["root_by_firmware"].end();
             ++fw) {
            // Values may describe a conditional ("X if that dir exists, else Y"), so pull
            // out every absolute path that names an install tree.
            const std::string value = fw.value().get<std::string>();
            size_t pos = 0;
            while ((pos = value.find('/', pos)) != std::string::npos) {
                size_t end = value.find_first_of(" ,", pos);
                std::string candidate = value.substr(pos, end - pos);
                pos = (end == std::string::npos) ? value.size() : end;
                if (candidate.size() > 12 &&
                    candidate.rfind("/helixscreen") == candidate.size() - 12) {
                    CAPTURE(fw.key(), candidate);
                    CHECK(searchable(candidate));
                }
            }
        }
    }

    // The AD5M symlinks its whole /data partition into Moonraker's gcodes root, so anything
    // put there shows in the print-file picker unless its top directory is a dot-entry.
    const auto ad5m = platforms->find("ad5m");
    REQUIRE(ad5m != platforms->end());
    const json& storage = ad5m->at("storage");
    const std::string state_root = storage.value("state_root", "");
    const size_t last_slash = state_root.find_last_of('/');
    INFO("ad5m state_root " << state_root);
    REQUIRE(last_slash != std::string::npos);
    CHECK(state_root[last_slash + 1] == '.');
    CHECK(storage.value("cache_dir", "").rfind(state_root + "/", 0) == 0);

    for (auto it = storage.at("log_file_by_firmware").begin();
         it != storage.at("log_file_by_firmware").end(); ++it) {
        if (!it.value().is_string())
            continue; // null = firmware variant has no log of ours
        const std::string log_path = it.value().get<std::string>();
        if (log_path.rfind("/data/", 0) != 0)
            continue; // firmware variants may log outside the shared partition
        INFO("ad5m log (" << it.key() << ") " << log_path);
        CHECK(log_path.rfind(state_root + "/", 0) == 0);
    }
}
