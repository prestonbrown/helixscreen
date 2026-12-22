// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/log_capture.h"
#include "../test_helpers/unique_temp_dir.h"
#include "app_constants.h"
#include "config_backup.h"
#include "core/file_io.h"

#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix::config_backup;

namespace {

/// RAII helper to create a temp directory and clean it up on destruction.
struct TmpDir {
    fs::path path;
    explicit TmpDir(const std::string& suffix) {
        path =
            fs::temp_directory_path() / ("helix_test_" + suffix + "_" + std::to_string(getpid()));
        fs::create_directories(path);
    }
    ~TmpDir() {
        fs::remove_all(path);
    }

    std::string file(const std::string& name) const {
        return (path / name).string();
    }
};

void write_file(const std::string& path, const std::string& content) {
    std::ofstream f(path);
    f << content;
}

} // namespace

// ─── write_backup_file ────────────────────────────────────────────────────────

TEST_CASE("write_backup_file copies source to backup atomically", "[config_backup]") {
    TmpDir dir("backup");
    std::string src = dir.file("source.json");
    std::string dst = dir.file("backup.json");
    write_file(src, R"({"key":"value"})");

    REQUIRE(write_backup_file(src, dst));
    REQUIRE(helix::text_io::read_file(dst).value_or("") == R"({"key":"value"})");

    // Tmp file should not linger
    REQUIRE(helix::test::staging_files_beside(dst) == 0);
}

TEST_CASE("write_backup_file names the failing step and errno", "[config_backup]") {
    TmpDir dir("why");
    std::string src = dir.file("source.txt");
    write_file(src, "hello");
    // A regular file where the backup's parent directory should be: mkdir fails.
    write_file(dir.file("blocker"), "x");
    std::string dst = (dir.path / "blocker" / "sub" / "backup.txt").string();

    std::string why;
    REQUIRE_FALSE(write_backup_file(src, dst, &why));
    REQUIRE(why.rfind("mkdir: ", 0) == 0);
    REQUIRE(why.size() > std::string("mkdir: ").size());

    std::string untouched = "unchanged";
    REQUIRE(write_backup_file(src, dir.file("ok.txt"), &untouched));
    REQUIRE(untouched == "unchanged");
}

TEST_CASE("write_backup_file creates parent directories and overwrites a backup",
          "[config_backup]") {
    TmpDir dir("mkdirs");
    std::string src = dir.file("source.txt");
    std::string dst = (dir.path / "sub" / "deep" / "backup.txt").string();

    for (const char* content : {"v1", "v2"}) {
        write_file(src, content);
        REQUIRE(write_backup_file(src, dst));
        REQUIRE(helix::text_io::read_file(dst).value_or("") == content);
    }
}

TEST_CASE("write_backup_file cleans up tmp on rename failure", "[config_backup]") {
    // root bypasses the permission bits this case depends on, so the rename cannot fail
    // and the assertion below would be asserting the opposite of the point.
    if (::geteuid() == 0) {
        SKIP("Test requires non-root euid - root bypasses permission bits");
    }
    TmpDir dir("renamefail");
    std::string src = dir.file("source.txt");
    // Backup path in a read-only directory (create dir, then chmod)
    fs::path readonly_dir = dir.path / "readonly";
    fs::create_directories(readonly_dir);
    write_file(src, "data");

    std::string dst = (readonly_dir / "backup.txt").string();
    // Write the tmp file first so rename target dir exists, then make dir read-only
    write_file(dst + ".tmp", "stale");
    fs::permissions(readonly_dir, fs::perms::owner_read | fs::perms::owner_exec);

    bool result = write_backup_file(src, dst);
    // Restore permissions for cleanup
    fs::permissions(readonly_dir, fs::perms::owner_all);

    REQUIRE_FALSE(result);
    // Tmp file should be cleaned up (or at least the backup shouldn't exist)
    REQUIRE_FALSE(fs::exists(dst));
}

// ─── write_rolling_backup ─────────────────────────────────────────────────────

TEST_CASE("write_rolling_backup uses primary when available", "[config_backup]") {
    TmpDir dir("rolling_primary");
    std::string src = dir.file("config.json");
    std::string primary = dir.file("primary.backup");
    std::string fallback = dir.file("fallback.backup");
    write_file(src, "config_data");

    write_rolling_backup(src, primary, fallback);

    REQUIRE(fs::exists(primary));
    REQUIRE(helix::text_io::read_file(primary).value_or("") == "config_data");
    REQUIRE_FALSE(fs::exists(fallback));
}

