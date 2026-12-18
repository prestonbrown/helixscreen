// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_vt_switch_controller.cpp
 * @brief The VT_PROCESS decisions behind Ctrl+Alt+Fn on the DRM backend (#955)
 */

#include "../../include/vt_switch_controller.h"
#include "../../include/vt_terminal.h"

#include <cerrno>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Records every call in order; master and VT_SETMODE answer from flags.
class FakeVtOps : public VtSwitchOps {
  public:
    std::vector<std::string> calls;
    bool process_mode_ok = true;
    bool master_available = true;

    bool enter_process_mode() override {
        calls.emplace_back("process_mode");
        return process_mode_ok;
    }
    void restore_auto_mode() override {
        calls.emplace_back("auto_mode");
    }
    void allow_release() override {
        calls.emplace_back("allow_release");
    }
    void ack_acquire() override {
        calls.emplace_back("ack_acquire");
    }
    void suspend_display() override {
        calls.emplace_back("suspend");
    }
    bool drop_master() override {
        calls.emplace_back("drop_master");
        return true;
    }
    bool set_master() override {
        calls.emplace_back("set_master");
        return master_available;
    }
    void resume_display() override {
        calls.emplace_back("resume");
    }
};

using Calls = std::vector<std::string>;

} // namespace

TEST_CASE("VtSwitch: refused VT_SETMODE leaves the controller doing nothing", "[vt_switch]") {
    FakeVtOps ops;
    ops.process_mode_ok = false;
    VtSwitchController vt(ops);

    REQUIRE_FALSE(vt.start());
    REQUIRE(vt.state() == VtState::Disabled);
    ops.calls.clear();

    REQUIRE(vt.service(true, true) == VtTransition::None);
    vt.shutdown(true);
    REQUIRE(ops.calls.empty());
    REQUIRE(vt.owns_display());
}

TEST_CASE("VtSwitch: release suspends, drops master, then lets the switch go", "[vt_switch]") {
    FakeVtOps ops;
    VtSwitchController vt(ops);
    REQUIRE(vt.start());
    ops.calls.clear();

    REQUIRE(vt.service(true, false) == VtTransition::Released);
    REQUIRE(ops.calls == Calls{"suspend", "drop_master", "allow_release"});
    REQUIRE(vt.state() == VtState::Released);
    REQUIRE_FALSE(vt.owns_display());
}

TEST_CASE("VtSwitch: acquire sets master, acknowledges, then repaints", "[vt_switch]") {
    FakeVtOps ops;
    VtSwitchController vt(ops);
    vt.start();
    vt.service(true, false);
    ops.calls.clear();

    REQUIRE(vt.service(false, true) == VtTransition::Acquired);
    REQUIRE(ops.calls == Calls{"set_master", "ack_acquire", "resume"});
    REQUIRE(vt.state() == VtState::Active);
    REQUIRE(vt.owns_display());
}

TEST_CASE("VtSwitch: master held elsewhere waits in Acquiring and retries", "[vt_switch]") {
    FakeVtOps ops;
    VtSwitchController vt(ops);
    vt.start();
    vt.service(true, false);
    ops.master_available = false;
    ops.calls.clear();

    REQUIRE(vt.service(false, true) == VtTransition::None);
    // The kernel gets its acknowledgement either way; the display stays suspended.
    REQUIRE(ops.calls == Calls{"set_master", "ack_acquire"});
    REQUIRE(vt.state() == VtState::Acquiring);
    REQUIRE_FALSE(vt.owns_display());

    // Retries come every kMasterRetryCalls calls, not on every main-loop pass.
    ops.calls.clear();
    for (int i = 1; i < VtSwitchController::kMasterRetryCalls; ++i) {
        vt.service(false, false);
    }
    REQUIRE(ops.calls.empty());
    REQUIRE(vt.service(false, false) == VtTransition::None);
    REQUIRE(ops.calls == Calls{"set_master"});

    ops.master_available = true;
    ops.calls.clear();
    for (int i = 1; i < VtSwitchController::kMasterRetryCalls; ++i) {
        vt.service(false, false);
    }
    REQUIRE(vt.service(false, false) == VtTransition::Acquired);
    REQUIRE(ops.calls == Calls{"set_master", "resume"});
    REQUIRE(vt.state() == VtState::Active);
}

TEST_CASE("VtSwitch: switching away while still Acquiring gives up nothing it lacks",
          "[vt_switch]") {
    FakeVtOps ops;
    VtSwitchController vt(ops);
    vt.start();
    vt.service(true, false);
    ops.master_available = false;
    vt.service(false, true);
    ops.calls.clear();

    REQUIRE(vt.service(true, false) == VtTransition::None);
    REQUIRE(ops.calls == Calls{"allow_release"});
    REQUIRE(vt.state() == VtState::Released);
}

TEST_CASE("VtSwitch: back and away again between two calls keeps the kernel's order",
          "[vt_switch]") {
    FakeVtOps ops;
    VtSwitchController vt(ops);
    vt.start();
    vt.service(true, false);
    ops.calls.clear();

    // Released: the acquire came first, then the next release.
    vt.service(true, true);
    REQUIRE(ops.calls == Calls{"set_master", "ack_acquire", "resume", "suspend", "drop_master",
                               "allow_release"});
    REQUIRE(vt.state() == VtState::Released);
}

TEST_CASE("VtSwitch: an acquire while Active is acknowledged and changes nothing", "[vt_switch]") {
    FakeVtOps ops;
    VtSwitchController vt(ops);
    vt.start();
    ops.calls.clear();

    REQUIRE(vt.service(false, true) == VtTransition::None);
    REQUIRE(ops.calls == Calls{"ack_acquire"});
    REQUIRE(vt.state() == VtState::Active);
}

TEST_CASE("VtSwitch: shutdown answers a pending release, then restores VT_AUTO", "[vt_switch]") {
    FakeVtOps ops;
    VtSwitchController vt(ops);
    vt.start();
    ops.calls.clear();

    vt.shutdown(true);
    REQUIRE(ops.calls == Calls{"allow_release", "auto_mode"});
    REQUIRE(vt.state() == VtState::Disabled);

    ops.calls.clear();
    vt.shutdown(false);
    REQUIRE(ops.calls.empty());
}

TEST_CASE("VtSwitch: shutdown while Released touches only the terminal", "[vt_switch]") {
    FakeVtOps ops;
    VtSwitchController vt(ops);
    vt.start();
    vt.service(true, false);
    ops.calls.clear();

    vt.shutdown(false);
    REQUIRE(ops.calls == Calls{"auto_mode"});
}

TEST_CASE("VtSwitch: the crash-time console restore keeps the interrupted errno", "[vt_switch]") {
    // A pipe is not a tty, so the ioctl fails and sets errno, as it can for real.
    int fds[2];
    REQUIRE(pipe(fds) == 0);
    publish_graphics_console_fd(fds[1]);

    errno = EINTR;
    restore_text_console_after_crash();
    const int after = errno;

    publish_graphics_console_fd(-1);
    close(fds[0]);
    close(fds[1]);
    REQUIRE(after == EINTR);
}
