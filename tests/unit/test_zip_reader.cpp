// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "crc32.h"
#include "three_mf.h"
#include "three_mf_reader.h"
#include "tinfl_inflate.h"
#include "try_reserve.h"
#include "zip_reader.h"

#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::RawInflate;
using helix::three_mf::extracted_gcode_name;
using helix::three_mf::parse_slice_info;
using helix::three_mf::sliced_plates;
using helix::three_mf::SliceInfo;
using helix::zip::entry_bytes;
using helix::zip::entry_data_offset;
using helix::zip::inflate_entry_to_string;
using helix::zip::parse_central_directory;
using helix::zip::ZipEntry;
using helix::zip::ZipEntryInflater;
using helix::zip::ZipError;

namespace {

std::string fixture_dir() {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    return pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/three_mf/"
                                    : "tests/fixtures/three_mf/";
}

std::vector<uint8_t> read_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<uint8_t> archive(const char* name) {
    auto bytes = read_bytes(fixture_dir() + name);
    REQUIRE(!bytes.empty());
    return bytes;
}

std::string src_text(const char* name) {
    auto bytes = read_bytes(fixture_dir() + "src/" + name);
    REQUIRE(!bytes.empty());
    return {bytes.begin(), bytes.end()};
}

/// Parses the central directory from the last @p tail bytes of @p zip.
std::vector<ZipEntry> entries_of(const std::vector<uint8_t>& zip, size_t tail = SIZE_MAX) {
    tail = std::min(tail, zip.size());
    std::vector<ZipEntry> entries;
    ZipError err = ZipError::None;
    REQUIRE(
        parse_central_directory(zip.data() + zip.size() - tail, tail, zip.size(), entries, err));
    REQUIRE(err == ZipError::None);
    return entries;
}

const ZipEntry& entry_named(const std::vector<ZipEntry>& entries, const char* name) {
    const ZipEntry* e = helix::three_mf::find_archive_entry(entries, name);
    REQUIRE(e != nullptr);
    return *e;
}

/// Inflates @p entry from the whole archive in @p chunk-byte feeds.
std::string inflate(const std::vector<uint8_t>& zip, const ZipEntry& entry, size_t chunk,
                    ZipError& err) {
    const auto data =
        entry_data_offset(zip.data() + entry.lh_offset, zip.size() - entry.lh_offset, entry);
    REQUIRE(data.has_value());
    std::string out;
    auto sink = [&out](const uint8_t* p, size_t n) {
        out.append(reinterpret_cast<const char*>(p), n);
        return true;
    };
    ZipEntryInflater<RawInflate> inflater(entry);
    for (uint64_t at = 0; at < entry.csize; at += chunk) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(chunk, entry.csize - at));
        if (!inflater.feed(zip.data() + *data + at, n, sink)) {
            break;
        }
    }
    inflater.finish(err);
    return out;
}

} // namespace

TEST_CASE("a tail read that misses part of the central directory says how much it needs", "[zip]") {
    const auto zip = archive("single_plate.gcode.3mf");
    std::vector<ZipEntry> entries;
    ZipError err = ZipError::None;
    uint64_t needed = 0;
    // 100 bytes holds the end record and only the last central record or two.
    REQUIRE_FALSE(parse_central_directory(zip.data() + zip.size() - 100, 100, zip.size(), entries,
                                          err, &needed));
    CHECK(err == ZipError::Truncated);
    CHECK(entries.empty());
    REQUIRE(needed > 100);
    REQUIRE(needed <= zip.size());

    const auto retried = entries_of(zip, static_cast<size_t>(needed));
    CHECK(retried.size() == 7);
}

TEST_CASE("a deflated entry inflates to the original whatever the feed size", "[zip]") {
    const auto zip = archive("single_plate.gcode.3mf");
    const auto entries = entries_of(zip);
    const ZipEntry& gcode = entry_named(entries, "Metadata/plate_9.gcode");
    const std::string want = src_text("plate.gcode");
    for (size_t chunk : {size_t{1}, size_t{7}, size_t{4096}, size_t{1} << 20}) {
        CAPTURE(chunk);
        ZipError err = ZipError::Inflate;
        const std::string got = inflate(zip, gcode, chunk, err);
        CHECK(err == ZipError::None);
        CHECK(got == want);
    }
}

