// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix {

/**
 * @brief The tracked spool a lane holds: a Spoolman spool, a spool of the printer's own
 *        registry, or none.
 *
 * The two ids number different spools, so at most one is ever set, and a registry id is
 * never compared with, stored as or sent as a Spoolman one.
 */
struct LinkedSpool {
    int spoolman_id = 0;    ///< Spoolman's id; 0 = not a Spoolman spool
    int local_spool_id = 0; ///< the registry's id; 0 = not a registry spool

    [[nodiscard]] static LinkedSpool spoolman(int id) {
        return {id > 0 ? id : 0, 0};
    }
    [[nodiscard]] static LinkedSpool local(int id) {
        return {0, id > 0 ? id : 0};
    }
    /// Whether the lane holds a tracked spool of either kind.
    [[nodiscard]] bool any() const {
        return spoolman_id > 0 || local_spool_id > 0;
    }
    bool operator==(const LinkedSpool& o) const {
        return spoolman_id == o.spoolman_id && local_spool_id == o.local_spool_id;
    }
    bool operator!=(const LinkedSpool& o) const {
        return !(*this == o);
    }
};

/// The link @p holder (a SlotInfo or FilamentSlotOverride) carries.
template <typename T> [[nodiscard]] LinkedSpool spool_link_of(const T& holder) {
    return holder.spoolman_id > 0 ? LinkedSpool::spoolman(holder.spoolman_id)
                                  : LinkedSpool::local(holder.local_spool_id);
}

/// Whether @p holder is linked to a tracked spool, whoever tracks it.
template <typename T> [[nodiscard]] bool has_tracked_spool(const T& holder) {
    return spool_link_of(holder).any();
}

/// Make @p link the one link @p holder carries. Every writer of a link goes through here, so
/// setting one kind always clears the other; a registry spool has none of Spoolman's other
/// ids.
template <typename T> void set_spool_link(T& holder, const LinkedSpool& link) {
    holder.spoolman_id = link.spoolman_id > 0 ? link.spoolman_id : 0;
    holder.local_spool_id =
        holder.spoolman_id == 0 && link.local_spool_id > 0 ? link.local_spool_id : 0;
    if (holder.local_spool_id > 0) {
        holder.spoolman_filament_id = 0;
        holder.spoolman_vendor_id = 0;
    }
}

} // namespace helix
