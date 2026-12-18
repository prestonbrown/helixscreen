// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Tests helix::timezone_env — the TZDIR fallback that lets the app apply
// IANA timezones on devices that ship without /usr/share/zoneinfo/ (notably
// Elegoo Centauri Carbon running OpenCentauri COSMOS).

#include "test_helpers/scoped_env.h"
#include "test_helpers/unique_temp_dir.h"
#include "timezone_env.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

namespace {

// Copy a single /usr/share/zoneinfo/<zone> TZif file into dest/<zone>.
// Test requires the host (dev box / CI) to have glibc tzdata installed.
void stage_zone(const fs::path& dest_root, const std::string& zone) {
    fs::path src = fs::path("/usr/share/zoneinfo") / zone;
    fs::path dst = dest_root / zone;
    REQUIRE(fs::exists(src));
    fs::create_directories(dst.parent_path());
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing);
}

// Build a temp zoneinfo dir containing exactly UTC + America/New_York.
fs::path make_temp_zoneinfo() {
    fs::path root = helix::test::unique_temp_dir("helix_tz_test");
    fs::create_directories(root);
    stage_zone(root, "UTC");
    stage_zone(root, "America/New_York");
    return root;
}

// Snapshot/restore TZ + TZDIR + working directory across tests. The fallback
// inspects getcwd() when building the bundled path.
struct TimezoneScope {
    // Declared first so it is destroyed last: the probe state is reset only
    // after TZ and TZDIR are back to their original values.
    struct ProbeReset {
        ~ProbeReset() {
            ::tzset();
            helix::timezone_env::reset_probe_state();
        }
    } probe_reset;
    helix::ScopedEnv tz{"TZ"};
    helix::ScopedEnv tzdir{"TZDIR"};
    fs::path saved_cwd = fs::current_path();

    ~TimezoneScope() {
        fs::current_path(saved_cwd);
    }
};

} // namespace

TEST_CASE("timezone_env: falls back to bundled TZDIR when system zoneinfo missing",
          "[timezone_env]") {
    TimezoneScope guard;
    helix::timezone_env::reset_probe_state();

    fs::path temp = make_temp_zoneinfo();
    fs::path fake_root = temp.parent_path() / ("helix_tz_root_" + temp.filename().string());
    fs::create_directories(fake_root);
    fs::current_path(fake_root);
    fs::create_directory_symlink(temp, fake_root / "bundled_zi");

    // configure_tzdir() uses getcwd() which resolves symlinks (macOS:
    // /var/folders → /private/var/folders). Compare against the canonicalized
    // path so the test holds on both Linux (no-op) and macOS.
    const fs::path canonical_root = fs::canonical(fake_root);

    const std::string nonexistent_probe = "/nonexistent/helix/zoneinfo/UTC";
    const char* result =
        helix::timezone_env::configure_tzdir(nonexistent_probe.c_str(), "bundled_zi");

    REQUIRE(result != nullptr);
    REQUIRE(std::string(result) == (canonical_root / "bundled_zi").string());

    const char* tzdir_env = ::getenv("TZDIR");
    REQUIRE(tzdir_env != nullptr);
    REQUIRE(std::string(tzdir_env) == (canonical_root / "bundled_zi").string());

    fs::remove_all(temp);
    fs::remove_all(fake_root);
}

TEST_CASE("timezone_env: apply() with bundled TZDIR yields correct localtime offset",
          "[timezone_env]") {
    TimezoneScope guard;
    helix::timezone_env::reset_probe_state();

    fs::path temp = make_temp_zoneinfo();
    fs::path fake_root = temp.parent_path() / ("helix_tz_root2_" + temp.filename().string());
    fs::create_directories(fake_root);
    fs::current_path(fake_root);
    fs::create_directory_symlink(temp, fake_root / "bundled_zi");

    (void)helix::timezone_env::configure_tzdir("/nonexistent/path/UTC", "bundled_zi");
    helix::timezone_env::apply("America/New_York");

    // 2026-06-15 12:00:00 UTC is 08:00 EDT (DST active, UTC-4).
    // Using a summer date avoids DST edge cases.
    std::tm utc_tm{};
    utc_tm.tm_year = 2026 - 1900;
    utc_tm.tm_mon = 5; // June (0-indexed)
    utc_tm.tm_mday = 15;
    utc_tm.tm_hour = 12;
    utc_tm.tm_min = 0;
    utc_tm.tm_sec = 0;
    std::time_t epoch = ::timegm(&utc_tm);

    std::tm local_tm{};
    REQUIRE(::localtime_r(&epoch, &local_tm) != nullptr);

    CHECK(local_tm.tm_hour == 8);
    CHECK(local_tm.tm_mday == 15);
    CHECK(local_tm.tm_mon == 5);
    CHECK(local_tm.tm_year == 2026 - 1900);

    helix::timezone_env::apply("UTC");
    REQUIRE(::localtime_r(&epoch, &local_tm) != nullptr);
    CHECK(local_tm.tm_hour == 12);

    fs::remove_all(temp);
    fs::remove_all(fake_root);
}

