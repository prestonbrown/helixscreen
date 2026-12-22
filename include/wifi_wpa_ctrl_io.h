// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>

/// Requests on a wpa_supplicant control socket, waited with poll().
///
/// wpa_ctrl_request(), wpa_ctrl_pending() and wpa_ctrl_attach() wait with select(),
/// which writes past its fd_set for a socket numbered at or above FD_SETSIZE. These
/// keep their contracts on any descriptor; callers pass wpa_ctrl_get_fd().
namespace helix::wifi {

/// wpa_ctrl_request()'s reply wait.
constexpr int kWpaCtrlReplyTimeoutMs = 10000;

/// wpa_ctrl_fd_request()'s return when the request was never sent: the send
/// failed (errno says why), so the daemon cannot have it.
constexpr int kWpaCtrlNotSent = -3;

/// Sends @p cmd and waits for its reply, as wpa_ctrl_request() does with no msg_cb.
/// Unsolicited event datagrams ("<N>..." or "IFNAME=...") are dropped while waiting.
/// @param reply_len in: the size of @p reply; out: the reply's length.
/// @return 0 with a reply, -2 when none arrives within @p timeout_ms,
///         kWpaCtrlNotSent when the send failed, -1 on a wait or receive error.
int wpa_ctrl_fd_request(int fd, const char* cmd, size_t cmd_len, char* reply, size_t* reply_len,
                        int timeout_ms = kWpaCtrlReplyTimeoutMs);

/// 1 when a datagram (or an error) is waiting on @p fd, else 0: wpa_ctrl_pending().
int wpa_ctrl_fd_pending(int fd);

/// ATTACH (@p attach) or DETACH the connection from the event stream:
/// wpa_ctrl_attach() / wpa_ctrl_detach(). 0 on "OK\n", -1 on any other reply,
/// else wpa_ctrl_fd_request()'s error.
int wpa_ctrl_fd_attach(int fd, bool attach, int timeout_ms = kWpaCtrlReplyTimeoutMs);

} // namespace helix::wifi
