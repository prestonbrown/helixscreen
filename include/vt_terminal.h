// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// HelixScreen - the Linux VT this process draws on, in VT_PROCESS mode (#955)

#pragma once

#include <string>

namespace helix {

/// The VT on screen now (VT_GETSTATE), or 0 when there is none to ask.
int foreground_vt();

/// The device node of VT @p vt: /dev/tty<vt>.
std::string vt_device_path(int vt);

/// Names the open VT fd the display has put in KD_GRAPHICS, or -1 once it is
/// back in KD_TEXT, for restore_text_console_after_crash().
void publish_graphics_console_fd(int fd) noexcept;

/// Puts the published VT back in KD_TEXT, so a crash does not leave its console
/// blank. Async-signal-safe: one ioctl on a stored fd, errno kept.
void restore_text_console_after_crash() noexcept;

/**
 * @brief The foreground VT, opened for the VT_PROCESS switch protocol
 *
 * open() binds to one numbered VT, the one the app started on. In VT_PROCESS mode the kernel
 * sends a release signal before switching away and an acquire signal after
 * switching back. The handlers only set a flag and call the wake function;
 * take_pending() hands the flags to the main thread.
 *
 * One instance per process: the signal handlers are process-wide.
 */
class VtTerminal {
  public:
    /// Async-signal-safe function that wakes the main loop.
    using WakeFn = void (*)() noexcept;

    VtTerminal() = default;
    ~VtTerminal();

    VtTerminal(const VtTerminal&) = delete;
    VtTerminal& operator=(const VtTerminal&) = delete;

    /// Opens VT @p vt. False, with the reason logged, when it is not a VT
    /// this process may control (SSH session, container, no permission).
    bool open(int vt);

    /// Installs the signal handlers, then asks for VT_PROCESS mode.
    bool enter_process_mode(WakeFn wake);
    void restore_auto_mode();
    void allow_release();
    void ack_acquire();

    struct Pending {
        bool release = false;
        bool acquire = false;
    };
    /// The signals that arrived since the last call, clearing them.
    static Pending take_pending();

  private:
    int fd_ = -1;
    bool process_mode_ = false;
};

} // namespace helix
