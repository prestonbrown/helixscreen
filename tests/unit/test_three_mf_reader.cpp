// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/archive_transfers.h"
#include "../test_helpers/stored_zip.h"
#include "moonraker_client_mock.h"
#include "three_mf_conversions.h"
#include "three_mf_reader.h"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::three_mf::ArchiveSummary;
using helix::three_mf::converted_archives;
using helix::three_mf::ListedFile;
using helix::three_mf::parse_conversions;
using helix::three_mf::ThreeMfReader;
using helix::zip::ZipError;

namespace {

std::string fixture_dir() {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    return pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/three_mf/"
                                    : "tests/fixtures/three_mf/";
}

std::string disk_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string fixture(const char* name) {
    std::string bytes = disk_text(fixture_dir() + name);
    REQUIRE(!bytes.empty());
    return bytes;
}

/// A scratch path removed when the test ends.
struct TempFile {
    std::string path;
    explicit TempFile(const char* stem) {
        path = "/tmp/helix_three_mf_test_" + std::to_string(::getpid()) + "_" + stem;
    }
    ~TempFile() {
        std::remove(path.c_str());
    }
};

void write_file(const std::string& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary);
    out << bytes;
}

struct ReaderFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    ArchiveTransfers transfers{client, ""};
    ThreeMfReader reader{transfers};

    struct Result {
        bool done = false;
        bool ok = false;
        ArchiveSummary summary;
        std::string error;
    };

    Result summarise(const std::string& path, double modified = 1.0) {
        Result r;
        const uint64_t size = read_size(path);
        reader.read_summary(
            path, size, modified,
            [&r](const ArchiveSummary& s) {
                r.done = true;
                r.ok = true;
                r.summary = s;
            },
            [&r](const std::string& e) {
                r.done = true;
                r.error = e;
            });
        REQUIRE(r.done);
        return r;
    }

    std::map<std::string, uint64_t> sizes;
    void put(const std::string& path, std::string bytes) {
        sizes[path] = bytes.size();
        transfers.put(path, std::move(bytes));
    }
    uint64_t read_size(const std::string& path) {
        return sizes.count(path) ? sizes[path] : 0;
    }
};

const char* const kPointerSettings = R"(<config>
  <plate>
    <metadata key="plater_id" value="1"/>
    <metadata key="plater_name" value="Brackets"/>
    <metadata key="gcode_file" value="Metadata/brackets.gcode"/>
  </plate>
  <plate>
    <metadata key="plater_id" value="2"/>
    <metadata key="gcode_file" value="Metadata/missing.gcode"/>
  </plate>
</config>)";

/// Two plates: plate 1's G-code under a name model_settings points at, plate 2
/// under its plate_<N> name with a pointer to an entry that is not there.
std::string pointer_archive() {
    return helix::test::stored_zip({
        {"Metadata/brackets.gcode", "; plate one\nG28\n"},
        {"Metadata/plate_1.gcode", "; a stale plate one\n"},
        {"Metadata/plate_2.gcode", "; plate two\nG28\n"},
        {"Metadata/model_settings.config", kPointerSettings},
    });
}

nlohmann::json one(const char* state) {
    return {{"source", "dir/X.gcode.3mf"},
            {"source_mtime", 1760000000.5},
            {"source_size", 2139171},
            {"plate", 9},
            {"plate_md5", "09c7"},
            {"output", "dir/X.gcode"},
            {"output_md5", "09c7"},
            {"state", state},
            {"error", ""}};
}

std::vector<ListedFile> listing() {
    return {{"dir/X.gcode.3mf", 2139171, 1760000000.5}, {"dir/X.gcode", 8117702, 1760000100.0}};
}

} // namespace

