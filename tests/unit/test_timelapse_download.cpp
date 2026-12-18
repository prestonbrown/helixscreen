// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/file_io.h"
#include "helix_fs.h"
#include "test_helpers/unique_temp_dir.h"
#include "timelapse_download.h"

#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>

#include "../catch_amalgamated.hpp"

using namespace helix::timelapse;

namespace {

/// The part after "<16 hex>_".
std::string tail_of(const std::string& name) {
    REQUIRE(name.size() > 17);
    REQUIRE(name[16] == '_');
    return name.substr(17);
}

void set_mtime(const std::string& path, time_t seconds) {
    const timespec times[2] = {{seconds, 0}, {seconds, 0}};
    REQUIRE(utimensat(AT_FDCWD, path.c_str(), times, 0) == 0);
}

} // namespace

TEST_CASE("Timelapse download: a server name never becomes a path outside the folder",
          "[timelapse][download]") {
    struct Case {
        std::string server_name;
        std::string tail;
    };
    const std::vector<Case> cases = {
        {"plain.mp4", "plain.mp4"},
        {"../x.mp4", "x.mp4"},
        {"../../../etc/passwd", "passwd"},
        {"a/../../b.mp4", "b.mp4"},
        {"..\\..\\win.mp4", "win.mp4"},
        {"..", "video"},
        {".", "video"},
        {"", "video"},
        {"dir/", "video"},
        {".hidden.mp4", "hidden.mp4"},
        {"...mp4", "mp4"},
        {std::string("evil\0.mp4", 9), "evil_.mp4"},
        {"a b(1)\n.mp4", "a_b_1__.mp4"},
    };
    for (const auto& c : cases) {
        INFO("server name: " << c.server_name);
        const std::string name = local_download_name("printer:7125", c.server_name);
        CHECK(tail_of(name) == c.tail);
        CHECK(name.find_first_of(std::string("/\\\0", 3)) == std::string::npos);
        CHECK(name.front() != '.');
    }
}

TEST_CASE("Timelapse download: a long name keeps its end, extension included",
          "[timelapse][download]") {
    const std::string name = local_download_name("p:1", std::string(300, 'a') + ".mp4");
    CHECK(tail_of(name) == std::string(92, 'a') + ".mp4");
}

TEST_CASE("Timelapse download: another printer's or folder's video gets its own copy",
          "[timelapse][download]") {
    const std::string here = local_download_name("a:7125", "v.mp4");
    CHECK(here == local_download_name("a:7125", "v.mp4"));
    CHECK(here != local_download_name("b:7125", "v.mp4"));
    CHECK(here != local_download_name("a:7125", "sub/v.mp4"));
}

TEST_CASE("Timelapse download: refused without TLS or without room, allowed when unknown",
          "[timelapse][download]") {
    constexpr uint64_t kMiB = 1024 * 1024;
    auto check = [](uint64_t size, std::optional<uint64_t> free_bytes, bool tls) {
        DownloadCheck c;
        c.listed_size = size;
        c.free_bytes = free_bytes;
        c.needs_platform_tls = tls;
        return check_download(c);
    };
    CHECK(check(100 * kMiB, 1000 * kMiB, false) == DownloadRefusal::None);
    CHECK(check(100 * kMiB, 116 * kMiB, false) == DownloadRefusal::None);
    CHECK(check(100 * kMiB, 116 * kMiB - 1, false) == DownloadRefusal::NoSpace);
    CHECK(check(100 * kMiB, 50 * kMiB, false) == DownloadRefusal::NoSpace);
    CHECK(check(0, 1, false) == DownloadRefusal::None);
    CHECK(check(100 * kMiB, std::nullopt, false) == DownloadRefusal::None);
    CHECK(check(1, 1000 * kMiB, true) == DownloadRefusal::NeedsTls);
    CHECK(check(100 * kMiB, 1, true) == DownloadRefusal::NeedsTls);
    // A listed size near the top of the range never wraps past the free space.
    CHECK(check(UINT64_MAX - 1, 1000 * kMiB, false) == DownloadRefusal::NoSpace);
    CHECK(check(1, 1 * kMiB, false) == DownloadRefusal::NoSpace);
}

TEST_CASE("Timelapse download: progress is a percent of the size, or MiB when it is unknown",
          "[timelapse][download]") {
    constexpr uint64_t kMiB = 1024 * 1024;
    CHECK(download_progress_step(0, 100 * kMiB) == 0);
    // 99 MiB of 100: received * 100 wraps a 32-bit size_t above ~42.9 MB.
    CHECK(download_progress_step(99 * kMiB, 100 * kMiB) == 99);
    CHECK(download_progress_step(100 * kMiB, 100 * kMiB) == 100);
    CHECK(download_progress_step(120 * kMiB, 100 * kMiB) == 100);
    CHECK(download_progress_step(5 * kMiB + 1, 0) == 5);
}

TEST_CASE("Timelapse download: a copy of the listed size is played again",
          "[timelapse][download]") {
    CHECK(reuse_local_copy(1234, 1234));
    CHECK_FALSE(reuse_local_copy(1233, 1234));
    CHECK_FALSE(reuse_local_copy(std::nullopt, 1234));
    CHECK_FALSE(reuse_local_copy(0, 0));
}

TEST_CASE("Timelapse download: the three most recently used copies stay, partials go",
          "[timelapse][download]") {
    std::vector<LocalCopy> copies = {
        {"a.mp4", 10}, {"b.mp4", 50}, {"c.mp4", 30},
        {"d.mp4", 40}, {"e.mp4", 20}, {"f.mp4.part", 99},
    };
    auto evict = downloads_to_evict(copies, 3);
    std::sort(evict.begin(), evict.end());
    CHECK(evict == std::vector<std::string>{"a.mp4", "e.mp4", "f.mp4.part"});

    CHECK(downloads_to_evict({{"a.mp4", 1}, {"b.mp4", 2}}, 3).empty());
    CHECK(downloads_to_evict({{"a.mp4", 5}, {"b.mp4", 5}}, 1) == std::vector<std::string>{"a.mp4"});
}

TEST_CASE("Timelapse download: pruning deletes the old copies on disk and keeps a replayed one",
          "[timelapse][download]") {
    helix::test::ScopedTempDir dir("tl_download");
    for (const char* name : {"old.mp4", "mid.mp4", "new.mp4", "newest.mp4", "x.mp4.part"}) {
        REQUIRE(helix::text_io::write_file(dir.file(name), "v"));
    }
    set_mtime(dir.file("old.mp4"), 1000);
    set_mtime(dir.file("mid.mp4"), 2000);
    set_mtime(dir.file("new.mp4"), 3000);
    set_mtime(dir.file("newest.mp4"), 4000);
    set_mtime(dir.file("x.mp4.part"), 5000);

    mark_used(dir.file("old.mp4"));
    CHECK(prune_downloads(dir.path(), 3) == 2);

    CHECK(helix::fs::exists(dir.file("old.mp4")));
    CHECK_FALSE(helix::fs::exists(dir.file("mid.mp4")));
    CHECK(helix::fs::exists(dir.file("new.mp4")));
    CHECK(helix::fs::exists(dir.file("newest.mp4")));
    CHECK_FALSE(helix::fs::exists(dir.file("x.mp4.part")));
}
