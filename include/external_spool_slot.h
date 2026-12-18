// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix::ui {

/// Slot sentinel meaning "the external / bypass spool", not an AMS lane. Every
/// backend that supports bypass reports it as current_slot == -2 (AFC from
/// bypass_state, Happy Hare from its selector, CFS from
/// derive_stock_bypass_locked), so it is the one negative slot that names a real
/// physical target rather than "nothing resolved".
inline constexpr int kExternalSpoolSlot = -2;

} // namespace helix::ui
