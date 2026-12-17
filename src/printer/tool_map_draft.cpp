// SPDX-License-Identifier: GPL-3.0-or-later

#include "tool_map_draft.h"

#include <algorithm>
#include <map>
#include <utility>

namespace helix::printer {

std::vector<int> canonical_endless_spool_groups(const std::vector<int>& group_ids) {
    const int n = static_cast<int>(group_ids.size());
    std::map<int, int> lowest_slot_of;
    for (int slot = 0; slot < n; ++slot) {
        const int id = group_ids[static_cast<size_t>(slot)];
        if (id >= 0 && lowest_slot_of.find(id) == lowest_slot_of.end()) {
            lowest_slot_of[id] = slot;
        }
    }
    std::vector<int> canonical(group_ids.size());
    for (int slot = 0; slot < n; ++slot) {
        const int id = group_ids[static_cast<size_t>(slot)];
        canonical[static_cast<size_t>(slot)] = id >= 0 ? lowest_slot_of[id] : slot;
    }
    return canonical;
}

std::vector<int> endless_spool_draft_vector(const EndlessSpoolConfig& config,
                                            EndlessSpoolEditability editability, int slot_count) {
    if (slot_count <= 0) {
        return {};
    }
    switch (editability) {
    case EndlessSpoolEditability::ReadOnly:
        return {};
    case EndlessSpoolEditability::PerSlot:
        return endless_spool_backup_edges(config, slot_count);
    case EndlessSpoolEditability::Group: {
        std::vector<int> ids(static_cast<size_t>(slot_count), -1);
        for (size_t g = 0; g < config.groups.size(); ++g) {
            for (const int member : config.groups[g].members) {
                if (member >= 0 && member < slot_count) {
                    ids[static_cast<size_t>(member)] = static_cast<int>(g);
                }
            }
        }
        return canonical_endless_spool_groups(ids);
    }
    }
    return {};
}

ToolMapDraft::ToolMapDraft(ToolMapState live, int slot_count, Rules rules)
    : base_(std::move(live)), current_(base_), rules_(rules), slot_count_(slot_count) {}

bool ToolMapDraft::push(ToolMapState next) {
    if (next == current_) {
        return false;
    }
    history_.push_back(current_);
    current_ = std::move(next);
    return true;
}

bool ToolMapDraft::assign_tool(int tool, int slot) {
    const int tools = static_cast<int>(current_.tool_to_slot.size());
    if (!rules_.tools_editable || tool < 0 || tool >= tools || slot < 0 || slot >= slot_count_) {
        return false;
    }
    ToolMapState next = current_;
    const int from = next.tool_to_slot[static_cast<size_t>(tool)];
    if (rules_.remap == ToolRemapShape::Swap) {
        for (int other = 0; other < tools; ++other) {
            if (other != tool && next.tool_to_slot[static_cast<size_t>(other)] == slot) {
                next.tool_to_slot[static_cast<size_t>(other)] = from;
                break;
            }
        }
    }
    next.tool_to_slot[static_cast<size_t>(tool)] = slot;
    return push(std::move(next));
}

bool ToolMapDraft::set_runout_partner(int slot, int partner) {
    const int n = static_cast<int>(current_.endless_spool.size());
    if (slot < 0 || slot >= n || partner == slot || partner < -1 || partner >= n) {
        return false;
    }
    ToolMapState next = current_;
    auto& es = next.endless_spool;
    switch (rules_.endless_spool) {
    case EndlessSpoolEditability::ReadOnly:
        return false;
    case EndlessSpoolEditability::PerSlot:
        es[static_cast<size_t>(slot)] = partner;
        break;
    case EndlessSpoolEditability::Group:
        // An id no slot carries (n + slot) takes the slot out on its own; the
        // canonical pass then renames every group by its lowest member, which
        // also renames the group the slot left when the slot was its lowest.
        es[static_cast<size_t>(slot)] = partner < 0 ? n + slot : es[static_cast<size_t>(partner)];
        es = canonical_endless_spool_groups(es);
        break;
    }
    return push(std::move(next));
}

bool ToolMapDraft::stage(const ToolMapState& defaults) {
    ToolMapState next = current_;
    if (rules_.tools_editable && defaults.tool_to_slot.size() == next.tool_to_slot.size() &&
        std::all_of(defaults.tool_to_slot.begin(), defaults.tool_to_slot.end(),
                    [this](int s) { return s >= 0 && s < slot_count_; })) {
        next.tool_to_slot = defaults.tool_to_slot;
    }
    if (rules_.endless_spool != EndlessSpoolEditability::ReadOnly &&
        defaults.endless_spool.size() == next.endless_spool.size()) {
        next.endless_spool = rules_.endless_spool == EndlessSpoolEditability::Group
                                 ? canonical_endless_spool_groups(defaults.endless_spool)
                                 : defaults.endless_spool;
    }
    return push(std::move(next));
}

bool ToolMapDraft::undo() {
    if (history_.empty()) {
        return false;
    }
    current_ = std::move(history_.back());
    history_.pop_back();
    return true;
}

} // namespace helix::printer
