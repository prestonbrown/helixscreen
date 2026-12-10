// SPDX-License-Identifier: GPL-3.0-or-later
#include "layout_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix {

LayoutManager& LayoutManager::instance() {
    static LayoutManager instance;
    return instance;
}

void LayoutManager::init(int width, int height) {
    if (!override_name_.empty()) {
        type_ = name_to_type(override_name_);
    } else {
        type_ = detect(width, height);
    }
    name_ = type_to_name(type_);
    initialized_ = true;
    width_ = width;
    height_ = height;
    spdlog::info("LayoutManager: {}x{} -> layout '{}'{}", width, height, name_,
                 override_name_.empty() ? "" : " (override)");
}

void LayoutManager::set_override(const std::string& name) {
    if (name.empty()) {
        override_name_.clear();
        return;
    }
    // Normalize hyphens to underscores (CLI uses tiny-portrait, internal uses tiny_portrait)
    std::string normalized = name;
    std::replace(normalized.begin(), normalized.end(), '-', '_');
    // Validate the name by converting (logs warning if unknown)
    name_to_type(normalized);
    override_name_ = normalized;
}

LayoutType LayoutManager::type() const {
    return type_;
}

const std::string& LayoutManager::name() const {
    return name_;
}

bool LayoutManager::is_standard() const {
    return type_ == LayoutType::STANDARD;
}

std::vector<std::string> LayoutManager::variant_chain() const {
    switch (type_) {
    // Portrait sub-classes fall back to the shared portrait layer before base,
    // so they only need to carry entries that actually differ from portrait.
    case LayoutType::MICRO_PORTRAIT:
        return {"micro_portrait", "portrait"};
    case LayoutType::TINY_PORTRAIT:
        return {"tiny_portrait", "portrait"};
    case LayoutType::PORTRAIT:
        return {"portrait"};
    case LayoutType::ULTRAWIDE:
        return {"ultrawide"};
    case LayoutType::MICRO:
        return {"micro"};
    case LayoutType::TINY:
        return {"tiny"};
    case LayoutType::STANDARD:
    default:
        return {};
    }
}

bool is_ultrawide_aspect(int width, int height) {
    return height > 0 && width * 2 > height * 5;
}

LayoutType detect_layout_type(int width, int height) {
    float ratio = static_cast<float>(width) / static_cast<float>(height);
    int max_dim = std::max(width, height);
    int min_dim = std::min(width, height);

    if (max_dim <= 480) {
        // 480x272 class gets a dedicated layout target (e.g., Ender 3 V3 KE panel).
        if (min_dim <= 272) {
            return (width >= height) ? LayoutType::MICRO : LayoutType::MICRO_PORTRAIT;
        }
        return (width >= height) ? LayoutType::TINY : LayoutType::TINY_PORTRAIT;
    }
    if (is_ultrawide_aspect(width, height)) {
        return LayoutType::ULTRAWIDE;
    }
    if (ratio < 0.8f) {
        return LayoutType::PORTRAIT;
    }
    return LayoutType::STANDARD;
}

bool is_portrait_layout(LayoutType type) {
    return type == LayoutType::PORTRAIT || type == LayoutType::TINY_PORTRAIT ||
           type == LayoutType::MICRO_PORTRAIT;
}

LayoutChange classify_layout_change(LayoutType before, LayoutType after, bool tokens_moved,
                                    bool scale_moved) {
    if (is_portrait_layout(before) != is_portrait_layout(after)) {
        return LayoutChange::Rotation;
    }
    if (tokens_moved || scale_moved || before != after) {
        return LayoutChange::Restyle;
    }
    return LayoutChange::None;
}

LayoutType app_layout_type(int width, int height) {
    const LayoutManager& lm = LayoutManager::instance();
    return lm.is_initialized() ? lm.type() : detect_layout_type(width, height);
}

bool app_layout_is_portrait(int width, int height) {
    return is_portrait_layout(app_layout_type(width, height));
}

LayoutType LayoutManager::detect(int width, int height) const {
    return detect_layout_type(width, height);
}

const char* LayoutManager::type_to_name(LayoutType type) {
    switch (type) {
    case LayoutType::STANDARD:
        return "standard";
    case LayoutType::ULTRAWIDE:
        return "ultrawide";
    case LayoutType::PORTRAIT:
        return "portrait";
    case LayoutType::MICRO:
        return "micro";
    case LayoutType::MICRO_PORTRAIT:
        return "micro_portrait";
    case LayoutType::TINY:
        return "tiny";
    case LayoutType::TINY_PORTRAIT:
        return "tiny_portrait";
    }
    return "standard";
}

LayoutType LayoutManager::name_to_type(const std::string& name) {
    if (name == "standard")
        return LayoutType::STANDARD;
    if (name == "ultrawide")
        return LayoutType::ULTRAWIDE;
    if (name == "portrait")
        return LayoutType::PORTRAIT;
    if (name == "micro")
        return LayoutType::MICRO;
    if (name == "micro_portrait")
        return LayoutType::MICRO_PORTRAIT;
    if (name == "tiny")
        return LayoutType::TINY;
    if (name == "tiny_portrait")
        return LayoutType::TINY_PORTRAIT;

    spdlog::warn("LayoutManager: unknown layout name '{}', defaulting to standard", name);
    return LayoutType::STANDARD;
}

} // namespace helix
