// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "display/lv_display_private.h"
#include "display_manager.h"
#include "lvgl_test_fixture.h"
#include "proc_comm.h"
#include "remote_screen_sink.h"
#include "splash_screen_manager.h"
#include "test_helpers/display_manager_test_access.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "../catch_amalgamated.hpp"

using namespace helix::application;

TEST_CASE("SplashScreenManager: no splash pid", "[splash][application]") {
    for (const pid_t pid : {0, -1}) {
        CAPTURE(pid);
        SplashScreenManager mgr;
        mgr.start(pid);
        REQUIRE_FALSE(mgr.has_exited());
        mgr.check_and_signal();
        REQUIRE(mgr.has_exited());
        mgr.check_and_signal();
        REQUIRE(mgr.has_exited());
    }
}

TEST_CASE("SplashScreenManager: waits for discovery before signaling", "[splash][application]") {
    SplashScreenManager mgr;
    mgr.start(999999); // no such process

    REQUIRE_FALSE(mgr.is_discovery_complete());
    REQUIRE(mgr.elapsed_ms() < SplashScreenManager::kDiscoveryTimeoutMs);
    REQUIRE_FALSE(mgr.ready_to_signal());
    mgr.check_and_signal();
    REQUIRE_FALSE(mgr.has_exited());
    REQUIRE_FALSE(mgr.needs_post_splash_refresh());
}

TEST_CASE("SplashScreenManager: one refresh after the splash exits", "[splash][application]") {
    SplashScreenManager mgr;
    REQUIRE_FALSE(mgr.needs_post_splash_refresh());
    mgr.start(0); // no splash: exits at once
    mgr.check_and_signal();
    REQUIRE(mgr.needs_post_splash_refresh());
    mgr.mark_refresh_done();
    REQUIRE_FALSE(mgr.needs_post_splash_refresh());
    mgr.mark_refresh_done();
    REQUIRE_FALSE(mgr.needs_post_splash_refresh());
}

TEST_CASE("SplashScreenManager: elapsed time advances with the clock", "[splash][application]") {
    SplashScreenManager mgr;
    mgr.start(999999); // no such process

    // elapsed_ms() gates the splash timeout: a stopped clock never dismisses a
    // splash on a printer whose discovery stalls.
    const int64_t before = mgr.elapsed_ms();
    REQUIRE(before >= 0);
    REQUIRE(before < 100);

    constexpr int kSleepMs = 120;
    std::this_thread::sleep_for(std::chrono::milliseconds(kSleepMs));

    const int64_t after = mgr.elapsed_ms();
    REQUIRE(after - before >= kSleepMs - 20);
    REQUIRE(after < SplashScreenManager::kDiscoveryTimeoutMs);
}

// A forked child leads its own session, so a kill aimed at the test binary's
// process group (a mutation cap, a sweep's shard timeout) never reaches it.
// It dies with its parent instead of pausing forever as an orphan.
static void die_with_parent(pid_t parent) {
#ifdef __linux__
    prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
    if (getppid() != parent) {
        _exit(0); // the parent died before the line above armed
    }
}

// Helper: fork a child that ignores SIGUSR1 but exits on SIGTERM.
// Resets all signal handlers and creates a new process group to avoid
// interfering with Catch2's signal handling in the parent.
static pid_t fork_sigusr1_ignoring_child() {
    const pid_t parent = getpid();
    pid_t pid = fork();
    if (pid == 0) {
        // New process group — signals to this PID won't propagate to parent
        setsid();
        die_with_parent(parent);
        // Reset inherited signal handlers (Catch2 installs its own)
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGUSR1, SIG_IGN);
        while (true) {
            pause();
        }
        _exit(0);
    }
    return pid;
}

// Helper: fork a child that exits cleanly on SIGUSR1
static pid_t fork_cooperative_child() {
    const pid_t parent = getpid();
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        die_with_parent(parent);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGUSR1, [](int) { _exit(0); });
        while (true) {
            pause();
        }
        _exit(0);
    }
    return pid;
}

