// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/file_io.h"
#include "core/text_io.h"
#include "moonraker_validation.h"
#include "test_helpers/unique_temp_dir.h"
#include "utf8_validation.h"

#include <atomic>
#include <clocale>
#include <cmath>
#include <filesystem>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace tio = helix::text_io;
namespace fs = std::filesystem;
using helix::text_io::decode_utf8;
using helix::text_io::is_valid_utf8;
using moonraker_internal::is_safe_object_name;

namespace {

struct ScratchDir {
    std::string path = helix::test::unique_temp_dir("helix_text_io");
    ScratchDir() {
        fs::create_directories(path);
    }
    ~ScratchDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string file(const std::string& name) const {
        return path + "/" + name;
    }
};

} // namespace

// Every symlinked layout links config/<file> into a store outside the install
// root. A rename onto the link would replace it with a real file inside the
// install root, which the next update deletes (#2085).
TEST_CASE("write_file_atomic through a symlink updates the target and keeps the link",
          "[text_io][2085]") {
    ScratchDir dir;
    fs::create_directories(dir.file("store"));
    fs::create_directories(dir.file("config"));
    const std::string target = dir.file("store/tool_spools.json");
    REQUIRE(tio::write_file(target, "old"));

    struct Link {
        std::string path;
        std::string points_at;
    };
    const Link links[] = {
        {dir.file("config/tool_spools.json"), target}, // absolute, as the installer makes
        {dir.file("config/relative.json"), "../store/tool_spools.json"},
    };
    for (const Link& link : links) {
        fs::create_symlink(link.points_at, link.path);
        for (auto d : {tio::Durability::None, tio::Durability::Fsync}) {
            INFO("link " << link.path << " durability " << static_cast<int>(d));
            REQUIRE(tio::write_file_atomic(link.path, "new via " + link.path, d));
            CHECK(fs::is_symlink(link.path));
            CHECK(fs::read_symlink(link.path) == link.points_at);
            CHECK(tio::read_file(target) == "new via " + link.path);
            CHECK(helix::test::staging_files_beside(target) == 0);
            CHECK(helix::test::staging_files_beside(link.path) == 0);
        }
    }
}

TEST_CASE("write_file_atomic through a dangling symlink re-creates the file it names",
          "[text_io][2085]") {
    ScratchDir dir;
    fs::create_directories(dir.file("store"));
    fs::create_directories(dir.file("config"));
    const std::string target = dir.file("store/settings.json");
    const std::string link = dir.file("config/settings.json");
    fs::create_symlink(target, link);
    REQUIRE_FALSE(fs::exists(target));

    REQUIRE(tio::write_file_atomic(link, "fresh"));
    CHECK(fs::is_symlink(link));
    CHECK(tio::read_file(target) == "fresh");

    // A link into a directory that is gone has nothing to re-create, so the
    // save still lands at the path it was given.
    const std::string orphan = dir.file("config/orphan.json");
    fs::create_symlink(dir.file("missing-dir/orphan.json"), orphan);
    REQUIRE(tio::write_file_atomic(orphan, "here"));
    CHECK_FALSE(fs::is_symlink(orphan));
    CHECK(tio::read_file(orphan) == "here");
}

TEST_CASE("write_file_atomic failure keeps the target and removes the tmp", "[text_io]") {
    ScratchDir dir;
    const std::string target = dir.file("target");
    REQUIRE(tio::write_file(target, "keep me"));

    // A missing parent directory makes the open fail.
    errno = 0;
    CHECK_FALSE(tio::write_file_atomic(dir.file("no/such/dir/target"), "clobber"));
    CHECK(errno == ENOENT);
    CHECK(tio::read_file(target) == "keep me");

    // A rename onto a non-empty directory fails after the tmp was written.
    const std::string dir_target = dir.file("occupied");
    fs::create_directories(dir_target + "/child");
    errno = 0;
    CHECK_FALSE(tio::write_file_atomic(dir_target, "x"));
    CHECK(errno != 0);
    CHECK(fs::is_directory(dir_target));
    CHECK(helix::test::staging_files_beside(dir_target) == 0);
}