TEST_CASE("timezone_env: a bundled zone resolves without TZDIR, as musl reads it",
          "[timezone_env][2003]") {
    TimezoneScope guard;
    helix::timezone_env::reset_probe_state();

    fs::path temp = make_temp_zoneinfo();
    fs::path fake_root = temp.parent_path() / ("helix_tz_root3_" + temp.filename().string());
    fs::create_directories(fake_root);
    fs::current_path(fake_root);
    fs::create_directory_symlink(temp, fake_root / "bundled_zi");
    const fs::path bundled = fs::canonical(fake_root) / "bundled_zi";

    (void)helix::timezone_env::configure_tzdir("/nonexistent/path/UTC", "bundled_zi");
    helix::timezone_env::apply("America/New_York");

    const char* tz = ::getenv("TZ");
    REQUIRE(tz != nullptr);
    CHECK(std::string(tz) == (bundled / "America/New_York").string());

    // musl never reads TZDIR: with it gone the zone must still resolve.
    ::unsetenv("TZDIR");
    ::tzset();

    // 2026-06-15 12:00:00 UTC is 08:00 EDT.
    std::tm utc_tm{};
    utc_tm.tm_year = 2026 - 1900;
    utc_tm.tm_mon = 5;
    utc_tm.tm_mday = 15;
    utc_tm.tm_hour = 12;
    std::time_t epoch = ::timegm(&utc_tm);
    std::tm local_tm{};
    REQUIRE(::localtime_r(&epoch, &local_tm) != nullptr);
    CHECK(local_tm.tm_hour == 8);

    fs::remove_all(temp);
    fs::remove_all(fake_root);
}

TEST_CASE("timezone_env: with system zoneinfo the zone is applied by name",
          "[timezone_env][2003]") {
    TimezoneScope guard;
    helix::timezone_env::reset_probe_state();

    std::string probe = "/usr/share/zoneinfo/UTC";
    if (!fs::exists(probe)) {
        probe = "/etc/hostname";
    }
    (void)helix::timezone_env::configure_tzdir(probe.c_str(), "assets/zoneinfo");
    helix::timezone_env::apply("America/New_York");

    const char* tz = ::getenv("TZ");
    REQUIRE(tz != nullptr);
    CHECK(std::string(tz) == "America/New_York");
}

TEST_CASE("timezone_env: leaves TZDIR untouched when system zoneinfo present", "[timezone_env]") {
    TimezoneScope guard;
    helix::timezone_env::reset_probe_state();
    ::unsetenv("TZDIR");

    // Use a probe path that definitely exists (the system's own zoneinfo if
    // present, else any existing file).
    std::string probe = "/usr/share/zoneinfo/UTC";
    if (!fs::exists(probe)) {
        probe = "/etc/hostname"; // Fallback: any existing file suffices for the probe
    }

    const char* result = helix::timezone_env::configure_tzdir(probe.c_str(), "assets/zoneinfo");
    REQUIRE(result != nullptr);
    CHECK(std::string(result).empty());
    CHECK(::getenv("TZDIR") == nullptr);
}