TEST_CASE("inflate_entry_to_string reads a small entry and fails cleanly when it cannot", "[zip]") {
    const auto zip = archive("single_plate.gcode.3mf");
    const auto entries = entries_of(zip);
    const ZipEntry& info = entry_named(entries, helix::three_mf::kSliceInfoEntry);
    ZipError err = ZipError::Inflate;
    const auto bytes =
        entry_bytes(zip.data() + info.lh_offset, zip.size() - info.lh_offset, info, err);
    REQUIRE(err == ZipError::None);

    std::string xml;
    REQUIRE(inflate_entry_to_string<RawInflate>(info, bytes, 64 * 1024, xml, err));
    CHECK(xml == src_text("slice_info.config"));

    CHECK_FALSE(inflate_entry_to_string<RawInflate>(info, bytes, 100, xml, err));
    CHECK(err == ZipError::Truncated);
    CHECK(xml.empty());

    // A fresh string: one with room already asks for no allocation.
    std::string unreserved;
    helix::try_reserve_fails_for_test() = true;
    const bool ok = inflate_entry_to_string<RawInflate>(info, bytes, 64 * 1024, unreserved, err);
    helix::try_reserve_fails_for_test() = false;
    CHECK_FALSE(ok);
    CHECK(err == ZipError::Inflate);
}

TEST_CASE("extracted_gcode_name names one plate's G-code beside its archive", "[three_mf]") {
    CHECK(extracted_gcode_name("X.gcode.3mf", 9, false) == "X.gcode");
    CHECK(extracted_gcode_name("dir/X.gcode.3mf", 9, true) == "dir/X_plate9.gcode");
    CHECK(extracted_gcode_name("Benchy.3mf", 1, false) == "Benchy.gcode");
    CHECK(extracted_gcode_name("Benchy.3MF", 2, true) == "Benchy_plate2.gcode");
    CHECK(extracted_gcode_name("a.b/Part.gcode.3mf", 12, true) == "a.b/Part_plate12.gcode");
}

TEST_CASE("parse_slice_info ignores slot and plate numbers no print can have", "[three_mf]") {
    const std::string xml = "<config><plate>\n"
                            "<metadata key=\"index\" value=\"3\"/>\n"
                            "<filament id=\"1e9\" type=\"HUGE\"/>\n"
                            "<filament id=\"-5\" type=\"NEG\"/>\n"
                            "<filament id=\"2.5\" type=\"FRAC\"/>\n"
                            "<filament id=\"nan\" type=\"NAN\"/>\n"
                            "<filament id=\"2\" type=\"PLA\"/>\n"
                            "</plate><plate><metadata key=\"index\" value=\"1e12\"/></plate>"
                            "</config>";
    SliceInfo info;
    REQUIRE(parse_slice_info(xml, 3, info));
    REQUIRE(info.filaments.size() == 1);
    CHECK(info.filaments[0].id == 2);
    // A plate number that large names no plate at all.
    CHECK_FALSE(parse_slice_info(xml, 0, info));

    helix::three_mf::PlateSummary plate;
    plate.index = 3;
    plate.info = info;
    const auto meta = helix::three_mf::plate_file_metadata(plate);
    CHECK(meta.filament_colors.size() == 2); // slots 1-2, never a billion
    CHECK(helix::three_mf::plate_of_gcode_entry("Metadata/plate_99999999999.gcode") == 0);
}

// model_settings.config: plate names and the entries each plate points at

namespace {

using helix::three_mf::parse_model_settings;
using helix::three_mf::PlateSettings;

/// Central records named @p names, enough for sliced_plates() to look up.
std::vector<ZipEntry> named_entries(std::initializer_list<const char*> names) {
    std::vector<ZipEntry> entries;
    for (const char* n : names) {
        ZipEntry e;
        e.name = n;
        entries.push_back(e);
    }
    return entries;
}

PlateSettings plate_settings(int plate, std::string gcode, std::string thumb = {},
                             std::string name = {}) {
    PlateSettings s;
    s.plate = plate;
    s.gcode_file = std::move(gcode);
    s.thumbnail_file = std::move(thumb);
    s.name = std::move(name);
    return s;
}

} // namespace

