// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "nozzle_material_memory.h"

#include "json_utils.h"

namespace helix::ui {

namespace {

constexpr const char* kLastField = "last";
constexpr const char* kLoadedField = "loaded";
constexpr const char* kOutgoingField = "outgoing";
constexpr const char* kSlotField = "slot";
constexpr const char* kTempField = "temp_c";
constexpr const char* kNameField = "material";

nlohmann::json material_json(const PreheatTarget& m) {
    return nlohmann::json{{kTempField, m.temp_c}, {kNameField, m.material_name}};
}

std::optional<PreheatTarget> material_from(const nlohmann::json& j, const char* key) {
    const nlohmann::json* obj = json_util::find_object(j, key);
    if (!obj) {
        return std::nullopt;
    }
    const int temp = json_util::safe_int(*obj, kTempField, 0);
    if (temp <= 0) {
        return std::nullopt;
    }
    return PreheatTarget{temp, json_util::safe_string(*obj, kNameField)};
}

bool same_optional(const std::optional<PreheatTarget>& a, const std::optional<PreheatTarget>& b) {
    if (!a || !b) {
        return !a && !b;
    }
    return same_material(*a, *b);
}

} // namespace

bool same_material(const PreheatTarget& a, const PreheatTarget& b) {
    return a.temp_c == b.temp_c && a.material_name == b.material_name;
}

std::optional<PreheatTarget> hotter_material(const std::optional<PreheatTarget>& a,
                                             const std::optional<PreheatTarget>& b) {
    if (!a) {
        return b;
    }
    if (!b) {
        return a;
    }
    return b->temp_c > a->temp_c ? b : a;
}

std::optional<PreheatTarget> op_preheat_material(FilamentHeatOp op,
                                                 const std::optional<PreheatTarget>& lane,
                                                 const std::optional<PreheatTarget>& in_nozzle,
                                                 const std::optional<PreheatTarget>& outgoing) {
    const std::optional<PreheatTarget> melted = hotter_material(lane, in_nozzle);
    switch (op) {
    case FilamentHeatOp::Load:
    case FilamentHeatOp::Unload:
    case FilamentHeatOp::Extrude:
    case FilamentHeatOp::Retract:
        return melted;
    case FilamentHeatOp::Purge:
        return hotter_material(melted, outgoing);
    }
    return melted;
}

const NozzleMaterial* NozzleMaterialMemory::find(const std::string& heater) const {
    const auto it = heads_.find(heater);
    return it == heads_.end() ? nullptr : &it->second;
}

bool NozzleMaterialMemory::note_loaded(const std::string& heater, const PreheatTarget& material,
                                       int slot) {
    NozzleMaterial& head = heads_[heater];
    if (head.last && same_material(*head.last, material)) {
        const bool changed = !head.loaded || head.slot != slot;
        head.loaded = true;
        head.slot = slot;
        return changed;
    }
    const bool relabeled = head.last && head.loaded && slot >= 0 && head.slot == slot;
    if (!relabeled) {
        head.outgoing = hotter_material(head.outgoing, head.last);
    }
    head.last = material;
    head.loaded = true;
    head.slot = slot;
    return true;
}

bool NozzleMaterialMemory::note_unloaded(const std::string& heater) {
    const auto it = heads_.find(heater);
    if (it == heads_.end() || !it->second.loaded) {
        return false;
    }
    it->second.loaded = false;
    return true;
}

bool NozzleMaterialMemory::note_purged(const std::string& heater) {
    const auto it = heads_.find(heater);
    if (it == heads_.end() || !it->second.outgoing) {
        return false;
    }
    it->second.outgoing.reset();
    return true;
}

std::optional<PreheatTarget>
NozzleMaterialMemory::in_nozzle(const std::string& heater,
                                const std::optional<PreheatTarget>& firmware) const {
    if (firmware) {
        return firmware;
    }
    const NozzleMaterial* head = find(heater);
    return head && head->loaded ? head->last : std::nullopt;
}

std::string NozzleMaterialMemory::to_json() const {
    nlohmann::json root = nlohmann::json::object();
    for (const auto& [heater, head] : heads_) {
        nlohmann::json entry = {{kLoadedField, head.loaded}, {kSlotField, head.slot}};
        if (head.last) {
            entry[kLastField] = material_json(*head.last);
        }
        if (head.outgoing) {
            entry[kOutgoingField] = material_json(*head.outgoing);
        }
        root[heater] = std::move(entry);
    }
    return json_util::safe_dump(root);
}

NozzleMaterialMemory NozzleMaterialMemory::from_json(const std::string& text) {
    NozzleMaterialMemory memory;
    if (text.empty()) {
        return memory;
    }
    const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return memory;
    }
    for (const auto& [heater, entry] : root.items()) {
        if (!entry.is_object()) {
            continue;
        }
        NozzleMaterial head;
        head.last = material_from(entry, kLastField);
        head.outgoing = material_from(entry, kOutgoingField);
        head.loaded = head.last && json_util::safe_bool(entry, kLoadedField, false);
        head.slot = json_util::safe_int(entry, kSlotField, -1);
        if (head.last || head.outgoing) {
            memory.heads_[heater] = std::move(head);
        }
    }
    return memory;
}

bool NozzleMaterialMemory::operator==(const NozzleMaterialMemory& other) const {
    if (heads_.size() != other.heads_.size()) {
        return false;
    }
    for (const auto& [heater, head] : heads_) {
        const NozzleMaterial* theirs = other.find(heater);
        if (!theirs || theirs->loaded != head.loaded || theirs->slot != head.slot ||
            !same_optional(theirs->last, head.last) ||
            !same_optional(theirs->outgoing, head.outgoing)) {
            return false;
        }
    }
    return true;
}

} // namespace helix::ui
