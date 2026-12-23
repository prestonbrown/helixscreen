// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_data_source.h"
#include "test_helpers/unique_temp_dir.h"

#include <fstream>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

namespace {

// Helper to create a temp file with content
class TempFile {
  public:
    explicit TempFile(const std::string& content) {
        path_ = helix::test::unique_temp_file("test_datasource", "gcode");
        std::ofstream file(path_);
        file << content;
    }

    ~TempFile() {
        std::remove(path_.c_str());
    }

    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

const std::string kSampleGcode = R"(; Sample G-code
G28 ; Home
G1 Z10 F1000
G1 X50 Y50 F3000
G1 Z0.2
G1 X100 Y50 E10 F1500
G1 X100 Y100 E20
G1 X50 Y100 E30
G1 X50 Y50 E40
)";

} // namespace

TEST_CASE("FileDataSource reads a file whole, by range and by line, and moves",
          "[gcode][datasource]") {
    TempFile temp(kSampleGcode);
    FileDataSource source(temp.path());
    REQUIRE(source.is_valid());
    CHECK(source.file_size() == kSampleGcode.size());
    CHECK(source.source_name() == temp.path());
    CHECK(source.filepath() == temp.path());
    CHECK(source.supports_range_requests());

    const auto text = [](const std::vector<char>& d) { return std::string(d.begin(), d.end()); };
    CHECK(text(source.read_all()) == kSampleGcode);
    CHECK(text(source.read_range(10, 15)) == kSampleGcode.substr(10, 15));
    CHECK(source.read_range(kSampleGcode.size() - 10, 100).size() == 10);
    CHECK(source.read_range(kSampleGcode.size() + 100, 10).empty());
    CHECK(source.read_line(0) == std::optional<std::string>("; Sample G-code"));
    CHECK(source.read_line(kSampleGcode.find('\n') + 1) ==
          std::optional<std::string>("G28 ; Home"));

    FileDataSource moved(std::move(source));
    REQUIRE(moved.is_valid());
    CHECK_FALSE(source.is_valid()); // NOLINT - testing moved-from state
    CHECK(moved.read_range(0, 10).size() == 10);
}

TEST_CASE("FileDataSource invalid file", "[gcode][datasource]") {
    FileDataSource source("/nonexistent/path/file.gcode");
    CHECK_FALSE(source.is_valid());
    CHECK(source.file_size() == 0);
    CHECK(source.read_range(0, 100).empty());
}

TEST_CASE("MemoryDataSource reads its buffer, empty included", "[gcode][datasource]") {
    MemoryDataSource source(kSampleGcode, "test-gcode");
    REQUIRE(source.is_valid());
    CHECK(source.file_size() == kSampleGcode.size());
    CHECK(source.source_name() == "test-gcode");
    CHECK(source.supports_range_requests());
    const auto all = source.read_all();
    CHECK(std::string(all.begin(), all.end()) == kSampleGcode);
    const auto part = source.read_range(5, 10);
    CHECK(std::string(part.begin(), part.end()) == kSampleGcode.substr(5, 10));

    MemoryDataSource bytes(std::vector<char>{'H', 'e', 'l', 'l', 'o'});
    CHECK(bytes.file_size() == 5);
    CHECK(bytes.read_range(0, 5).size() == 5);

    MemoryDataSource empty("");
    CHECK(empty.is_valid());
    CHECK(empty.file_size() == 0);
    CHECK(empty.read_range(0, 10).empty());
    CHECK(empty.read_line(0) == std::optional<std::string>(""));
}