TEST_CASE_METHOD(ReaderFixture, "a summary carries each sliced plate and reads only what it needs",
                 "[three_mf][reader]") {
    struct Row {
        const char* file;
        std::vector<std::pair<int, double>> plates; ///< index, prediction_s
        int ranges;
    };
    const Row row = GENERATE(
        // Smaller than one tail read, so slice_info came with it.
        Row{"single_plate.gcode.3mf", {{9, 5238}}, 1},
        // The tail, then slice_info's own span.
        Row{"far_info.gcode.3mf", {{9, 5238}}, 2},
        // The tail, the whole central directory, then slice_info ahead of it.
        Row{"wide_cd.gcode.3mf", {{9, 5238}}, 3},
        Row{"multi_plate.gcode.3mf", {{2, 5238}, {5, 1800}}, -1}, Row{"project.3mf", {}, -1});
    CAPTURE(row.file);
    put(row.file, fixture(row.file));
    const auto r = summarise(row.file);
    REQUIRE(r.ok);
    REQUIRE(r.summary.plates.size() == row.plates.size());
    for (size_t i = 0; i < row.plates.size(); ++i) {
        CHECK(r.summary.plates[i].index == row.plates[i].first);
        CHECK(r.summary.plates[i].has_info);
        CHECK(r.summary.plates[i].info.prediction_s == Catch::Approx(row.plates[i].second));
    }
    if (row.ranges > 0) {
        CHECK(transfers.ranges == row.ranges);
    }
    if (row.ranges == 2) {
        CHECK(transfers.range_bytes < 64 * 1024 + 4096); // nowhere near the 111KB archive
    }
    if (row.ranges == 1) {
        const auto& plate = r.summary.plates[0];
        CHECK(plate.info.weight_g == Catch::Approx(23.73));
        REQUIRE(plate.info.filaments.size() == 1);
        CHECK(plate.info.filaments[0].type == "ABS");
        REQUIRE(plate.thumb);
        CHECK(plate.thumb->name == "Metadata/plate_9.png");
        REQUIRE(plate.thumb_small);
    }
    if (row.plates.size() == 2) {
        REQUIRE(r.summary.plates[1].info.filaments.size() == 2);
        CHECK(r.summary.plates[1].info.filaments[1].type == "PLA");
    }
}

TEST_CASE_METHOD(ReaderFixture, "a summary is kept until the file's size or time changes",
                 "[three_mf][reader]") {
    put("a.gcode.3mf", fixture("single_plate.gcode.3mf"));
    REQUIRE(summarise("a.gcode.3mf", 1700000000.25).ok);
    REQUIRE(transfers.ranges == 1);
    REQUIRE(summarise("a.gcode.3mf", 1700000000.25).ok);
    CHECK(transfers.ranges == 1);
    // A fraction of a second is a different file.
    REQUIRE(summarise("a.gcode.3mf", 1700000000.75).ok);
    CHECK(transfers.ranges == 2);
    reader.clear_cache();
    REQUIRE(summarise("a.gcode.3mf", 1700000000.75).ok);
    CHECK(transfers.ranges == 3);
}

TEST_CASE_METHOD(ReaderFixture, "a file that is not a zip, or that fails to read, is an error",
                 "[three_mf][reader]") {
    put("bad.gcode.3mf", std::string(5000, 'G'));
    auto r = summarise("bad.gcode.3mf");
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("not a zip") != std::string::npos);

    put("a.gcode.3mf", fixture("single_plate.gcode.3mf"));
    transfers.fail_ranges = true;
    r = summarise("a.gcode.3mf");
    CHECK_FALSE(r.ok);

    // A listing size larger than the file: the tail comes back short.
    transfers.fail_ranges = false;
    sizes["a.gcode.3mf"] += 10;
    r = summarise("a.gcode.3mf");
    CHECK_FALSE(r.ok);
}

TEST_CASE_METHOD(ReaderFixture, "a summary without the size reads a suffix and keeps nothing",
                 "[three_mf][reader]") {
    for (const char* name : {"single_plate.gcode.3mf", "far_info.gcode.3mf", "wide_cd.gcode.3mf"}) {
        CAPTURE(name);
        transfers.put(name, fixture(name)); // listed with no size
        Result r;
        reader.read_summary(
            name, 0, 0.0,
            [&r](const ArchiveSummary& s) {
                r.ok = true;
                r.summary = s;
            },
            [&r](const std::string& e) { r.error = e; });
        INFO(r.error);
        REQUIRE(r.ok);
        REQUIRE(r.summary.plates.size() == 1);
        CHECK(r.summary.plates[0].index == 9);
        CHECK(r.summary.plates[0].info.prediction_s == Catch::Approx(5238));
    }
    const int tails = transfers.tails;
    reader.read_summary(
        "single_plate.gcode.3mf", 0, 0.0, [](const ArchiveSummary&) {}, [](const std::string&) {});
    CHECK(transfers.tails == tails + 1);
}

