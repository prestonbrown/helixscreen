// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "vt_switch_controller.h"

#include <spdlog/spdlog.h>

namespace helix {

bool VtSwitchController::start() {
    if (started_) {
        return state_ != VtState::Disabled;
    }
    started_ = true;
    if (!ops_.enter_process_mode()) {
        state_ = VtState::Disabled;
        return false;
    }
    state_ = VtState::Active;
    return true;
}

VtTransition VtSwitchController::service(bool release_pending, bool acquire_pending) {
    if (state_ == VtState::Disabled) {
        return VtTransition::None;
    }
    // A retry belongs to a later call than the acquire that failed.
    const bool was_acquiring = state_ == VtState::Acquiring;
    VtTransition result = VtTransition::None;
    const auto note = [&result](VtTransition t) {
        if (t != VtTransition::None) {
            result = t;
        }
    };

    if (state_ == VtState::Released) {
        // Back, then possibly away again before this call: acquire first.
        if (acquire_pending) {
            note(acquire());
        }
        if (release_pending) {
            note(release());
        }
    } else {
        if (release_pending) {
            note(release());
        }
        if (acquire_pending) {
            note(acquire());
        }
    }

    if (was_acquiring && state_ == VtState::Acquiring && !acquire_pending) {
        note(retry_master());
    }
    return result;
}

VtTransition VtSwitchController::release() {
    if (state_ == VtState::Released) {
        // The kernel still waits for an answer; this VT is already off screen.
        ops_.allow_release();
        return VtTransition::None;
    }
    const bool held_master = state_ == VtState::Active;
    state_ = VtState::Releasing;
    if (held_master) {
        ops_.suspend_display();
        if (!ops_.drop_master()) {
            spdlog::warn("[VtSwitch] Could not drop DRM master; switching away anyway");
        }
    }
    ops_.allow_release();
    state_ = VtState::Released;
    spdlog::info("[VtSwitch] Screen handed to another VT");
    return held_master ? VtTransition::Released : VtTransition::None;
}

VtTransition VtSwitchController::acquire() {
    if (state_ == VtState::Active) {
        // No switch away came first: nothing was given up, so nothing to take back.
        ops_.ack_acquire();
        return VtTransition::None;
    }
    const bool got_master = ops_.set_master();
    ops_.ack_acquire();
    if (!got_master) {
        if (state_ != VtState::Acquiring) {
            spdlog::warn("[VtSwitch] Back on screen, but DRM master is still held "
                         "elsewhere; retrying");
        }
        state_ = VtState::Acquiring;
        retry_wait_ = kMasterRetryCalls;
        return VtTransition::None;
    }
    ops_.resume_display();
    state_ = VtState::Active;
    spdlog::info("[VtSwitch] Screen back from another VT");
    return VtTransition::Acquired;
}

VtTransition VtSwitchController::retry_master() {
    if (--retry_wait_ > 0) {
        return VtTransition::None;
    }
    if (!ops_.set_master()) {
        retry_wait_ = kMasterRetryCalls;
        return VtTransition::None;
    }
    ops_.resume_display();
    state_ = VtState::Active;
    spdlog::info("[VtSwitch] DRM master taken back; screen restored");
    return VtTransition::Acquired;
}

void VtSwitchController::shutdown(bool release_pending) {
    if (state_ == VtState::Disabled) {
        return;
    }
    if (release_pending) {
        ops_.allow_release();
    }
    ops_.restore_auto_mode();
    state_ = VtState::Disabled;
}

} // namespace helix