// Writers of one path (thumbnail downloads are not deduped) each stage into
// their own tmp, so every write succeeds and a reader only ever sees one
// writer's whole payload. With a shared staging name, a writer whose tmp was
// renamed away by another fails, and a lagging writer keeps writing into the
// file that is already in place. Detection is probabilistic, so the payload is
// large enough to span many write(2) calls.
TEST_CASE("write_file_atomic concurrent writers of one path never tear it", "[text_io]") {
    ScratchDir dir;
    const std::string target = dir.file("contended");
    constexpr size_t SIZE = 1024 * 1024;
    constexpr int kWriters = 8;
    REQUIRE(tio::write_file_atomic(target, std::string(SIZE, 'a')));

    auto whole = [](const std::string& data) {
        return data.size() == SIZE && data[0] >= 'a' &&
               data[0] < static_cast<char>('a' + kWriters) &&
               data.find_first_not_of(data[0]) == std::string::npos;
    };

    std::atomic<int> failed_writes{0};
    std::atomic<int> torn_reads{0};
    std::atomic<bool> done{false};
    std::thread reader([&] {
        while (!done) {
            const auto data = tio::read_file(target);
            if (data && !whole(*data)) {
                ++torn_reads;
            }
        }
    });
    std::vector<std::thread> writers;
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            const std::string payload(SIZE, static_cast<char>('a' + w));
            for (int rep = 0; rep < 30; ++rep) {
                if (!tio::write_file_atomic(target, payload)) {
                    ++failed_writes;
                }
            }
        });
    }
    for (auto& t : writers) {
        t.join();
    }
    done = true;
    reader.join();

    CHECK(failed_writes == 0);
    CHECK(torn_reads == 0);
    const auto data = tio::read_file(target);
    REQUIRE(data.has_value());
    CHECK(whole(*data));
    CHECK(helix::test::staging_files_beside(target) == 0);
}

TEST_CASE("parse_int is strict", "[text_io]") {
    CHECK(tio::parse_int("42") == 42);
    CHECK(tio::parse_int("-7") == -7);
    CHECK(tio::parse_int("+7") == 7);
    CHECK_FALSE(tio::parse_int("").has_value());
    CHECK_FALSE(tio::parse_int("+").has_value());
    CHECK_FALSE(tio::parse_int("+-1").has_value());
    CHECK_FALSE(tio::parse_int(" 1").has_value());
    CHECK_FALSE(tio::parse_int("1 ").has_value());
    CHECK_FALSE(tio::parse_int("12abc").has_value());
    CHECK_FALSE(tio::parse_int("1.5").has_value());
    CHECK_FALSE(tio::parse_int("99999999999999999999").has_value());
    CHECK_FALSE(tio::parse_int<int>("3000000000").has_value());
    CHECK_FALSE(tio::parse_int<unsigned>("-1").has_value());
    CHECK(tio::parse_int<std::uint8_t>("255") == 255);
    CHECK_FALSE(tio::parse_int<std::uint8_t>("256").has_value());

    CHECK_FALSE(tio::parse_int("ff").has_value());
    CHECK(tio::parse_int("ff", 16) == 255);
    CHECK(tio::parse_int<unsigned long long>("ffffffffffffffff", 16) ==
          std::numeric_limits<unsigned long long>::max());
    CHECK_FALSE(tio::parse_int("0x1f", 16).has_value());
}