TEST_CASE("extract_plate writes the plate's G-code from a local archive",
          "[three_mf][reader][extract]") {
    TempFile zip("in.gcode.3mf");
    TempFile out("out.gcode");
    write_file(zip.path, fixture("multi_plate.gcode.3mf"));

    CHECK(ThreeMfReader::extract_plate(zip.path, 5, out.path) == ZipError::None);
    const std::string got = disk_text(out.path);
    std::string want = disk_text(fixture_dir() + "src/plate.gcode");
    const auto at = want.find("total layer number: 200");
    REQUIRE(at != std::string::npos);
    want.replace(at, 23, "total layer number: 90");
    CHECK(got == want);

    SECTION("a plate the archive does not hold") {
        CHECK(ThreeMfReader::extract_plate(zip.path, 3, out.path) == ZipError::Missing);
        CHECK(disk_text(out.path).empty());
    }
    SECTION("a .md5 that names other bytes") {
        write_file(zip.path, fixture("bad_md5.gcode.3mf"));
        CHECK(ThreeMfReader::extract_plate(zip.path, 9, out.path) == ZipError::Md5);
        CHECK(disk_text(out.path).empty());
    }
    SECTION("the matching .md5 passes, upper-case hex and all") {
        write_file(zip.path, fixture("single_plate.gcode.3mf"));
        CHECK(ThreeMfReader::extract_plate(zip.path, 9, out.path) == ZipError::None);
        CHECK(disk_text(out.path) == disk_text(fixture_dir() + "src/plate.gcode"));
    }
    SECTION("a corrupt deflate stream fails the CRC or the inflate") {
        std::string bytes = fixture("single_plate.gcode.3mf");
        // The G-code's local header name: the first "plate_9.gcode" not
        // followed by ".md5". Its compressed data follows it.
        const std::string name = "Metadata/plate_9.gcode";
        size_t pos = bytes.find(name);
        while (pos != std::string::npos && bytes[pos + name.size()] == '.') {
            pos = bytes.find(name, pos + 1);
        }
        REQUIRE(pos != std::string::npos);
        for (size_t i = 0; i < 32; ++i) {
            bytes[pos + 400 + i] ^= 0x5A;
        }
        write_file(zip.path, bytes);
        const ZipError err = ThreeMfReader::extract_plate(zip.path, 9, out.path);
        CHECK((err == ZipError::Crc || err == ZipError::Inflate));
        CHECK(disk_text(out.path).empty());
    }
    SECTION("a missing archive") {
        CHECK(ThreeMfReader::extract_plate(zip.path + ".absent", 9, out.path) == ZipError::Io);
    }
}

TEST_CASE("entry_payload copies a stored entry and inflates a deflated one", "[three_mf][reader]") {
    const std::string zip = fixture("single_plate.gcode.3mf");
    std::vector<helix::zip::ZipEntry> entries;
    ZipError err = ZipError::None;
    REQUIRE(helix::zip::parse_central_directory(reinterpret_cast<const uint8_t*>(zip.data()),
                                                zip.size(), zip.size(), entries, err));
    auto from = [&zip](const helix::zip::ZipEntry& e) {
        return zip.substr(static_cast<size_t>(e.lh_offset),
                          static_cast<size_t>(helix::zip::entry_read_span(e)));
    };
    const auto* png = helix::three_mf::find_archive_entry(entries, "Metadata/plate_9.png");
    const auto* info = helix::three_mf::find_archive_entry(entries, "Metadata/slice_info.config");
    REQUIRE(png);
    REQUIRE(info);
    REQUIRE(png->method == 0);
    REQUIRE(info->method == 8); // a deflated entry, the way a deflated render arrives

    std::string out;
    CHECK(helix::three_mf::entry_payload(from(*png), *png, 1 << 20, out, err));
    CHECK(out == disk_text(fixture_dir() + "src/plate_small.png"));
    CHECK(helix::three_mf::entry_payload(from(*info), *info, 1 << 20, out, err));
    CHECK(out == disk_text(fixture_dir() + "src/slice_info.config"));
    // Larger than the caller can hold inflated: refused before it inflates.
    CHECK_FALSE(helix::three_mf::entry_payload(from(*info), *info, 100, out, err));
}

