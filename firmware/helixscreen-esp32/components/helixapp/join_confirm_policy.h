// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// When a saved network that never joins brings the setup portal back. A network is "confirmed"
// once a join with its credentials has got an address; writing credentials clears that. Each boot
// on an unconfirmed saved network is counted as one that ended without a join until a join
// confirms it. Free of ESP-IDF so the host suite tests it; the NVS reads and writes live in
// wifi_backend_esp.cpp.

#include <cstdint>

namespace helix::esp::join_confirm {

/// Boots on an unconfirmed saved network that end without a join before the portal reopens.
constexpr uint32_t kBootsBeforePortal = 3;

struct BootDecision {
    bool open_portal = false;
    /// The count to store for the boots that ended without a join, this one included.
    uint32_t boots_without_join = 0;
};

/// @p ssid_saved: the "wifi" namespace holds an SSID. @p confirmed: a join with it has worked.
/// @p boots_without_join: the stored count from the boots before this one.
/// No saved network always opens the portal; a confirmed one never does, however long it takes
/// to join.
inline BootDecision decide_boot(bool ssid_saved, bool confirmed, uint32_t boots_without_join) {
    BootDecision d;
    if (!ssid_saved) {
        d.open_portal = true;
        return d;
    }
    if (confirmed) {
        return d;
    }
    d.open_portal = boots_without_join >= kBootsBeforePortal;
    d.boots_without_join = boots_without_join < UINT32_MAX ? boots_without_join + 1 : UINT32_MAX;
    return d;
}

/// What reading the "joined" flag returned.
enum class FlagRead { Value, NotFound, Error };

/// Whether the saved network counts as confirmed. A flag that cannot be read is unknown, not
/// unconfirmed: it reads as confirmed so the boot is not counted and the portal does not reopen
/// over a network that may work.
inline bool confirmed_from_flag_read(FlagRead read, uint8_t flag) {
    switch (read) {
    case FlagRead::Value:
        return flag != 0;
    case FlagRead::NotFound:
        return false;
    case FlagRead::Error:
        return true;
    }
    return true;
}

enum class Rollback { Erase, Restore };

/// What a failed portal join does to the "wifi" namespace. A portal that opened over a saved
/// network puts that network back; one that opened over none erases what the join wrote.
inline Rollback rollback_for(bool had_saved_network) {
    return had_saved_network ? Rollback::Restore : Rollback::Erase;
}

/// What closing the portal does to the "wifi" namespace. A join still pending at close would
/// resolve later against credentials the portal no longer guards, so the namespace goes back to
/// what the portal opened over now. No pending join leaves it as it is.
enum class CloseAction { None, Erase, Restore };

inline CloseAction close_action_for(bool join_pending, bool snapshot_taken,
                                    bool had_saved_network) {
    if (!join_pending) {
        return CloseAction::None;
    }
    if (snapshot_taken && rollback_for(had_saved_network) == Rollback::Restore) {
        return CloseAction::Restore;
    }
    return CloseAction::Erase;
}

enum class FlagWrite { Set, Erase, Leave };

/// How a restore writes the "joined" flag. A flag that could not be read stays unwritten: storing
/// a guess would turn "unknown" into a stored answer.
inline FlagWrite flag_write_for(bool confirmed, bool flag_readable) {
    if (!flag_readable) {
        return FlagWrite::Leave;
    }
    return confirmed ? FlagWrite::Set : FlagWrite::Erase;
}

} // namespace helix::esp::join_confirm