TEST_CASE("parse_model_settings reads each plate's number, name and entries",
          "[three_mf][model_settings]") {
    const std::string xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<config>
  <object id="2"><metadata key="name" value="not a plate"/></object>
  <plate>
    <metadata key="plater_id" value="2"/>
    <metadata key="plater_name" value="  Brackets &amp; Clips "/>
    <metadata key="filament_maps" value="1 1 2 2"/>
    <metadata key="gcode_file" value="Metadata/plate_2.gcode"/>
    <metadata key="thumbnail_file" value="Metadata/plate_2.png"/>
  </plate>
  <plate>
    <metadata key="plater_id" value="1"/>
    <metadata key="plater_name" value=""/>
    <metadata key="gcode_file" value=""/>
  </plate>
  <plate>
    <metadata key="plater_name" value="no number"/>
  </plate>
</config>)";
    const auto plates = parse_model_settings(xml);
    REQUIRE(plates.size() == 2);
    CHECK(plates[0].plate == 2);
    CHECK(plates[0].name == "Brackets & Clips");
    CHECK(plates[0].gcode_file == "Metadata/plate_2.gcode");
    CHECK(plates[0].thumbnail_file == "Metadata/plate_2.png");
    CHECK(plates[1].plate == 1);
    CHECK(plates[1].name.empty());
    CHECK(plates[1].gcode_file.empty());
}

TEST_CASE("sliced_plates resolves each plate's entries from its pointers, else its number",
          "[three_mf][model_settings]") {
    struct Plate {
        int index;
        const char *gcode, *md5, *thumb, *name; // "" for none
    };
    struct Row {
        const char* name;
        std::vector<ZipEntry> entries;
        std::vector<PlateSettings> settings;
        std::vector<Plate> plates;
    };
    const auto one_plate = named_entries(
        {"Metadata/plate_1.gcode", "Metadata/plate_1.gcode.md5", "Metadata/plate_1.png"});
    const Row rows[] = {
        {"pointers followed, the checksum beside the pointed G-code",
         named_entries({"Metadata/plate_1.gcode", "Metadata/plate_1.gcode.md5",
                        "Metadata/first.gcode", "Metadata/first.gcode.md5", "Metadata/render_1.png",
                        "Metadata/plate_1.png"}),
         {plate_settings(1, "Metadata/first.gcode", "/Metadata/render_1.png", "Benchy")},
         {{1, "Metadata/first.gcode", "Metadata/first.gcode.md5", "Metadata/render_1.png",
           "Benchy"}}},
        {"pointed-at entries missing, the name still applies",
         one_plate,
         {plate_settings(1, "Metadata/gone.gcode", "Metadata/gone.png", "Named")},
         {{1, "Metadata/plate_1.gcode", "Metadata/plate_1.gcode.md5", "Metadata/plate_1.png",
           "Named"}}},
        {"no model_settings",
         one_plate,
         {},
         {{1, "Metadata/plate_1.gcode", "Metadata/plate_1.gcode.md5", "Metadata/plate_1.png", ""}}},
        {"pointed G-code with no checksum of its own",
         named_entries(
             {"Metadata/plate_1.gcode", "Metadata/plate_1.gcode.md5", "Metadata/other.gcode"}),
         {plate_settings(1, "Metadata/other.gcode")},
         {{1, "Metadata/other.gcode", "", "", ""}}},
        {"out of order, plate 4 printing plate_2's entry, plate 5 unlisted",
         named_entries({"Metadata/plate_1.gcode", "Metadata/plate_2.gcode",
                        "Metadata/plate_3.gcode", "Metadata/plate_5.gcode"}),
         {plate_settings(3, "Metadata/plate_3.gcode"), plate_settings(4, "Metadata/plate_2.gcode"),
          plate_settings(1, "Metadata/plate_1.gcode")},
         {{1, "Metadata/plate_1.gcode", "", "", ""},
          {3, "Metadata/plate_3.gcode", "", "", ""},
          {4, "Metadata/plate_2.gcode", "", "", ""},
          {5, "Metadata/plate_5.gcode", "", "", ""}}},
    };
    auto name_of = [](const ZipEntry* e) { return e ? e->name : std::string(); };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto plates = sliced_plates(row.entries, row.settings);
        REQUIRE(plates.size() == row.plates.size());
        for (size_t i = 0; i < plates.size(); ++i) {
            CAPTURE(i);
            CHECK(plates[i].index == row.plates[i].index);
            CHECK(name_of(plates[i].gcode) == row.plates[i].gcode);
            CHECK(name_of(plates[i].md5) == row.plates[i].md5);
            CHECK(name_of(plates[i].thumb) == row.plates[i].thumb);
            CHECK(plates[i].name == row.plates[i].name);
        }
    }
}