TEST_CASE("timezone_env: posix_offsets reads January and July offsets from a POSIX rule",
          "[timezone_env]") {
    using helix::timezone_env::posix_offsets;
    int jan = 999;
    int jul = 999;

    SECTION("fixed zone") {
        REQUIRE(posix_offsets("UTC0", jan, jul));
        CHECK(jan == 0);
        CHECK(jul == 0);
        REQUIRE(posix_offsets("JST-9", jan, jul));
        CHECK(jan == 540);
        CHECK(jul == 540);
    }
    SECTION("quoted names and minute offsets") {
        REQUIRE(posix_offsets("<+0545>-5:45", jan, jul));
        CHECK(jan == 345);
        CHECK(jul == 345);
        REQUIRE(posix_offsets("<-03>3", jan, jul));
        CHECK(jan == -180);
        CHECK(jul == -180);
    }
    SECTION("northern DST is summer time in July") {
        REQUIRE(posix_offsets("EST5EDT,M3.2.0,M11.1.0", jan, jul));
        CHECK(jan == -300);
        CHECK(jul == -240);
        REQUIRE(posix_offsets("NST3:30NDT,M3.2.0,M11.1.0", jan, jul));
        CHECK(jan == -210);
        CHECK(jul == -150);
        REQUIRE(posix_offsets("GMT0BST,M3.5.0/1,M10.5.0", jan, jul));
        CHECK(jan == 0);
        CHECK(jul == 60);
    }
    SECTION("southern DST is summer time in January") {
        REQUIRE(posix_offsets("AEST-10AEDT,M10.1.0,M4.1.0/3", jan, jul));
        CHECK(jan == 660);
        CHECK(jul == 600);
        REQUIRE(posix_offsets("<-04>4<-03>,M9.1.6/24,M4.1.6/24", jan, jul));
        CHECK(jan == -180);
        CHECK(jul == -240);
    }
    SECTION("an explicit DST offset is used as written") {
        REQUIRE(posix_offsets("AAA5BBB3,M3.2.0,M11.1.0", jan, jul));
        CHECK(jan == -300);
        CHECK(jul == -180);
    }
    SECTION("malformed rules are refused") {
        CHECK_FALSE(posix_offsets(nullptr, jan, jul));
        CHECK_FALSE(posix_offsets("", jan, jul));
        CHECK_FALSE(posix_offsets("EST", jan, jul));
        CHECK_FALSE(posix_offsets("E5", jan, jul));
        CHECK_FALSE(posix_offsets("<-03", jan, jul));
        CHECK_FALSE(posix_offsets("EST5EDT,J60,J300", jan, jul));
        CHECK_FALSE(posix_offsets("EST5EDT,M3.2.0", jan, jul));
        CHECK_FALSE(posix_offsets("EST5x", jan, jul));
    }
}

TEST_CASE("timezone_env: apply_system restores the zone the process started with",
          "[timezone_env]") {
    TimezoneScope guard;

    SECTION("a TZ set before the first apply comes back") {
        helix::timezone_env::reset_probe_state();
        ::setenv("TZ", "EST5EDT", 1);
        helix::timezone_env::apply("UTC");
        REQUIRE(std::string(::getenv("TZ")) == "UTC");
        helix::timezone_env::apply_system();
        REQUIRE(::getenv("TZ") != nullptr);
        CHECK(std::string(::getenv("TZ")) == "EST5EDT");
    }
    SECTION("no TZ at startup means none after") {
        helix::timezone_env::reset_probe_state();
        helix::timezone_env::apply("UTC");
        helix::timezone_env::apply_system();
        CHECK(::getenv("TZ") == nullptr);
    }
    SECTION("apply_system before any apply leaves TZ as it is") {
        helix::timezone_env::reset_probe_state();
        ::setenv("TZ", "JST-9", 1);
        helix::timezone_env::apply_system();
        REQUIRE(::getenv("TZ") != nullptr);
        CHECK(std::string(::getenv("TZ")) == "JST-9");
    }
}

TEST_CASE("timezone_env: bionic gets the bare zone name even with a bundled tree",
          "[timezone_env]") {
    using helix::timezone_env::tz_value;
    CHECK(tz_value("America/New_York", "/data/app/files/assets/zoneinfo", false) ==
          "America/New_York");
    CHECK(tz_value("America/New_York", "/opt/helix/assets/zoneinfo", true) ==
          "/opt/helix/assets/zoneinfo/America/New_York");
    CHECK(tz_value("America/New_York", "", true) == "America/New_York");
}