// [slow]: waits out the real escalation timeout on a forked child.
TEST_CASE("SplashScreenManager: signal escalation kills stubborn splash",
          "[splash][application][slow]") {
    // Fork a child that ignores SIGUSR1 — simulates a stuck splash process
    pid_t child = fork_sigusr1_ignoring_child();
    REQUIRE(child > 0);

    // Small delay to ensure child is running
    usleep(50000); // 50ms

    SplashScreenManager mgr;
    mgr.start(child);
    mgr.on_discovery_complete();

    // This should: SIGUSR1 (ignored) → timeout → SIGTERM → child dies
    mgr.check_and_signal();

    REQUIRE(mgr.has_exited());

    // Verify child is actually dead
    usleep(100000); // 100ms grace
    int status = 0;
    pid_t result = waitpid(child, &status, WNOHANG);
    if (result == 0) {
        // Still alive somehow — force kill to not leak processes, then fail
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        FAIL("Splash process survived signal escalation");
    }
    // Child was reaped — either by SplashManager or by us, either way it's dead
    REQUIRE(result == child);
}

namespace {

class AlwaysActiveSink : public helix::RemoteScreenSink {
  public:
    bool start() override {
        return true;
    }
    void stop() override {}
    bool wants_frames() const override {
        return true;
    }
    void on_frame(const helix::RemoteScreenFrame&) override {}
    const char* name() const override {
        return "always-active";
    }
};

const SplashScreenManager* s_flush_observed_splash = nullptr;
int s_flushes_reaching_screen = 0;
int s_flushes_after_signal = 0;

void recording_flush_cb(lv_display_t* disp, const lv_area_t*, uint8_t*) {
    s_flushes_reaching_screen++;
    if (s_flush_observed_splash->has_exited()) {
        s_flushes_after_signal++;
    }
    lv_display_flush_ready(disp);
}

} // namespace

// fb0 is the remote screen, and the splash exits without clearing it. A flush reaches the
// recorder only once the real callback is back, and has_exited() flips as the signal goes out.
TEST_CASE_METHOD(
    LVGLTestFixture,
    "SplashScreenManager: a remote sink's handoff restores flush, repaints, then signals",
    "[splash][application]") {
    pid_t child = fork_cooperative_child();
    REQUIRE(child > 0);
    usleep(50000); // 50ms for child to set up signal handler

    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    const lv_display_flush_cb_t saved_flush_cb = disp->flush_cb;
    lv_display_set_flush_cb(disp, recording_flush_cb);

    DisplayManager display;
    DisplayManagerTestAccess::set_display(display, disp);
    display.remote_screen().add_sink(std::make_unique<AlwaysActiveSink>());

    SplashScreenManager splash;
    s_flush_observed_splash = &splash;
    s_flushes_reaching_screen = 0;
    s_flushes_after_signal = 0;
    splash.start(child);
    splash.begin_render_suppression(child);
    splash.on_discovery_complete();

    splash.run_handoff_frame(&display, 0);

    CHECK(s_flushes_reaching_screen > 0);
    CHECK(s_flushes_after_signal == 0);
    CHECK(splash.has_exited());

    waitpid(child, nullptr, 0);
    lv_display_set_flush_cb(disp, saved_flush_cb);
    DisplayManagerTestAccess::set_display(display, nullptr);
}

TEST_CASE("SplashScreenManager: cooperative splash exits on SIGUSR1", "[splash][application]") {
    // Fork a child that exits cleanly on SIGUSR1
    pid_t child = fork_cooperative_child();
    REQUIRE(child > 0);

    usleep(50000); // 50ms for child to set up signal handler

    SplashScreenManager mgr;
    mgr.start(child);
    mgr.on_discovery_complete();

    mgr.check_and_signal();

    REQUIRE(mgr.has_exited());

    // Reap the child
    int status = 0;
    pid_t result = waitpid(child, &status, WNOHANG);
    if (result == 0) {
        // Give a bit more time
        usleep(100000);
        result = waitpid(child, &status, WNOHANG);
    }
    if (result <= 0) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
    }
    // Process should have exited cleanly
    CHECK(result == child);
}

#ifdef __linux__
TEST_CASE("proc_comm_is matches a PID's exact process name", "[application][splash]") {
    char own[64] = {0};
    FILE* f = fopen("/proc/self/comm", "r");
    REQUIRE(f != nullptr);
    REQUIRE(fgets(own, sizeof(own), f) != nullptr);
    fclose(f);
    own[strcspn(own, "\n")] = '\0';

    CHECK(helix::proc_comm_is(getpid(), own));
    CHECK_FALSE(helix::proc_comm_is(getpid(), "helix-splash"));
    // A prefix of the real name is a different process.
    own[1] = '\0';
    CHECK_FALSE(helix::proc_comm_is(getpid(), own));
    CHECK_FALSE(helix::proc_comm_is(0, "init"));
    CHECK_FALSE(helix::proc_comm_is(-1, "init"));
}
#endif
