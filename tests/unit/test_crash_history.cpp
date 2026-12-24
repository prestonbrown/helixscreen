// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/breadcrumb_capture.h"
#include "system/crash_handler.h"
#include "system/crash_history.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// CrashHistory: persistent crash submission history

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

// async_d / sync_d crumbs carry "<class>:<name>" (#960). Apart from
// test_crash_handler.cpp because a named widget needs LVGL up.

namespace {

/// Fill the 256-slot ring so the crumb under test is unambiguously last.
void drain_ring() {
    for (int i = 0; i < 256; ++i) {
        crash_handler::breadcrumb::note("drain", "drain");
    }
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Crash: delete crumbs name a widget that has a name",
                 "[telemetry][crash][960]") {
    drain_ring();
    lv_obj_t* named = lv_obj_create(lv_screen_active());
    lv_obj_set_name(named, "print_card_thumb");
    lv_obj_t* anon = lv_obj_create(lv_screen_active());

    helix_crash_note_async_del(named, "lv_obj");
    auto lines = helix::capture_breadcrumb_lines();
    REQUIRE_FALSE(lines.empty());
    CHECK(lines.back().find("async_d") != std::string::npos);
    CHECK(lines.back().find("lv_obj:print_card_thumb") != std::string::npos);

    // Unnamed: the bare class, with no dangling ":".
    helix_crash_note_sync_del(anon, "lv_obj");
    lines = helix::capture_breadcrumb_lines();
    REQUIRE_FALSE(lines.empty());
    CHECK(lines.back().find("sync_d") != std::string::npos);
    CHECK(lines.back().find("lv_obj") != std::string::npos);
    CHECK(lines.back().find("lv_obj:") == std::string::npos);

    lv_obj_delete(anon);
    lv_obj_delete(named);
}

TEST_CASE_METHOD(LVGLTestFixture, "Crash: an over-long widget name cannot overrun the crumb slot",
                 "[telemetry][crash][960]") {
    // Subject is a fixed 60-byte slot. "<class>:<name>" is assembled by hand,
    // so an unbounded name is exactly where a buffer overrun would land, in
    // the crash handler, which is the worst place to have one.
    drain_ring();

    lv_obj_t* obj = lv_obj_create(lv_screen_active());
    REQUIRE(obj != nullptr);
    const std::string huge(400, 'N');
    lv_obj_set_name(obj, huge.c_str());

    helix_crash_note_async_del(obj, "lv_obj");

    auto lines = helix::capture_breadcrumb_lines();
    REQUIRE_FALSE(lines.empty());
    const std::string& last = lines.back();

    // Format: "crumb:<ms> <cat> <subj> <detail>". Subject must be truncated to
    // the slot and still null-terminated (garbage would leak neighbouring bytes).
    CHECK(last.find("async_d") != std::string::npos);
    CHECK(last.find("lv_obj:N") != std::string::npos);
    CHECK(last.size() < 200);

    lv_obj_delete(obj);
}

// The crash record's `map:` lines: one per /proc/self/maps line, each whole.
//
// A maps file longer than one read has a line cut by the end of that read. It
// must still reach the record as one line, because a resolver matches a frame
// address against the address range at the start of each line.

namespace {

namespace fs = std::filesystem;

/// Runs the maps text through copy_map_lines() and returns what it wrote.
std::string map_lines(const std::string& maps_text) {
    const fs::path dir = fs::temp_directory_path() /
                         ("helix_map_lines_" + std::to_string(static_cast<long>(::getpid())));
    fs::create_directories(dir);
    const fs::path maps_path = dir / "maps";
    const fs::path record_path = dir / "record";
    {
        std::ofstream ofs(maps_path, std::ios::binary);
        ofs << maps_text;
    }
    const int maps_fd = ::open(maps_path.c_str(), O_RDONLY);
    REQUIRE(maps_fd >= 0);
    const int record_fd = ::open(record_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    REQUIRE(record_fd >= 0);

    crash_handler::detail::copy_map_lines(maps_fd, record_fd);

    ::close(maps_fd);
    ::close(record_fd);

    std::string written;
    {
        std::ifstream ifs(record_path, std::ios::binary);
        written.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }
    fs::remove_all(dir);
    return written;
}

/// A maps line with a path of `pad` letters: 49 fixed bytes, then the padding.
std::string mapping(int index, int pad) {
    const std::string lo = std::to_string(0x10000u * static_cast<unsigned>(index + 1));
    return lo + "-" + lo + " r-xp 00000000 08:01 " + std::to_string(index) + "   /lib/lib" +
           std::string(static_cast<size_t>(pad), 'x') + ".so\n";
}

std::string with_map_prefix(const std::string& lines) {
    std::string expected;
    std::string::size_type start = 0;
    while (start < lines.size()) {
        const std::string::size_type end = lines.find('\n', start);
        expected += "map:";
        expected += lines.substr(start, end == std::string::npos ? end : end - start);
        expected += "\n";
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return expected;
}

} // namespace

TEST_CASE("Crash: a map line cut by the end of a read is written once, whole",
          "[telemetry][crash][map_lines]") {
    // Several reads' worth of lines. No two neighbors share a length, so the
    // end of a read cannot fall on a line break.
    std::string maps;
    for (int i = 0; i < 400; ++i) {
        maps += mapping(i, i % 61);
    }
    REQUIRE(maps.size() > 3 * 8192);

    const std::string written = map_lines(maps);

    CHECK(written == with_map_prefix(maps));
}

TEST_CASE("Crash: a maps file with no newline on its last line keeps that line",
          "[telemetry][crash][map_lines]") {
    CHECK(map_lines("7f000-7f100 r--p 00000000 08:01 1   /lib/ld.so\n7f200-7f300 r-xp 00000000 "
                    "08:01 1   /lib/ld.so") ==
          "map:7f000-7f100 r--p 00000000 08:01 1   /lib/ld.so\n"
          "map:7f200-7f300 r-xp 00000000 08:01 1   /lib/ld.so\n");
}

TEST_CASE("Crash: a map line past the line buffer's end is cut, not split",
          "[telemetry][crash][map_lines]") {
    const std::string written = map_lines(std::string(9000, 'y') + "\n");

    // The cut is a tail loss: the resolver reads the address range at the start.
    CHECK(std::count(written.begin(), written.end(), '\n') == 1);
    CHECK(written.rfind("map:", 0) == 0);
    CHECK(written.size() < 4 + 9000 + 1);
}