TEST_CASE_METHOD(ReaderFixture, "read_entry refuses an entry too large to hold without reading it",
                 "[three_mf][reader]") {
    put("a.gcode.3mf", fixture("single_plate.gcode.3mf"));
    helix::zip::ZipEntry huge;
    huge.name = "Metadata/plate_9.png";
    huge.csize = helix::three_mf::kMaxEntryBytes + 1;
    huge.usize = 10;
    std::string error;
    ThreeMfReader::read_entry(
        transfers, "a.gcode.3mf", huge, [](const std::string&) {},
        [&error](const std::string& e) { error = e; });
    CHECK_FALSE(error.empty());
    CHECK(transfers.ranges == 0);
}

TEST_CASE_METHOD(ReaderFixture, "a cancelled summary answers nothing",
                 "[three_mf][reader][cancel]") {
    put("f.gcode.3mf", fixture("far_info.gcode.3mf"));
    struct Row {
        int held; ///< 0: cancelled before; 1: the tail read; 2: the slice_info read
        bool fail;
    };
    const Row row =
        GENERATE(Row{0, false}, Row{1, false}, Row{1, true}, Row{2, false}, Row{2, true});
    CAPTURE(row.held, row.fail);
    auto cancelled = std::make_shared<std::atomic<bool>>(row.held == 0);
    transfers.hold_from = row.held;
    bool answered = false;
    const auto read = [&](uint64_t size) {
        reader.read_summary(
            "f.gcode.3mf", size, 3.0, [&answered](const ArchiveSummary&) { answered = true; },
            [&answered](const std::string&) { answered = true; }, cancelled);
    };
    read(sizes["f.gcode.3mf"]);
    if (row.held == 0) {
        read(0); // no listed size asks for nothing either
        CHECK(transfers.ranges == 0);
        CHECK(transfers.tails == 0);
    } else {
        REQUIRE(transfers.held.size() == 1);
        cancelled->store(true);
        transfers.release_held(row.fail);
    }
    CHECK_FALSE(answered);

    // Nothing was kept for the file: the next read reads it, slice_info and all.
    transfers.hold_from = 0;
    const auto r = summarise("f.gcode.3mf", 3.0);
    REQUIRE(r.ok);
    REQUIRE(r.summary.plates.size() == 1);
    CHECK(r.summary.plates[0].has_info);
    CHECK(transfers.ranges == row.held + 2);
}

TEST_CASE_METHOD(ReaderFixture, "a slice_info read that fails answers the plates and keeps nothing",
                 "[three_mf][reader]") {
    put("f.gcode.3mf", fixture("far_info.gcode.3mf"));
    transfers.fail_from = 2;
    auto r = summarise("f.gcode.3mf", 3.0);
    REQUIRE(r.ok);
    REQUIRE(r.summary.plates.size() == 1);
    CHECK_FALSE(r.summary.plates[0].has_info);

    transfers.fail_from = 0;
    r = summarise("f.gcode.3mf", 3.0);
    REQUIRE(r.ok);
    CHECK(r.summary.plates[0].has_info);
    CHECK(transfers.ranges == 4);
}

// model_settings.config through the reader

TEST_CASE_METHOD(ReaderFixture,
                 "a model_settings read that fails answers named plates, keeps nothing",
                 "[three_mf][reader][model_settings]") {
    // Padding ahead of the tail puts model_settings outside it.
    std::string padding(helix::zip::kZipTailReadBytes + 4096, 'x');
    put("far.gcode.3mf", helix::test::stored_zip({
                             {"Metadata/model_settings.config", kPointerSettings},
                             {"Metadata/pad.bin", padding},
                             {"Metadata/brackets.gcode", "; plate one\n"},
                             {"Metadata/plate_1.gcode", "; a stale plate one\n"},
                         }));
    transfers.fail_from = 2;
    const auto r = summarise("far.gcode.3mf");
    REQUIRE(r.ok);
    REQUIRE(r.summary.plates.size() == 1);
    CHECK(r.summary.plates[0].gcode->name == "Metadata/plate_1.gcode");
    // Not kept: the next read asks again.
    transfers.fail_from = 0;
    const auto again = summarise("far.gcode.3mf");
    REQUIRE(again.summary.plates.size() == 1);
    CHECK(again.summary.plates[0].gcode->name == "Metadata/brackets.gcode");
    CHECK(again.summary.plates[0].name == "Brackets");
}

