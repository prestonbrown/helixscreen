// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "android_render_scale.h"

namespace {

constexpr int kLogicalWidthMax = 1920;
constexpr float kCandidates[] = {1.0f, 1.5f, 2.0f, 3.0f, 4.0f};
constexpr float kNativeScaleMaxDpi = 225.0f;
constexpr float kHdpiScaleMaxDpi = 260.0f;

float minimum_scale_for(float ddpi) {
    if (ddpi > 0.0f && ddpi <= kNativeScaleMaxDpi)
        return 1.0f;
    if (ddpi > kNativeScaleMaxDpi && ddpi <= kHdpiScaleMaxDpi)
        return 1.5f;
    return 2.0f;
}

} // namespace

extern "C" int helix_android_logical_size(int native, float scale) {
    return static_cast<int>(static_cast<float>(native) / scale + 0.5f);
}

extern "C" float helix_android_render_scale(int native_w, float ddpi) {
    const float minimum = minimum_scale_for(ddpi);
    for (float s : kCandidates) {
        if (s >= minimum && helix_android_logical_size(native_w, s) < kLogicalWidthMax)
            return s;
    }
    return kCandidates[sizeof(kCandidates) / sizeof(kCandidates[0]) - 1];
}
