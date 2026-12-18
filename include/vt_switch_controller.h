// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// HelixScreen - VT switch decisions for the DRM backend (#955)

#pragma once

namespace helix {

/**
 * @brief What a VT switch needs from the terminal and from the display
 *
 * The terminal half issues the Linux VT ioctls. The display half stops and
 * restarts drawing and input and moves DRM master. Every call runs on the main
 * thread, from VtSwitchController.
 */
class VtSwitchOps {
  public:
    virtual ~VtSwitchOps() = default;

    /// VT_SETMODE VT_PROCESS: the kernel asks before switching away from this VT.
    virtual bool enter_process_mode() = 0;
    /// VT_SETMODE VT_AUTO: the kernel switches without asking.
    virtual void restore_auto_mode() = 0;
    /// VT_RELDISP 1: lets a switch away from this VT go ahead.
    virtual void allow_release() = 0;
    /// VT_RELDISP VT_ACKACQ: confirms this VT is back on screen.
    virtual void ack_acquire() = 0;

    /// Stops drawing and input, after the last frame's page flip has landed.
    virtual void suspend_display() = 0;
    /// Gives up DRM master so the console can drive the screen.
    virtual bool drop_master() = 0;
    /// Takes DRM master back. Fails while another client still holds it.
    virtual bool set_master() = 0;
    /// Sets the mode again, repaints the whole screen and restarts input.
    virtual void resume_display() = 0;
};

enum class VtState {
    Disabled,  ///< Not switching VTs: no VT, not permitted, or shut down
    Active,    ///< On screen, holding DRM master
    Releasing, ///< Handing the screen over (only inside service())
    Released,  ///< Another VT is on screen; nothing is drawn
    Acquiring, ///< Back on screen, waiting for DRM master
};

/// What a service() call changed, for the caller to follow up on.
enum class VtTransition {
    None,
    Released, ///< The screen was handed to another VT
    Acquired, ///< The screen is ours again and repaints on the next frame
};

/**
 * @brief The VT_PROCESS state machine, with the ioctls behind VtSwitchOps
 *
 * The signal handlers only record which signals arrived; service() acts on
 * them on the main thread. A release while Active suspends the display, drops
 * master and lets the switch go ahead, in that order. An acquire sets master,
 * acknowledges, then resumes. When master cannot be taken back yet the
 * controller waits in Acquiring and retries every kMasterRetryCalls service()
 * calls, with the display still suspended.
 *
 * Both signals can be pending at once when the user switches back and away
 * again between two calls. The one that applies to the current state runs
 * first, so the order the kernel sent them in is kept.
 */
class VtSwitchController {
  public:
    /// service() calls between master retries while Acquiring.
    static constexpr int kMasterRetryCalls = 8;

    explicit VtSwitchController(VtSwitchOps& ops) : ops_(ops) {}

    VtSwitchController(const VtSwitchController&) = delete;
    VtSwitchController& operator=(const VtSwitchController&) = delete;

    /// Asks the kernel for VT_PROCESS. Active on success, Disabled otherwise.
    bool start();

    /// Acts on the signals that arrived since the last call.
    VtTransition service(bool release_pending, bool acquire_pending);

    /// Lets a pending switch go ahead and hands the VT back to VT_AUTO.
    /// Touches only the terminal: it runs from the backend's destructor.
    void shutdown(bool release_pending);

    VtState state() const {
        return state_;
    }

    /// True while drawing to the screen and holding master is allowed.
    bool owns_display() const {
        return state_ == VtState::Active || state_ == VtState::Disabled;
    }

  private:
    VtTransition release();
    VtTransition acquire();
    VtTransition retry_master();

    VtSwitchOps& ops_;
    VtState state_ = VtState::Disabled;
    /// service() calls left before the next master retry while Acquiring.
    int retry_wait_ = 0;
    bool started_ = false;
};

} // namespace helix