TEST_CASE("timezone_env: the Android device zone counts as a known system zone", "[timezone_env]") {
    using helix::timezone_env::host_zone_known;
    CHECK(host_zone_known(nullptr, false, "America/New_York"));
    // bionic treats three characters or fewer as no zone and falls back to GMT.
    CHECK_FALSE(host_zone_known(nullptr, false, "GMT"));
    CHECK_FALSE(host_zone_known(nullptr, false, ""));
    CHECK_FALSE(host_zone_known(nullptr, false, nullptr));
    CHECK_FALSE(host_zone_known("", false, nullptr));
    CHECK(host_zone_known("EST5EDT", false, nullptr));
    CHECK(host_zone_known(nullptr, true, nullptr));
}

// The host's POSIX TZ string, read from a TZif file's footer

namespace {

std::string read_tzif_fixture(const char* name) {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    dir = pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/tzif/"
                                   : "tests/fixtures/tzif/";
    std::ifstream f(dir + name, std::ios::binary);
    REQUIRE(f.is_open());
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

} // namespace

TEST_CASE("tzif footer: a TZif v2+ file gives its POSIX rule", "[timezone_env][tzif]") {
    using helix::timezone_env::tzif_posix_footer;
    CHECK(tzif_posix_footer(read_tzif_fixture("new_york.tzif")) == "EST5EDT,M3.2.0,M11.1.0");
    CHECK(tzif_posix_footer(read_tzif_fixture("utc.tzif")) == "UTC0");
}

TEST_CASE("tzif footer: anything that is not a v2+ TZif file with a plausible footer gives none",
          "[timezone_env][tzif]") {
    using helix::timezone_env::tzif_posix_footer;
    std::string ny = read_tzif_fixture("new_york.tzif");

    std::string v1 = ny;
    v1[4] = '\0';
    CHECK_FALSE(tzif_posix_footer(v1));

    std::string bad_magic = ny;
    bad_magic[0] = 'X';
    CHECK_FALSE(tzif_posix_footer(bad_magic));

    CHECK_FALSE(tzif_posix_footer(""));
    CHECK_FALSE(tzif_posix_footer("TZif2"));

    // No trailing newline: the footer is unterminated.
    CHECK_FALSE(tzif_posix_footer(ny.substr(0, ny.size() - 1)));

    // A zone with no rule has an empty footer.
    std::string empty_footer = ny.substr(0, ny.size() - 24) + "\n\n";
    CHECK_FALSE(tzif_posix_footer(empty_footer));

    std::string spaced = ny.substr(0, ny.size() - 24) + "\nEST 5\n";
    CHECK_FALSE(tzif_posix_footer(spaced));
}

TEST_CASE("tzif footer: plausible means 1-63 printable characters with no space ; \" or backslash",
          "[timezone_env][tzif]") {
    using helix::timezone_env::plausible_posix_tz;
    CHECK(plausible_posix_tz("UTC0"));
    CHECK(plausible_posix_tz("<+0330>-3:30"));
    CHECK(plausible_posix_tz(std::string(63, 'A')));
    CHECK_FALSE(plausible_posix_tz(""));
    CHECK_FALSE(plausible_posix_tz(std::string(64, 'A')));
    CHECK_FALSE(plausible_posix_tz("EST 5"));
    CHECK_FALSE(plausible_posix_tz("EST5;"));
    CHECK_FALSE(plausible_posix_tz("EST\"5"));
    CHECK_FALSE(plausible_posix_tz("EST\\5"));
    CHECK_FALSE(plausible_posix_tz(std::string("EST\x01") + "5"));
    CHECK_FALSE(plausible_posix_tz("EST\xC3\xA9"
                                   "5"));
}

TEST_CASE("system zone rule: the inherited TZ decides, a zone name through its zone file",
          "[timezone_env][tzif]") {
    using helix::timezone_env::system_posix_tz;
    const fs::path dir = helix::test::unique_temp_dir("helix_tzif_sys");
    fs::create_directories(dir / "zoneinfo" / "America");
    const auto stage = [&](const char* fixture, const fs::path& to) {
        std::ofstream out(to, std::ios::binary);
        const std::string bytes = read_tzif_fixture(fixture);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };
    // The host's own zone is UTC; the zoneinfo tree holds UTC and New York, and a lone
    // file holds New York: a lookup that fell back to the host file would answer UTC0.
    const fs::path localtime = dir / "localtime";
    stage("utc.tzif", localtime);
    stage("utc.tzif", dir / "zoneinfo" / "UTC");
    stage("new_york.tzif", dir / "zoneinfo" / "America" / "New_York");
    stage("new_york.tzif", dir / "elsewhere.tzif");
    const std::string zones = (dir / "zoneinfo").string();
    const auto rule = [&](const char* tz) {
        return system_posix_tz(tz, localtime.c_str(), zones.c_str());
    };
    const char* host = "UTC0";
    const char* new_york = "EST5EDT,M3.2.0,M11.1.0";

    // A rule is itself.
    CHECK(rule("CET-1CEST,M3.5.0,M10.5.0/3") == "CET-1CEST,M3.5.0,M10.5.0/3");
    CHECK(rule("<+0330>-3:30") == "<+0330>-3:30");
    // A zone name, with or without ':', reads its zone file, not the host's.
    CHECK(rule("America/New_York") == new_york);
    CHECK(rule(":America/New_York") == new_york);
    CHECK(rule((":" + (dir / "elsewhere.tzif").string()).c_str()) == new_york);
    CHECK(rule((dir / "elsewhere.tzif").c_str()) == new_york);
    // A rule posix_offsets() does not read, and no zone file of that name: unchanged.
    CHECK(rule("EST5EDT,J60,J300") == "EST5EDT,J60,J300");
    CHECK(rule("CET-1CEST") == "CET-1CEST");
    // Nothing usable: the host file decides.
    CHECK(rule(nullptr) == host);
    CHECK(rule("") == host);
    CHECK(rule("2") == host);
    CHECK(rule("has space5") == host);
    CHECK(rule("Nowhere/Zone") == host);
    CHECK(rule("../elsewhere.tzif") == host);
    CHECK(rule(":../elsewhere.tzif") == host);
    CHECK(rule(":2") == host);
    CHECK_FALSE(system_posix_tz(nullptr, (dir / "missing").c_str(), zones.c_str()));
    fs::remove_all(dir);
}

TEST_CASE("tzif footer: a file that is not TZif, or not a regular file, gives none at once",
          "[timezone_env][tzif]") {
    using helix::timezone_env::host_posix_tz;
    CHECK_FALSE(host_posix_tz("/dev/zero"));
    CHECK_FALSE(host_posix_tz("/dev/null"));

    const fs::path dir = helix::test::unique_temp_dir("helix_tzif_odd");
    fs::create_directories(dir);
    const fs::path fifo = dir / "fifo";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    CHECK_FALSE(host_posix_tz(fifo.c_str()));

    const fs::path text = dir / "text";
    {
        std::ofstream out(text);
        out << std::string(4 * 1024 * 1024, 'x');
    }
    CHECK_FALSE(host_posix_tz(text.c_str()));
    fs::remove_all(dir);
}

TEST_CASE("tzif footer: the host zone is read from a path, none when it is missing",
          "[timezone_env][tzif]") {
    using helix::timezone_env::host_posix_tz;
    const fs::path dir = helix::test::unique_temp_dir("helix_tzif_test");
    fs::create_directories(dir);
    const fs::path file = dir / "localtime";
    {
        std::ofstream out(file, std::ios::binary);
        const std::string ny = read_tzif_fixture("new_york.tzif");
        out.write(ny.data(), static_cast<std::streamsize>(ny.size()));
    }
    CHECK(host_posix_tz(file.c_str()) == "EST5EDT,M3.2.0,M11.1.0");
    CHECK_FALSE(host_posix_tz((dir / "missing").c_str()));
    fs::remove_all(dir);
}

TEST_CASE("timezone_env: posix_local_to_utc places a wall-clock time by a POSIX rule",
          "[timezone_env][posix_local]") {
    using helix::timezone_env::posix_local_to_utc;
    const auto at = [](const char* rule, int y, int mo, int d, int h, int mi, int s) {
        return posix_local_to_utc(rule, y, mo, d, h, mi, s);
    };

    SECTION("fixed zones") {
        CHECK(at("UTC0", 2026, 1, 15, 12, 0, 0) == 1768478400);
        CHECK(at("JST-9", 2026, 1, 15, 12, 0, 0) == 1768446000);
        CHECK(at("<+0545>-5:45", 2026, 1, 15, 12, 0, 0) == 1768478400 - 345 * 60);
    }
    SECTION("northern summer time, across both of its edges") {
        const char* ny = "EST5EDT,M3.2.0,M11.1.0";
        CHECK(at(ny, 2026, 1, 15, 12, 0, 0) == 1768496400);
        CHECK(at(ny, 2026, 7, 15, 12, 0, 0) == 1784131200);
        // 01:59:59 EST and 03:00:00 EDT on 8 March are one second apart.
        CHECK(at(ny, 2026, 3, 8, 1, 59, 59) == 1772953199);
        CHECK(at(ny, 2026, 3, 8, 3, 0, 0) == 1772953200);
        // 00:59:59 EDT and 02:00:00 EST on 1 November.
        CHECK(at(ny, 2026, 11, 1, 0, 59, 59) == 1793509199);
        CHECK(at(ny, 2026, 11, 1, 2, 0, 0) == 1793516400);
    }
    SECTION("southern summer time spans the new year") {
        const char* syd = "AEST-10AEDT,M10.1.0,M4.1.0/3";
        CHECK(at(syd, 2026, 1, 15, 12, 0, 0) == 1768478400 - 11 * 3600);
        CHECK(at(syd, 2026, 7, 15, 12, 0, 0) == 1784116800 - 10 * 3600);
    }
    SECTION("a fifth-week rule falls back to the month's last weekday, at its own hour") {
        // Summer time ends on the last Sunday of October (the 25th in 2026,
        // the fifth Sunday would be the 32nd) at 03:00 summer time.
        const char* berlin = "CET-1CEST,M3.5.0,M10.5.0/3";
        CHECK(at(berlin, 2026, 10, 25, 2, 59, 59) == 1792889999);
        CHECK(at(berlin, 2026, 10, 25, 3, 0, 0) == 1792893600);
    }
    SECTION("a transition time keeps its seconds") {
        const char* rule = "TST0TDT,M3.5.0/1:00:30,M10.5.0";
        CHECK(at(rule, 2026, 3, 29, 1, 0, 29) == 1774746029);
        CHECK(at(rule, 2026, 3, 29, 2, 0, 30) == 1774746030);
    }
    SECTION("a negative transition time is the previous day's clock") {
        // Nuuk: summer time starts at -1:00 on the last Sunday of March, which
        // is Saturday 23:00 (2026-03-28). 22:59:59 at UTC-2 and Sunday 00:00
        // at UTC-1 are one second apart.
        const char* nuuk = "<-02>2<-01>,M3.5.0/-1,M10.5.0/0";
        CHECK(at(nuuk, 2026, 3, 28, 22, 59, 59) == 1774745999);
        CHECK(at(nuuk, 2026, 3, 29, 0, 0, 0) == 1774746000);
    }
    SECTION("summer time named without rules follows the US rules, as libc does") {
        CHECK(at("EST5EDT", 2026, 7, 15, 12, 0, 0) == 1784131200);
        CHECK(at("EST5EDT", 2026, 1, 15, 12, 0, 0) == 1768496400);
    }
    SECTION("a rule it cannot read, or a time that is not one, places nothing") {
        CHECK_FALSE(at("garbage", 2026, 1, 15, 12, 0, 0).has_value());
        CHECK_FALSE(at("EST5EDT,J60,J300", 2026, 1, 15, 12, 0, 0).has_value());
        CHECK_FALSE(at(nullptr, 2026, 1, 15, 12, 0, 0).has_value());
        CHECK_FALSE(at("UTC0", 2026, 1, 32, 12, 0, 0).has_value());
        CHECK_FALSE(at("UTC0", 2026, 2, 29, 12, 0, 0).has_value());
        CHECK_FALSE(at("UTC0", 2026, 1, 15, 25, 0, 0).has_value());
        CHECK_FALSE(at("UTC0", 2026, 1, 15, 12, 60, 0).has_value());
        CHECK_FALSE(at("UTC0", 2026, 1, 15, 12, 0, 61).has_value());
    }
}
