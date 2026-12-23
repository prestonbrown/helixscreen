// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_crash_history.cpp
 * @brief CrashHistory: persistent crash submission history
 */

#include "system/crash_history.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

class CrashHistoryTestFixture {
  public:
    CrashHistoryTestFixture() {
        temp_dir_ = fs::temp_directory_path() /
                    ("helix_crash_history_test_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(temp_dir_);

        auto& ch = helix::CrashHistory::instance();
        ch.shutdown();
        ch.init(temp_dir_.string());
    }

    ~CrashHistoryTestFixture() {
        helix::CrashHistory::instance().shutdown();
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    helix::CrashHistoryEntry make_entry(int signal = 11, const std::string& name = "SIGSEGV",
                                        const std::string& version = "0.10.12") {
        helix::CrashHistoryEntry entry;
        entry.timestamp = "2026-02-22T04:00:00Z";
        entry.signal = signal;
        entry.signal_name = name;
        entry.app_version = version;
        entry.uptime_sec = 3600;
        entry.fault_addr = "0x00000000";
        entry.fault_code_name = "SEGV_MAPERR";
        entry.github_issue = 142;
        entry.github_url = "https://github.com/prestonbrown/helixscreen/issues/142";
        entry.sent_via = "crash_reporter";
        return entry;
    }

    fs::path temp_dir_;
};

TEST_CASE_METHOD(CrashHistoryTestFixture, "CrashHistory: entries keep every field across a restart",
                 "[crash_history]") {
    auto& ch = helix::CrashHistory::instance();
    auto full = make_entry(6, "SIGABRT", "1.0.0");
    full.uptime_sec = 999;
    full.fault_addr = "0xdeadbeef";
    full.fault_code_name = "SEGV_ACCERR";
    full.sent_via = "telemetry";
    full.fingerprint = "SIGSEGV/0.10.12/0x400abc";
    ch.add_entry(full);

    // No github issue or fault info
    helix::CrashHistoryEntry sparse;
    sparse.timestamp = "2026-02-22T00:00:00Z";
    sparse.signal = 11;
    sparse.signal_name = "SIGSEGV";
    sparse.app_version = "0.10.12";
    sparse.sent_via = "telemetry";
    ch.add_entry(sparse);

    const json j = ch.to_json();
    REQUIRE(j.size() == 2);
    CHECK(j[0]["timestamp"] == "2026-02-22T04:00:00Z");
    CHECK(j[0]["signal"] == 6);
    CHECK(j[0]["signal_name"] == "SIGABRT");
    CHECK(j[0]["app_version"] == "1.0.0");
    CHECK(j[0]["uptime_sec"] == 999);
    CHECK(j[0]["github_issue"] == 142);
    CHECK(j[0]["github_url"] == "https://github.com/prestonbrown/helixscreen/issues/142");
    CHECK(j[0]["sent_via"] == "telemetry");

    ch.shutdown();
    ch.init(temp_dir_.string());

    const auto entries = ch.get_entries();
    REQUIRE(entries.size() == 2);
    const auto& e = entries[0];
    CHECK(e.timestamp == "2026-02-22T04:00:00Z");
    CHECK(e.signal == 6);
    CHECK(e.signal_name == "SIGABRT");
    CHECK(e.app_version == "1.0.0");
    CHECK(e.uptime_sec == 999);
    CHECK(e.fault_addr == "0xdeadbeef");
    CHECK(e.fault_code_name == "SEGV_ACCERR");
    CHECK(e.github_issue == 142);
    CHECK(e.github_url == "https://github.com/prestonbrown/helixscreen/issues/142");
    CHECK(e.sent_via == "telemetry");
    CHECK(entries[1].github_issue == 0);
    CHECK(entries[1].github_url.empty());
    CHECK(entries[1].fault_addr.empty());
    CHECK(ch.has_fingerprint("SIGSEGV/0.10.12/0x400abc"));
}

TEST_CASE_METHOD(CrashHistoryTestFixture, "CrashHistory: FIFO drops oldest entries",
                 "[crash_history]") {
    auto& ch = helix::CrashHistory::instance();

    // Add MAX_ENTRIES + 1 entries
    for (size_t i = 0; i < helix::CrashHistory::MAX_ENTRIES + 1; ++i) {
        auto entry = make_entry();
        entry.github_issue = static_cast<int>(i);
        ch.add_entry(entry);
    }

    auto entries = ch.get_entries();
    REQUIRE(entries.size() == helix::CrashHistory::MAX_ENTRIES);
    // Oldest (issue 0) should be gone, issue 1 should be first
    REQUIRE(entries[0].github_issue == 1);
    // Newest should be last
    REQUIRE(entries.back().github_issue == static_cast<int>(helix::CrashHistory::MAX_ENTRIES));
}

TEST_CASE_METHOD(CrashHistoryTestFixture, "CrashHistory: handles corrupt file gracefully",
                 "[crash_history]") {
    // Write invalid JSON
    std::ofstream ofs((temp_dir_ / "crash_history.json").string());
    ofs << "this is not json {{{";
    ofs.close();

    auto& ch = helix::CrashHistory::instance();
    ch.shutdown();
    ch.init(temp_dir_.string());

    // Should start empty, not crash
    REQUIRE(ch.size() == 0);
}

TEST_CASE("crash_fingerprint: server formula, with a default for each empty part",
          "[crash_history]") {
    CHECK(helix::crash_fingerprint("SIGSEGV", "0.10.12", "0x400abc") == "SIGSEGV/0.10.12/0x400abc");
    CHECK(helix::crash_fingerprint("", "1.0.0", "0x400abc") == "UNKNOWN/1.0.0/0x400abc");
    CHECK(helix::crash_fingerprint("SIGABRT", "", "0x400abc") == "SIGABRT/unknown/0x400abc");
    CHECK(helix::crash_fingerprint("SIGSEGV", "0.10.12", "") == "SIGSEGV/0.10.12/no-bt");
}

TEST_CASE_METHOD(CrashHistoryTestFixture,
                 "CrashHistory: another signal, version or nothing is not a duplicate",
                 "[crash_history]") {
    auto& ch = helix::CrashHistory::instance();
    auto entry = make_entry();
    entry.fingerprint = "SIGSEGV/0.10.12/0x400abc";
    ch.add_entry(entry);

    CHECK_FALSE(ch.has_fingerprint("SIGABRT/0.10.12/0x400abc"));
    CHECK_FALSE(ch.has_fingerprint("SIGSEGV/0.10.13/0x400abc"));
    CHECK_FALSE(ch.has_fingerprint(""));
}

TEST_CASE_METHOD(CrashHistoryTestFixture, "CrashHistory: add_entry before init is safe",
                 "[crash_history]") {
    auto& ch = helix::CrashHistory::instance();
    ch.shutdown(); // ensure uninitialized

    // Should not crash, entry silently dropped
    ch.add_entry(make_entry());
    REQUIRE(ch.size() == 0);
}
