// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_file_data.h"

#include "../catch_amalgamated.hpp"

namespace {

/// Build a cached entry as it would look after a successful fetch.
PrintFileData make_cached_entry(const std::string& filename, size_t size,
                                const std::string& thumbnail_path) {
    PrintFileData f;
    f.filename = filename;
    f.file_size_bytes = size;
    f.thumbnail_path = thumbnail_path;
    f.metadata_fetched = true;
    return f;
}

} // namespace

// Activation passes retry, which refetches an entry whose thumbnail never landed; a polling
// refresh does not, so a file with no thumbnail is not asked for again every few seconds.
TEST_CASE("when a cached entry carries forward across a listing", "[print_select][merge][retry]") {
    constexpr const char* kPath = "A:helix_thumbs/abc.bin";
    constexpr const char* kUrl = ".thumbs/print-300x300.png";
    struct Row {
        const char* name;
        bool fetched;
        const char *path, *url;
        size_t new_size;
        bool retry, local_copies, carried;
    };
    const Row rows[] = {
        {"unchanged", true, kPath, "", 1024, false, true, true},
        {"unchanged, on activation", true, kPath, "", 1024, true, true, true},
        {"re-sliced", true, kPath, "", 2048, false, true, false},
        {"never fetched", false, kPath, "", 1024, false, true, false},
        {"no thumbnail, polling", true, "", "", 1024, false, true, true},
        {"no thumbnail, on activation", true, "", "", 1024, true, true, false},
        {"card download failed, on activation", true, "", kUrl, 1024, true, true, false},
        {"card download failed, polling", true, "", kUrl, 1024, false, true, true},
        // Without local copies (ESP32) the URL is the thumbnail.
        {"URL only, no local copies", true, "", kUrl, 1024, true, false, true},
        {"neither, no local copies", true, "", "", 1024, true, false, false},
        {"URL only, re-sliced", true, "", kUrl, 2048, true, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrintFileData old = make_cached_entry("print.gcode", 1024, row.path);
        old.metadata_fetched = row.fetched;
        old.original_thumbnail_url = row.url;
        CHECK(should_carry_forward_print_file_metadata(old, row.new_size, row.retry,
                                                       row.local_copies) == row.carried);
    }
}

TEST_CASE("Activation keeps a URL-only entry's state through the merge without local copies",
          "[print_select][merge][retry]") {
    std::vector<PrintFileData> previous(1);
    previous[0] = make_cached_entry("print.gcode", 1024, "");
    previous[0].original_thumbnail_url = ".thumbs/print-300x300.png";
    previous[0].modified_timestamp = 77;

    std::vector<PrintFileData> fresh(1);
    fresh[0].filename = "print.gcode";
    fresh[0].file_size_bytes = 1024;
    fresh[0].modified_timestamp = 77;

    helix::carry_forward_print_file_metadata(fresh, previous, /*retry=*/true,
                                             /*keeps_local_copies=*/false);
    CHECK(fresh[0].metadata_fetched);
    CHECK(fresh[0].original_thumbnail_url == ".thumbs/print-300x300.png");
}

namespace {

PrintFileData make_file(const std::string& name) {
    PrintFileData f;
    f.filename = name;
    f.is_dir = false;
    return f;
}

PrintFileData make_dir(const std::string& name) {
    PrintFileData f;
    f.filename = name;
    f.is_dir = true;
    return f;
}

} // namespace

// The listing arrives sorted folders first, then newest first.
TEST_CASE("the file cap drops the oldest files and never a folder", "[print_select][cap]") {
    struct Row {
        const char* name;
        std::vector<PrintFileData> files;
        size_t cap;
        std::vector<std::string> kept;
    };
    const Row rows[] = {
        {"at the limit", {make_file("a"), make_file("b")}, 2, {"a", "b"}},
        {"over it", {make_file("new"), make_file("mid"), make_file("old")}, 2, {"new", "mid"}},
        {"folders past the cap",
         {make_dir(".."), make_dir("sub"), make_file("new"), make_file("old")},
         1,
         {"..", "sub", "new"}},
        {"cap of zero", {make_dir(".."), make_file("a"), make_file("b")}, 0, {".."}},
        {"only folders", {make_dir(".."), make_dir("a")}, 0, {"..", "a"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        std::vector<PrintFileData> files = row.files;
        CHECK(cap_print_file_list_to_newest(files, row.cap) ==
              (row.kept.size() < row.files.size()));
        std::vector<std::string> names;
        for (const auto& f : files) {
            names.push_back(f.filename);
        }
        CHECK(names == row.kept);
    }
}

namespace {
std::vector<PrintFileData> listing(const std::vector<std::string>& names) {
    std::vector<PrintFileData> files;
    for (const auto& n : names) {
        PrintFileData f;
        f.filename = n;
        f.file_size_bytes = 1024;
        f.modified_timestamp = 1000;
        files.push_back(f);
    }
    return files;
}

std::vector<std::pair<std::string, time_t>> snapshot(const std::vector<PrintFileData>& files) {
    std::vector<std::pair<std::string, time_t>> s;
    for (const auto& f : files)
        s.emplace_back(f.filename, f.modified_timestamp);
    return s;
}
} // namespace

TEST_CASE("A name listed twice never yields a blank entry, poll after poll",
          "[print_select][merge]") {
    const std::vector<std::string> names = {"a.gcode", "b.gcode", "a.gcode", "a.gcode"};
    std::vector<PrintFileData> current = listing(names);
    for (auto& f : current) {
        f.metadata_fetched = true;
        f.thumbnail_path = "/thumbs/" + f.filename + ".bin";
    }

    for (int poll = 0; poll < 3; poll++) {
        CAPTURE(poll);
        const auto before = snapshot(current);
        std::vector<PrintFileData> fresh = listing(names);
        helix::carry_forward_print_file_metadata(fresh, current, false, true);
        current = std::move(fresh);

        for (size_t i = 0; i < names.size(); i++) {
            CAPTURE(i);
            CHECK(current[i].filename == names[i]);
        }
        // The panel's change check compares exactly this, so a repeat poll of an
        // unchanged listing must not look changed.
        CHECK(snapshot(current) == before);
        // The first of each name keeps its cache; a repeat fetches fresh.
        CHECK(current[0].thumbnail_path == "/thumbs/a.gcode.bin");
        CHECK(current[1].thumbnail_path == "/thumbs/b.gcode.bin");
        for (auto& f : current) {
            f.metadata_fetched = true;
            f.thumbnail_path = "/thumbs/" + f.filename + ".bin";
        }
    }
}
