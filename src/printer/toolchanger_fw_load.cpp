// SPDX-License-Identifier: GPL-3.0-or-later

#include "toolchanger_fw_load.h"

#include "mount_feed_sequence.h"

#include <algorithm>

namespace helix::toolchanger_addon {

FwLoadEvent parse_fw_load_line(const std::string& line) {
    if (line.find("action:prompt") != std::string::npos) {
        return FwLoadEvent::None;
    }
    if (line.find("Temperature normalization completed") != std::string::npos) {
        return FwLoadEvent::Heated;
    }
    if (line.find("Waiting for temperature normalization") != std::string::npos) {
        return FwLoadEvent::Heating;
    }
    if (line.find("Grab attempt for T") != std::string::npos ||
        line.find("_T_IN") != std::string::npos) {
        return FwLoadEvent::Pick;
    }
    if (line.find("Unload attempt for T") != std::string::npos ||
        line.find("_T_OUT") != std::string::npos) {
        return FwLoadEvent::Dock;
    }
    return FwLoadEvent::None;
}

const char* fw_load_stage_label(FwLoadStage stage) {
    namespace mf = helix::mount_feed;
    switch (stage) {
    case FwLoadStage::Pick:
        return mf::step_label(mf::Step::Mount);
    case FwLoadStage::Heat:
        return mf::step_label(mf::Step::Heat);
    case FwLoadStage::Load:
        return "Load filament";
    case FwLoadStage::Dock:
        return "Dock tool";
    }
    return "";
}

AmsAction fw_load_stage_action(FwLoadStage stage) {
    namespace mf = helix::mount_feed;
    switch (stage) {
    case FwLoadStage::Pick:
        return mf::step_action(mf::Step::Mount);
    case FwLoadStage::Heat:
        return mf::step_action(mf::Step::Heat);
    case FwLoadStage::Load:
        return mf::step_action(mf::Step::Insert);
    case FwLoadStage::Dock:
        return AmsAction::UNLOADING;
    }
    return AmsAction::LOADING;
}

void FwLoadSteps::begin(bool tool_mounted) {
    active_ = true;
    index_ = -1;
    stages_.clear();
    if (!tool_mounted) {
        stages_.push_back(FwLoadStage::Pick);
    }
    stages_.insert(stages_.end(), {FwLoadStage::Heat, FwLoadStage::Load, FwLoadStage::Dock});
}

void FwLoadSteps::end() {
    active_ = false;
    index_ = -1;
    stages_.clear();
}

bool FwLoadSteps::apply(FwLoadEvent event) {
    if (!active_) {
        return false;
    }
    FwLoadStage reached;
    switch (event) {
    case FwLoadEvent::Pick:
        reached = FwLoadStage::Pick;
        break;
    case FwLoadEvent::Heating:
        reached = FwLoadStage::Heat;
        break;
    case FwLoadEvent::Heated:
        reached = FwLoadStage::Load;
        break;
    case FwLoadEvent::Dock:
        reached = FwLoadStage::Dock;
        break;
    case FwLoadEvent::None:
        return false;
    }
    const auto it = std::find(stages_.begin(), stages_.end(), reached);
    if (it == stages_.end()) {
        return false;
    }
    const int next = static_cast<int>(it - stages_.begin());
    if (next <= index_) {
        return false;
    }
    index_ = next;
    return true;
}

std::optional<AmsAction> FwLoadSteps::action() const {
    if (!active_ || index_ < 0) {
        return std::nullopt;
    }
    return fw_load_stage_action(stages_[static_cast<size_t>(index_)]);
}

} // namespace helix::toolchanger_addon
