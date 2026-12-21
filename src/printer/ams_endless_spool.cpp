// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_endless_spool.cpp
 * @brief Backend-agnostic endless-spool model: restriction text, group
 *        construction, and the one group-to-edge projection.
 *
 * Nothing here touches a backend, a mutex or LVGL widgets, so it is directly
 * unit-testable. The projection in particular must exist exactly once: a
 * per-backend projection (a first-match loop, say) renders a 4-gate group as
 * four arbitrary arrows.
 */

#include "ams_types.h"
#include "lvgl.h"

#include <algorithm>
#include <map>
#include <string_view>

namespace helix::printer {

std::string endless_spool_restriction_text(EndlessSpoolRestriction restriction) {
    switch (restriction) {
    case EndlessSpoolRestriction::None:
        return {};
    case EndlessSpoolRestriction::FirmwareManaged:
        return lv_tr("The printer's firmware chooses where to switch on runout");
    case EndlessSpoolRestriction::NotReady:
        return lv_tr("Waiting for the filament system to report its state");
    case EndlessSpoolRestriction::PluginMissing:
        return lv_tr("No Endless Spool package is installed");
    case EndlessSpoolRestriction::PluginReadOnly:
        return lv_tr("Endless Spool is configured in its package, not from here");
    case EndlessSpoolRestriction::GroupsFollowSlots:
        return lv_tr("Groups follow each slot's material and color");
    }
    return {};
}

EndlessSpoolStatus endless_spool_status(const EndlessSpoolCapabilities& caps) {
    EndlessSpoolStatus out;

    // Unsupported says nothing. "Off" would be a lie of a different shape: a
    // printer without the mechanism is not a printer with it switched off.
    if (caps.availability == EndlessSpoolAvailability::Unsupported) {
        return out;
    }

    if (caps.availability == EndlessSpoolAvailability::RequiresPlugin) {
        out.kind = EndlessSpoolStatusKind::NeedsPlugin;
        if (!caps.provider.empty()) {
            // The backend knows the package by name, so name it - that is the
            // one thing the user can act on.
            out.text = lv_tr("Needs the {} package to switch spools");
            const auto pos = out.text.find("{}");
            if (pos != std::string::npos) {
                out.text.replace(pos, 2, caps.provider);
            }
        } else {
            // No backend populates provider in this state today (AD5X cannot
            // know whether you would install lessWaste or bambufy), so the
            // restriction text is what actually renders.
            out.text = endless_spool_restriction_text(caps.restriction);
            if (out.text.empty()) {
                out.text = lv_tr("No Endless Spool package is installed");
            }
        }
        return out;
    }

    switch (caps.enabled) {
    case EndlessSpoolEnabled::On:
        out.kind = EndlessSpoolStatusKind::On;
        out.text = lv_tr("Switches to another spool on runout");
        break;
    case EndlessSpoolEnabled::Off:
        out.kind = EndlessSpoolStatusKind::Off;
        out.text = lv_tr("Will not switch spools on runout");
        break;
    case EndlessSpoolEnabled::Unknown:
        out.kind = EndlessSpoolStatusKind::Unknown;
        out.text = lv_tr("Endless Spool state unknown");
        break;
    case EndlessSpoolEnabled::OnWithoutBackup:
        // The setting is on, so this is not Off - but as loaded right now the
        // runout would still stop the print, and saying "it will switch"
        // (the On sentence) is the false promise this state exists to retract.
        out.kind = EndlessSpoolStatusKind::OnWithoutBackup;
        out.text = caps.backup_loaded_only
                       ? lv_tr("Endless Spool is on, loaded spool has no backup")
                       : lv_tr("Endless Spool is on but no two slots hold matching filament, so "
                               "nothing will switch on runout");
        break;
    }

    // A proper noun needs no translation, so attributing the behaviour costs no
    // string. Empty for every backend that implements this itself.
    if (!caps.provider.empty()) {
        out.text += " (" + caps.provider + ")";
    }

    // Second line: why it is the way it is, or why you cannot change it here.
    // Both halves matter - "nothing will switch" without "and the firmware owns
    // that decision" is the greyed-control-with-no-explanation complaint.
    const std::string reason = endless_spool_restriction_text(caps.restriction);
    if (!reason.empty()) {
        out.text += "\n" + reason;
    }
    return out;
}

EndlessSpoolChip endless_spool_chip(EndlessSpoolStatusKind kind, const EndlessSpoolConfig& config,
                                    int slot_count,
                                    const std::function<std::string(int)>& lane_name) {
    EndlessSpoolChip chip;
    switch (kind) {
    case EndlessSpoolStatusKind::Hidden:
        return chip;
    case EndlessSpoolStatusKind::OnWithoutBackup:
        chip.shown = true;
        chip.text = lv_tr("No backup");
        chip.tone = EndlessSpoolChipTone::Warn;
        return chip;
    case EndlessSpoolStatusKind::Off:
        chip.shown = true;
        chip.text = lv_tr("Off");
        chip.tone = EndlessSpoolChipTone::Dim;
        return chip;
    case EndlessSpoolStatusKind::Unknown:
        chip.shown = true;
        chip.text = lv_tr("Unknown");
        chip.tone = EndlessSpoolChipTone::Dim;
        return chip;
    case EndlessSpoolStatusKind::NeedsPlugin:
        chip.shown = true;
        chip.text = lv_tr("Unavailable");
        chip.tone = EndlessSpoolChipTone::Dim;
        return chip;
    case EndlessSpoolStatusKind::On:
        break;
    }

    // U+00B7 joins lanes that stand in for each other, U+00BB points a hand-off:
    // both are in every text font's Latin-1 range.
    constexpr const char* kTogether = "\xC2\xB7";
    constexpr const char* kHandsOff = "\xC2\xBB";
    const auto in_range = [slot_count](int slot) { return slot >= 0 && slot < slot_count; };
    std::vector<std::string> pairings;
    // In ordered groups a lane names only its first successor. Unordered groups list
    // every member, so a hand-built config mixing both kinds may show more than
    // endless_spool_backup_for() picks.
    std::vector<bool> has_successor(slot_count > 0 ? static_cast<size_t>(slot_count) : 0, false);
    for (const auto& group : config.groups) {
        if (group.ordered) {
            for (size_t i = 0; i + 1 < group.members.size(); ++i) {
                const int from = group.members[i];
                const int to = group.members[i + 1];
                if (!in_range(from) || !in_range(to) || from == to ||
                    has_successor[static_cast<size_t>(from)]) {
                    continue;
                }
                has_successor[static_cast<size_t>(from)] = true;
                pairings.push_back(lane_name(from) + kHandsOff + lane_name(to));
            }
            continue;
        }
        std::vector<int> members;
        for (int member : group.members) {
            if (in_range(member)) {
                members.push_back(member);
            }
        }
        std::sort(members.begin(), members.end());
        members.erase(std::unique(members.begin(), members.end()), members.end());
        if (members.size() < 2) {
            continue;
        }
        std::string joined;
        for (int member : members) {
            joined += (joined.empty() ? "" : kTogether) + lane_name(member);
        }
        pairings.push_back(std::move(joined));
    }
    for (const auto& pairing : pairings) {
        chip.text += (chip.text.empty() ? "" : " ") + pairing;
    }
    if (chip.text.size() > kEndlessChipTextMax) {
        // Cut before a space or a U+00B7, never inside a separator or between a
        // hand-off's two lanes.
        constexpr std::string_view kMore = "...";
        size_t cut = 0;
        for (size_t i = 1; i + kMore.size() <= kEndlessChipTextMax; ++i) {
            if (chip.text[i] == ' ' || chip.text.compare(i, 2, kTogether) == 0) {
                cut = i;
            }
        }
        chip.text.resize(cut);
        chip.text += kMore;
    }
    chip.shown = !pairings.empty();
    return chip;
}

EndlessSpoolConfig endless_spool_config_from_edges(const std::vector<int>& edges) {
    EndlessSpoolConfig cfg;
    for (int slot = 0; slot < static_cast<int>(edges.size()); ++slot) {
        const int backup = edges[static_cast<size_t>(slot)];
        if (backup < 0 || backup == slot) {
            continue;
        }
        EndlessSpoolGroup group;
        group.members = {slot, backup};
        group.ordered = true;
        cfg.groups.push_back(std::move(group));
    }
    return cfg;
}

EndlessSpoolConfig endless_spool_config_from_groups(const std::vector<int>& group_ids) {
    // std::map, not unordered_map: the group order in the result is observable
    // (it drives the projection's iteration and any future group rendering), and
    // a stable ascending-by-id order is the one a reader can predict.
    std::map<int, std::vector<int>> by_id;
    for (int slot = 0; slot < static_cast<int>(group_ids.size()); ++slot) {
        const int id = group_ids[static_cast<size_t>(slot)];
        if (id < 0) {
            continue;
        }
        by_id[id].push_back(slot);
    }

    EndlessSpoolConfig cfg;
    for (auto& [id, members] : by_id) {
        // A group of one backs nothing up. Emitting it would make "is grouped"
        // and "has a backup" disagree, and Happy Hare hands us exactly this
        // shape: every ungrouped gate gets its own standalone id.
        if (members.size() < 2) {
            continue;
        }
        EndlessSpoolGroup group;
        group.id = id;
        group.members = std::move(members);
        group.ordered = false;
        cfg.groups.push_back(std::move(group));
    }
    return cfg;
}

std::vector<int> endless_spool_backup_edges(const EndlessSpoolConfig& cfg, int slot_count) {
    std::vector<int> edges(slot_count < 0 ? 0 : static_cast<size_t>(slot_count), -1);
    const auto in_range = [&edges](int slot) {
        return slot >= 0 && slot < static_cast<int>(edges.size());
    };

    // First group to give a slot a successor wins, so this agrees with
    // endless_spool_backup_for()'s single-slot walk. Neither builder can produce
    // a slot with two successors, but a hand-built config can, and the two
    // entry points must not disagree about it.
    const auto assign = [&](int from, int to) {
        if (in_range(from) && to >= 0 && from != to && edges[static_cast<size_t>(from)] < 0) {
            edges[static_cast<size_t>(from)] = to;
        }
    };

    for (const auto& group : cfg.groups) {
        if (group.ordered) {
            for (size_t i = 0; i + 1 < group.members.size(); ++i) {
                assign(group.members[i], group.members[i + 1]);
            }
            continue;
        }
        // Undirected: project the clique onto a ring, members[i] -> members[i+1]
        // and the last member back to the first. Every member hands off to
        // another member and following the edges visits the whole group, so no
        // member is privileged as everyone's backup.
        for (size_t i = 0; i < group.members.size(); ++i) {
            assign(group.members[i], group.members[(i + 1) % group.members.size()]);
        }
    }
    return edges;
}

int endless_spool_backup_for(const EndlessSpoolConfig& cfg, int slot) {
    if (slot < 0) {
        return -1;
    }
    // Same rules as endless_spool_backup_edges(), evaluated for one slot so the
    // caller does not have to know the system's slot count. The first group that
    // yields a successor wins - the same rule endless_spool_backup_edges() uses.
    for (const auto& group : cfg.groups) {
        const auto it = std::find(group.members.begin(), group.members.end(), slot);
        if (it == group.members.end()) {
            continue;
        }
        if (group.ordered) {
            const auto next = std::next(it);
            if (next != group.members.end()) {
                return *next;
            }
            continue; // Tail of an ordered chain has no successor.
        }
        // Same ring as endless_spool_backup_edges(): next member, wrapping.
        const auto pos = static_cast<size_t>(std::distance(group.members.begin(), it));
        const int next = group.members[(pos + 1) % group.members.size()];
        if (next != slot) {
            return next;
        }
    }
    return -1;
}

} // namespace helix::printer