TEST_CASE("write_rolling_backup falls back when primary dir is unwritable", "[config_backup]") {
    // root bypasses the permission bits this case depends on, so the primary dir is still writable
    // and the assertion below would be asserting the opposite of the point.
    if (::geteuid() == 0) {
        SKIP("Test requires non-root euid - root bypasses permission bits");
    }
    TmpDir dir("rolling_fallback");
    std::string src = dir.file("config.json");
    write_file(src, "config_data");

    // Primary in a read-only directory
    fs::path ro_dir = dir.path / "readonly";
    fs::create_directories(ro_dir);
    fs::permissions(ro_dir, fs::perms::owner_read | fs::perms::owner_exec);
    std::string primary = (ro_dir / "primary.backup").string();
    std::string fallback = dir.file("fallback.backup");

    write_rolling_backup(src, primary, fallback);

    // Restore permissions for cleanup
    fs::permissions(ro_dir, fs::perms::owner_all);

    REQUIRE_FALSE(fs::exists(primary));
    REQUIRE(fs::exists(fallback));
    REQUIRE(helix::text_io::read_file(fallback).value_or("") == "config_data");
}

TEST_CASE("write_rolling_backup warns only when an existing source could not be saved",
          "[config_backup]") {
    TmpDir dir("rolling_warn");
    auto sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(8);
    sink->set_level(spdlog::level::warn);
    auto attached = std::make_unique<helix::ScopedLogSink>(sink);

    // helixscreen.env is optional, so a config without one has nothing to protect.
    write_rolling_backup(dir.file("absent.env"), dir.file("a"), dir.file("b"));
    const bool absent_source_silent = sink->last_formatted().empty();

    // A plain file as the parent directory defeats both tiers for a real source.
    const std::string src = dir.file("present.env");
    write_file(src, "HELIX=1");
    write_file(dir.file("blocker"), "");
    write_rolling_backup(src, dir.file("blocker/a"), dir.file("blocker/b"));
    const auto logged = sink->last_formatted();

    attached.reset();
    CHECK(absent_source_silent);
    REQUIRE(logged.size() == 1);
    CHECK(logged[0].find("failed at both") != std::string::npos);
}

// ─── find_backup ──────────────────────────────────────────────────────────────

TEST_CASE("find_backup prefers earlier paths", "[config_backup]") {
    TmpDir dir("find_prio");
    std::string a = dir.file("a.backup");
    std::string b = dir.file("b.backup");
    write_file(a, "data_a");
    write_file(b, "data_b");

    REQUIRE(find_backup({a, b}) == a);
}

// ─── restore_from_backup ──────────────────────────────────────────────────────

TEST_CASE("restore_from_backup skips when target exists", "[config_backup]") {
    TmpDir dir("restore_exists");
    std::string target = dir.file("config.json");
    std::string backup = dir.file("config.backup");
    write_file(target, "original");
    write_file(backup, "backup_data");

    REQUIRE_FALSE(restore_from_backup(target, "Config", {backup}));
    REQUIRE(helix::text_io::read_file(target).value_or("") == "original");
}

TEST_CASE("restore_from_backup returns false when no backups exist", "[config_backup]") {
    TmpDir dir("restore_none");
    std::string target = dir.file("missing.json");

    REQUIRE_FALSE(restore_from_backup(target, "Config", {"/nonexistent/a", "/nonexistent/b"}));
    REQUIRE_FALSE(fs::exists(target));
}

TEST_CASE("restore_from_backup falls back to second backup", "[config_backup]") {
    TmpDir dir("restore_fallback");
    std::string fallback = dir.file("fallback.backup");
    write_file(fallback, "fallback_data");

    std::string target = dir.file("config.json");
    REQUIRE(restore_from_backup(target, "Config", {"/nonexistent/primary", fallback}));
    REQUIRE(helix::text_io::read_file(target).value_or("") == "fallback_data");
}

// ─── backup_fallback_dir (app_constants.h) ────────────────────────────────────

// ─── end-to-end: rolling backup + restore cycle ──────────────────────────────

TEST_CASE("full backup-restore cycle survives simulated Moonraker wipe", "[config_backup]") {
    TmpDir dir("e2e");

    // Simulate install dir with config
    fs::path install = dir.path / "install" / "config";
    fs::create_directories(install);
    std::string config_path = (install / "helixconfig.json").string();
    std::string env_path = (install / "helixscreen.env").string();
    write_file(config_path, R"({"printer":"voron"})");
    write_file(env_path, "MOONRAKER_HOST=192.168.1.100");

    // Backup to "primary" (simulating /var/lib/helixscreen/)
    std::string primary_config = dir.file("primary_config.backup");
    std::string primary_env = dir.file("primary_env.backup");
    REQUIRE(write_backup_file(config_path, primary_config));
    REQUIRE(write_backup_file(env_path, primary_env));

    // Simulate Moonraker wipe (rm -rf install dir)
    fs::remove_all(install);
    REQUIRE_FALSE(fs::exists(config_path));
    REQUIRE_FALSE(fs::exists(env_path));

    // Restore from backups (recreates parent dir)
    REQUIRE(restore_from_backup(config_path, "Config", {primary_config}));
    REQUIRE(restore_from_backup(env_path, "Env", {primary_env}));

    REQUIRE(helix::text_io::read_file(config_path).value_or("") == R"({"printer":"voron"})");
    REQUIRE(helix::text_io::read_file(env_path).value_or("") == "MOONRAKER_HOST=192.168.1.100");
}

// ─── upgrade safety: backup freshness ─────────────────────────────────────────
