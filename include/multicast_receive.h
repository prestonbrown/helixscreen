// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>

namespace helix {

/**
 * @brief Keeps the platform delivering inbound multicast while it lives
 *
 * Android drops multicast packets addressed to the device unless an app holds a
 * WifiManager.MulticastLock, so an mDNS browse there hears no answers. Every live hold
 * counts: the platform is asked to receive multicast when the first one is created and
 * released when the last one goes. Elsewhere nothing needs asking. Any thread.
 */
class MulticastReceiveHold {
  public:
    MulticastReceiveHold();
    ~MulticastReceiveHold();

    MulticastReceiveHold(const MulticastReceiveHold&) = delete;
    MulticastReceiveHold& operator=(const MulticastReceiveHold&) = delete;
};

/// Receives each change of "some hold is live", in order. The platform's own sink
/// unless a test installs one; an empty function restores it.
void set_multicast_receive_sink_for_test(std::function<void(bool wanted)> sink);

} // namespace helix