TEST_CASE("parse_double is strict", "[text_io]") {
    // The from_chars form and the strtod form (the ESP32's, and libc++'s) hold one contract.
    using Parse = std::optional<double> (*)(std::string_view);
    const Parse parse =
        GENERATE(as<Parse>{}, &tio::parse_double, &tio::detail::parse_double_strtod);
    CHECK(parse("1.5") == 1.5);
    CHECK(parse("-2e3") == -2000.0);
    CHECK(parse("+0.25") == 0.25);
    CHECK(parse("7") == 7.0);
    CHECK(parse(".5") == 0.5);
    CHECK_FALSE(parse("+-1").has_value());
    CHECK_FALSE(parse("++1").has_value());
    CHECK(std::isinf(*parse("inf")));
    CHECK(std::isnan(*parse("nan")));
    CHECK_FALSE(parse("").has_value());
    CHECK_FALSE(parse(" 1.5").has_value());
    CHECK_FALSE(parse("1.5 ").has_value());
    CHECK_FALSE(parse("1.5mm").has_value());
    CHECK_FALSE(parse("1,5").has_value());
    CHECK_FALSE(parse("0x1p3").has_value());
    CHECK_FALSE(parse("1e999").has_value());
    CHECK_FALSE(parse("1e-400").has_value());
    CHECK_FALSE(parse("-1e-400").has_value());
    CHECK(parse("1e-310") == 1e-310);
    CHECK(parse("0e-400") == 0.0);
}

TEST_CASE("the double readers take '.' as the decimal point under a comma locale",
          "[text_io][scan]") {
    const char* prev = std::setlocale(LC_NUMERIC, nullptr);
    const std::string saved = prev ? prev : "C";
    const char* const kCommaLocales[] = {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8",
                                         "fr_FR.utf8",  "de_DE",      "fr_FR"};
    bool switched = false;
    for (const char* name : kCommaLocales) {
        if (std::setlocale(LC_NUMERIC, name) != nullptr) {
            switched = *std::localeconv()->decimal_point == ',';
            if (switched) {
                break;
            }
        }
    }
    if (!switched) {
        std::setlocale(LC_NUMERIC, saved.c_str());
        SKIP("no comma-decimal locale installed");
    }
    for (auto parse : {&tio::parse_double, &tio::detail::parse_double_strtod}) {
        CHECK(parse("1.5") == 1.5);
        CHECK_FALSE(parse("1,5").has_value());
    }
    std::string_view d = "1.5,2.25";
    CHECK(helix::text_io::scan_number<double>(d) == Catch::Approx(1.5));
    CHECK(d == ",2.25");
    std::string_view f = "-0.5x";
    CHECK(helix::text_io::scan_number<float>(f) == Catch::Approx(-0.5f));
    CHECK(f == "x");
    std::setlocale(LC_NUMERIC, saved.c_str());
}

TEST_CASE("decode_utf8 refuses every malformed shape", "[utf8]") {
    CHECK_FALSE(decode_utf8("\x80", 0));             // stray continuation
    CHECK_FALSE(decode_utf8("\xC3", 0));             // truncated
    CHECK_FALSE(decode_utf8("\xC3\x41", 0));         // bad continuation
    CHECK_FALSE(decode_utf8("\xC0\xAF", 0));         // overlong
    CHECK_FALSE(decode_utf8("\xED\xA0\x80", 0));     // surrogate
    CHECK_FALSE(decode_utf8("\xF4\x90\x80\x80", 0)); // past U+10FFFF
    CHECK_FALSE(decode_utf8("\xF8\x88\x80\x80", 0)); // no such lead
}

TEST_CASE("both validators reject what the decoder rejects", "[utf8]") {
    // A label, not the bytes: Catch2 passes a surrogate into its XML report verbatim.
    const std::pair<const char*, std::string> kBad[] = {
        {"overlong", "x\xC0\xAF"}, {"surrogate", "x\xED\xA0\x80"}, {"truncated", "x\xC3"}};
    for (const auto& [label, bad] : kBad) {
        INFO(label);
        CHECK_FALSE(is_valid_utf8(bad));
        CHECK_FALSE(is_safe_object_name(bad));
    }
    CHECK(is_valid_utf8("plain \xE6\xB5\x8B"));
    CHECK(is_safe_object_name("\xE6\xB5\x8B\xE8\xAF\x95.stl_id_0"));
    INFO("the object-name validator keeps its own printable filter on top");
    CHECK(is_valid_utf8("\xC2\x85"));
    CHECK_FALSE(is_safe_object_name("a\xC2\x85"));
}
