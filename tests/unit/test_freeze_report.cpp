// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The record a frozen run leaves behind: when frames count as stuck, and
// reading the stack of a thread that is blocked and cannot report itself.

#include "ui_freeze_question.h"
#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/unique_temp_dir.h"
#include "freeze_report.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

#if defined(__linux__) && defined(__GLIBC__)
#include <cstdlib>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

using helix::freeze_report::PresentFailureWatch;

TEST_CASE("A run of failed frames is a freeze once it has lasted, reported once", "[freeze]") {
    PresentFailureWatch watch;
    constexpr uint32_t kAfter = PresentFailureWatch::kReportAfterMs;

    CHECK_FALSE(watch.frame(true, 1000));
    CHECK_FALSE(watch.frame(true, 1000 + kAfter - 1));
    CHECK(watch.failing_ms(1000 + kAfter) == kAfter);
    CHECK(watch.frame(true, 1000 + kAfter));
    CHECK_FALSE(watch.frame(true, 1000 + 3 * kAfter));

    // One good frame ends the run, and the next is timed on its own.
    CHECK_FALSE(watch.frame(false, 50000));
    CHECK(watch.failing_ms(50000) == 0);
    CHECK_FALSE(watch.frame(true, 60000));
    CHECK_FALSE(watch.frame(true, 60000 + kAfter - 1));
    CHECK(watch.frame(true, 60000 + kAfter));

    // So does the background, even for a run already reported.
    constexpr uint32_t kBack = 3600000;
    watch.reset();
    CHECK(watch.failing_ms(kBack) == 0);
    CHECK_FALSE(watch.frame(true, kBack));
    CHECK_FALSE(watch.frame(true, kBack + kAfter - 1));
    CHECK(watch.frame(true, kBack + kAfter));
}

TEST_CASE("A freeze report says what stopped, where, and what came before", "[freeze]") {
    helix::freeze_report::Freeze freeze;
    freeze.what = "main loop stopped";
    freeze.stalled_ms = 20500;
    freeze.host_state = "started=true focus=true";
    freeze.loop_thread = {"S", "futex_wait"};
    freeze.stack = {"libc.so+0x10 (sem_wait)", "libSDL2.so+0x20"};
    freeze.log_tail = "last line";

    const std::string text = helix::freeze_report::compose(freeze, "2026-12-22T05:32:10Z");
    CHECK(text.find("2026-12-22T05:32:10Z: main loop stopped for 20500 ms") != std::string::npos);
    CHECK(text.find("host: started=true focus=true\n") != std::string::npos);
    CHECK(text.find("main loop thread: state=S wchan=futex_wait\n") != std::string::npos);
    CHECK(text.find("process thread: state=unknown wchan=none\n") != std::string::npos);
    CHECK(text.find("  #0 libc.so+0x10 (sem_wait)\n  #1 libSDL2.so+0x20\n") != std::string::npos);
    CHECK(text.find("log:\nlast line\n") != std::string::npos);
}

TEST_CASE_METHOD(LVGLUITestFixture, "A saved freeze is asked about once, at a quiet moment",
                 "[freeze]") {
    using helix::ui::freeze_question::Conditions;
    using helix::ui::freeze_question::poll;
    helix::test::ScopedTempDir dir("freeze_question");
    helix::ScopedEnv config_dir("HELIX_CONFIG_DIR", dir.path().c_str());
    REQUIRE(helix::freeze_report::save({}));

    const Conditions quiet{true, false, false};
    for (const Conditions& bad : {Conditions{false, false, false}, Conditions{true, true, false},
                                  Conditions{true, false, true}}) {
        CHECK_FALSE(poll(quiet));
        CHECK_FALSE(poll(bad));
    }
    CHECK(ModalStack::instance().empty());

    CHECK_FALSE(poll(quiet));
    CHECK(poll(quiet));
    REQUIRE_FALSE(ModalStack::instance().empty());
    Modal::hide(ModalStack::instance().top_dialog());
    process_lvgl(500);
    REQUIRE(ModalStack::instance().empty());

    // The next start: the report is still there for a bundle, the question is not.
    CHECK_FALSE(helix::freeze_report::load().empty());
    CHECK_FALSE(helix::freeze_report::unasked());
    CHECK_FALSE(poll(quiet));
    CHECK(poll(quiet));
    CHECK(ModalStack::instance().empty());
}

#if defined(__linux__) && defined(__GLIBC__)
namespace {

struct Parked {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<int> tid{0};
    bool release = false;
};

// Kept out of line so its frame has an address of its own to look for.
[[gnu::noinline]] int park_here(Parked& parked) {
    std::unique_lock<std::mutex> lock(parked.mutex);
    parked.tid.store(static_cast<int>(syscall(SYS_gettid)));
    parked.cv.wait(lock, [&] { return parked.release; });
    return parked.release ? 1 : 0;
}

/// The offset in "file+0x1a2b (symbol)", or 0.
uintptr_t offset_of(const std::string& frame) {
    const size_t plus = frame.find("+0x");
    return plus == std::string::npos ? 0 : std::strtoul(frame.c_str() + plus + 1, nullptr, 16);
}

} // namespace

TEST_CASE("The stack of a blocked thread names the function it is blocked in", "[freeze]") {
    Parked parked;
    std::atomic<int> returned{0};
    std::thread thread([&] { returned = park_here(parked); });
    while (parked.tid.load() == 0) {
        std::this_thread::yield();
    }
    // The mutex is free again only once the thread is inside the wait.
    { std::lock_guard<std::mutex> lock(parked.mutex); }

    const auto stack = helix::freeze_report::capture_stack(parked.tid.load());

    // The capture leaves the thread waiting as it was.
    CHECK(returned.load() == 0);
    {
        std::lock_guard<std::mutex> lock(parked.mutex);
        parked.release = true;
    }
    parked.cv.notify_all();
    thread.join();
    CHECK(returned.load() == 1);

    Dl_info info{};
    REQUIRE(dladdr(reinterpret_cast<void*>(&park_here), &info) != 0);
    const uintptr_t start =
        reinterpret_cast<uintptr_t>(&park_here) - reinterpret_cast<uintptr_t>(info.dli_fbase);
    constexpr uintptr_t kFunctionSpan = 1024;
    bool found = false;
    for (const auto& frame : stack) {
        const uintptr_t at = offset_of(frame);
        found = found || (at > start && at < start + kFunctionSpan);
    }
    INFO("frames: " << stack.size());
    CHECK(found);
}

#endif
