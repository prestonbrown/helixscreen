// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/usb_scan_wait.h"
#include "core/file_io.h"
#include "helix_fs.h"
#include "reactor_clock.h"
#include "scoped_guard_file.h"
#include "single_flight_walk.h"
#include "sort_small.h"
#include "system/record_ring.h"
#include "test_helpers/unique_temp_dir.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ReactorClock;
using helix::RecordRing;
using helix::SingleFlightWalk;
using helix::sort_small;
namespace sfs = std::filesystem;

// One USB walk at a time, and only the newest request's result shows.

namespace {

/// A job that reports @p id once it may finish, recording what cancelled() said.
SingleFlightWalk::Job job(int id, std::vector<int>& delivered, std::shared_future<void> gate,
                          std::atomic<bool>* saw_cancel = nullptr) {
    return [id, &delivered, gate, saw_cancel](const SingleFlightWalk::Cancelled& cancelled) {
        gate.wait();
        if (saw_cancel) {
            saw_cancel->store(cancelled());
        }
        return std::function<void()>([id, &delivered]() { delivered.push_back(id); });
    };
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "SingleFlightWalk runs one job at a time, newest wins",
                 "[usb][usb_async]") {
    SingleFlightWalk walk;
    std::vector<int> delivered;
    std::promise<void> release;
    std::shared_future<void> gate = release.get_future().share();
    std::promise<void> open_now;
    open_now.set_value();
    std::shared_future<void> open = open_now.get_future().share();
    auto wait = [&] { helix::test::wait_for_usb_scan([&] { return walk.in_flight(); }); };

    SECTION("the result arrives through the UI queue, not inside run()") {
        walk.run(job(1, delivered, open));
        CHECK(delivered.empty());
        wait();
        CHECK(delivered == std::vector<int>{1});
    }

    SECTION("requests during a job cancel it and collapse into one more") {
        std::atomic<bool> first_cancelled{false};
        walk.run(job(1, delivered, gate, &first_cancelled));
        walk.run(job(2, delivered, open));
        walk.run(job(3, delivered, open));
        release.set_value();
        wait();
        CHECK(first_cancelled.load());
        CHECK(delivered == std::vector<int>{3});
    }

    SECTION("cancel drops the running job and the queued one") {
        walk.run(job(1, delivered, gate));
        walk.run(job(2, delivered, open));
        walk.cancel();
        release.set_value();
        wait();
        CHECK(delivered.empty());
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "SingleFlightWalk runs inline when its lane is not running",
                 "[usb][usb_async]") {
    helix::http::HttpExecutor stopped("stopped-lane", 1);
    SingleFlightWalk walk(stopped);
    std::vector<int> delivered;
    std::promise<void> open_now;
    open_now.set_value();
    std::shared_future<void> open = open_now.get_future().share();

    walk.run(job(1, delivered, open));
    CHECK_FALSE(walk.in_flight());
    CHECK(delivered == std::vector<int>{1});

    // A walk that never wedged takes the next request too.
    walk.run(job(2, delivered, open));
    CHECK(delivered == std::vector<int>{1, 2});
}

namespace {
ReactorClock::LocalClock::time_point at(double seconds) {
    return ReactorClock::LocalClock::time_point(
        std::chrono::duration_cast<ReactorClock::LocalClock::duration>(
            std::chrono::duration<double>(seconds)));
}
} // namespace

TEST_CASE("ReactorClock keeps the offset of its fastest frame", "[reactor_clock]") {
    ReactorClock clock;
    clock.observe(1000.0, at(5000.5)); // 0.5 s in flight
    clock.observe(1010.0, at(5010.1)); // 0.1 s in flight: the tighter bound
    clock.observe(1020.0, at(5022.0)); // 2 s late: a slow frame, not a new clock
    CHECK(*clock.reactor_now(at(5030.0)) == Catch::Approx(1029.9));
}

TEST_CASE("ReactorClock measures afresh when Klipper's clock restarts or changes base",
          "[reactor_clock]") {
    ReactorClock clock;
    clock.observe(90000.0, at(5000.0));

    SECTION("an eventtime that runs backwards: Klipper restarted") {
        clock.observe(12.0, at(5100.0));
        CHECK(*clock.reactor_now(at(5110.0)) == Catch::Approx(22.0));
    }
    SECTION("an offset far above the smallest: another printer, still counting forwards") {
        // Same local moment, a reactor clock 600 s behind but past the last eventtime.
        clock.observe(90050.0, at(5650.0));
        CHECK(*clock.reactor_now(at(5660.0)) == Catch::Approx(90060.0));
    }
    SECTION("reset forgets the offset") {
        clock.reset();
        CHECK_FALSE(clock.measured());
    }
}

namespace {

std::vector<std::string> texts(const RecordRing<int>& ring) {
    std::vector<std::string> out;
    for (size_t i = 0; i < ring.size(); ++i) {
        out.emplace_back(ring.text(i));
    }
    return out;
}

} // namespace

TEST_CASE("RecordRing cuts a record longer than the whole buffer", "[record_ring]") {
    RecordRing<int> ring(4, 5);
    ring.push_back(1, {"ab"});
    ring.push_back(2, {"0123", "456789"});
    REQUIRE(texts(ring) == std::vector<std::string>{"01234"});
}

TEST_CASE("RecordRing keeps empty records in order", "[record_ring]") {
    RecordRing<int> ring(8, 4);
    ring.push_back(1, {"ab"});
    ring.push_back(2, {""});
    ring.push_back(3, {"c"});
    REQUIRE(texts(ring) == std::vector<std::string>{"ab", "", "c"});
    ring.push_back(4, {"de"});
    REQUIRE(texts(ring) == std::vector<std::string>{"", "c", "de"});
}

TEST_CASE("sort_small orders ascending by default", "[sort_small]") {
    const std::vector<int> rows[] = {{5, 3, 9, 1, 3, 7}, {1, 2, 3, 4}, {4, 3, 2, 1}, {7}, {}};
    for (const std::vector<int>& input : rows) {
        CAPTURE(input);
        std::vector<int> v = input;
        std::vector<int> want = input;
        std::sort(want.begin(), want.end());
        sort_small(v);
        CHECK(v == want);
    }
}

namespace {

struct ScratchDir {
    std::string path = helix::test::unique_temp_dir("scoped_guard_file");
    ScratchDir() {
        sfs::create_directories(path);
    }
    ~ScratchDir() {
        std::error_code ec;
        sfs::remove_all(path, ec);
    }
    std::string at(const std::string& name) const {
        return path + "/" + name;
    }
};

} // namespace

TEST_CASE("ScopedGuardFile: the file exists exactly while the guard lives", "[scoped_guard_file]") {
    ScratchDir dir;
    const std::string path = dir.at("gpu_3d_guard");

    auto init_that_fails_gracefully = [&]() -> bool {
        const helix::ScopedGuardFile guard(path);
        CHECK(guard.armed());
        CHECK(guard.path() == path);
        REQUIRE(helix::fs::exists(path));
        CHECK(helix::text_io::read_file(path).value_or("") == "1");
        return false;
    };

    CHECK_FALSE(init_that_fails_gracefully());
    CHECK_FALSE(helix::fs::exists(path));
}

// TEST_MIRROR_OK: it tests tests/test_helpers/sample_checks.h, which is test code,
// not shipped code.
//
// The sample checks of tests/test_helpers/sample_checks.h, held to what a
// Catch2 assertion promises: the expression runs once, a failing one reports the
// values that evaluation produced, with the sample named, and ends the case or
// lets it continue as its namesake does. A failure fails whatever case holds
// it, so the failing one runs in the hidden case below, in a fresh process whose
// output the case here reads.

namespace {

/// Set only in the process the case below starts.
constexpr const char* kProbeEnv = "HELIX_SAMPLE_CHECK_PROBE";

} // namespace

TEST_CASE("sample check reporter probe: CHECK", "[.sample_check_probe]") {
    if (std::getenv(kProbeEnv) == nullptr) {
        SKIP("runs only in the process its [test_helpers] case starts");
    }
    helix::test::SampleChecks samples;
    int evaluations = 0;
    // Fails, passes, fails.
    for (int i = 0; i < 3; i++) {
        SAMPLE_CHECK(samples, ++evaluations == 2, i * 11);
    }
    samples.done(3);
    FAIL("WENT ON past " << evaluations << " evaluations");
}
