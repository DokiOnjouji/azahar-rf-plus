// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Runtime latch for the HD font enhancement policy (VideoCore::UiHd, heuristics/ui_hd_policy.h).
// The Android config loader stores the resolved menu level before the GPU is created.

#pragma once

#include <atomic>
#include "common/common_types.h"
#include "video_core/heuristics/ui_hd_policy.h"

namespace Vulkan::UiHd {

using Draw = VideoCore::UiHd::UiHdPolicy::Draw;

/// The resolved variant request, 0 when the feature is off or the level is unknown
inline std::atomic<u8> mode{0};

inline constexpr u8 Resolve(int level) {
    return VideoCore::UiHd::UiHdPolicy::Resolve(level);
}

inline constexpr bool Eligible(const Draw& d) {
    return VideoCore::UiHd::UiHdPolicy::Eligible(d);
}

inline constexpr u8 Select(u8 requested, const Draw& d) {
    return VideoCore::UiHd::UiHdPolicy::Select(requested, d);
}

} // namespace Vulkan::UiHd