TEST_CASE("extract_plate writes the G-code model_settings points at",
          "[three_mf][reader][extract][model_settings]") {
    TempFile zip("ptr.gcode.3mf");
    TempFile out("ptr.gcode");
    write_file(zip.path, pointer_archive());
    CHECK(ThreeMfReader::extract_plate(zip.path, 1, out.path) == ZipError::None);
    CHECK(disk_text(out.path) == "; plate one\nG28\n");
    CHECK(ThreeMfReader::extract_plate(zip.path, 2, out.path) == ZipError::None);
    CHECK(disk_text(out.path) == "; plate two\nG28\n");
}

TEST_CASE("an archive hides only behind a finished conversion of exactly itself",
          "[three_mf][conversions]") {
    const auto done = parse_conversions({{"conversions", {one("done")}}});
    REQUIRE(done.size() == 1);
    CHECK(converted_archives(done, listing()) == std::set<std::string>{"dir/X.gcode.3mf"});

    SECTION("pending or failed") {
        CHECK(converted_archives(parse_conversions({{"conversions", {one("pending")}}}), listing())
                  .empty());
        CHECK(converted_archives(parse_conversions({{"conversions", {one("failed")}}}), listing())
                  .empty());
    }
    SECTION("the archive was replaced since: another size") {
        auto files = listing();
        files[0].size += 1;
        CHECK(converted_archives(done, files).empty());
    }
    SECTION("the archive was replaced since: another time") {
        auto files = listing();
        files[0].modified += 2.0;
        CHECK(converted_archives(done, files).empty());
    }
    SECTION("a converter rounding the time to the hundredth still matches") {
        auto files = listing();
        files[0].modified += 0.004;
        CHECK(converted_archives(done, files).size() == 1);
    }
    SECTION("the output is gone") {
        auto files = listing();
        files.pop_back();
        CHECK(converted_archives(done, files).empty());
    }
    SECTION("the archive is not in this listing") {
        CHECK(converted_archives(done, {{"dir/X.gcode", 1, 1}}).empty());
    }
    SECTION("no converter answered") {
        CHECK(converted_archives({}, listing()).empty());
    }
}

TEST_CASE("an archive with several plates hides only when every plate is converted",
          "[three_mf][conversions]") {
    auto plate = [](int n, const char* state, const char* output) {
        nlohmann::json e = one(state);
        e["plate"] = n;
        e["output"] = output;
        return e;
    };
    auto files = listing();
    files.push_back({"dir/X_plate5.gcode", 10, 1760000200.0});
    const auto both_done = parse_conversions(
        {{"conversions",
          {plate(2, "done", "dir/X.gcode"), plate(5, "done", "dir/X_plate5.gcode")}}});
    CHECK(converted_archives(both_done, files).size() == 1);

    const auto one_pending = parse_conversions(
        {{"conversions",
          {plate(2, "done", "dir/X.gcode"), plate(5, "pending", "dir/X_plate5.gcode")}}});
    CHECK(converted_archives(one_pending, files).empty());
    // The finished plate still prints from its output; the pending one does not.
    const auto outputs = helix::three_mf::current_outputs(one_pending, files, "dir/X.gcode.3mf");
    CHECK(outputs == std::map<int, std::string>{{2, "dir/X.gcode"}});
    CHECK(helix::three_mf::current_outputs(one_pending, files, "dir/Other.gcode.3mf").empty());

    // A project with nothing sliced: one failed entry, plate 0, no output.
    const auto project = parse_conversions({{"conversions", {plate(0, "failed", "")}}});
    CHECK(converted_archives(project, files).empty());
    CHECK(helix::three_mf::current_outputs(project, files, "dir/X.gcode.3mf").empty());
}
