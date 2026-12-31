// Licensed under GPLv3 or any later version
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "video_core/heuristics/enhancement_policy.h"
#include "video_core/heuristics/sprite_policy.h"

namespace Vulkan::UiHd {

#ifdef __ANDROID__
std::vector<std::uint8_t> DrawGlyphs(const std::u16string& text, int width, int height,
                                     bool fitted);
#endif

using Mode = VideoCore::EnhancementPolicy::Mode;
using Sprite = VideoCore::EnhancementPolicy::Sprite;
constexpr std::uint8_t Adaptive = 2;
inline std::atomic<Mode> mode{Mode{}};

// Decide per draw, never by texture address. A menu and a 3D object may share an atlas.
struct Draw {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t scale_x_eighths;
    std::uint32_t scale_y_eighths;
    bool single_plain_texture;
    bool clamped;
    bool alpha_mask;
    bool color_with_alpha;
    bool source_over;
    bool flat;
    bool original;
    bool alpha_only{};
    bool overlay_candidate{};
};

constexpr bool Eligible(const Draw& d, bool verified = false) {
    return VideoCore::SpritePolicy::Eligible(d, verified);
}

constexpr std::uint8_t Select(std::uint8_t requested, const Draw& d, bool verified = false) {
    if (!requested || !Eligible(d, verified))
        return 0;
    // A redraw that has no replacement yet uses the same edge sampler as Sharpen.
    if (!d.clamped || requested == 7)
        return Adaptive;
    // Alpha masks are common font sheets. Large colour textures are also used
    // for background art, so keep the cheaper Beta 5 path for those.
    if (!d.alpha_mask && (d.width > 256 || d.height > 256))
        return Adaptive;
    return requested;
}

} // namespace Vulkan::UiHd
