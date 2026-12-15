// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// HD font enhancement (Azahar-RF-GP, commit df8cbb149).
//
// Above 1.5x resolution the UI text is drawn from low resolution glyph textures and goes soft
// under plain bilinear sampling. This picks, per draw, whether the draw is such text and which
// fragment shader variant reconstructs it (see pica_fs_config.h: TextureConfig::ui_hd).

#pragma once

#include <atomic>
#include <cstdint>

namespace Vulkan::UiHd {

// The Android config loader resolves per-title overrides before rendering starts.
// Keep the four menu levels independent of the fragment shader cache keys.
constexpr std::uint8_t Adaptive = 2;
inline std::atomic<std::uint8_t> mode{0};

constexpr std::uint8_t Resolve(int level) {
    switch (level) {
    case 1:
        return Adaptive; // Light
    case 2:
        return 6;        // Balanced
    case 3:
        return 7;        // HD
    default:
        return 0;        // Off, including invalid values
    }
}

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
};

constexpr bool Eligible(const Draw& d) {
    if (!d.single_plain_texture || !d.clamped || !d.source_over || !d.flat || !d.original ||
        d.scale_x_eighths < 12 || d.scale_y_eighths < 12 || d.width < 8 || d.height < 8) {
        return false;
    }
    // Large single-channel font sheets are common. Be stricter for colour sprites, which are
    // more easily confused with scene textures and full-screen effects.
    const auto limit = d.alpha_mask ? 1024u : 512u;
    return (d.alpha_mask || d.color_with_alpha) && d.width <= limit && d.height <= limit;
}

constexpr std::uint8_t Select(std::uint8_t requested, const Draw& d) {
    if (!requested || !Eligible(d))
        return 0;
    // Alpha masks are common font sheets. Large colour textures are also used
    // for background art, so keep the cheaper Beta 5 path for those.
    if (!d.alpha_mask && (d.width > 256 || d.height > 256))
        return Adaptive;
    // Treat only atlas-sized pure alpha masks as candidate glyphs. Preserve
    // the 4.0 selection for small icons, intensity maps and colour art.
    if (requested == 7 && (!d.alpha_mask || !d.alpha_only || d.width < 256 || d.height < 256 ||
                           d.scale_x_eighths < 16 || d.scale_y_eighths < 16))
        return 6;
    return requested;
}

} // namespace Vulkan::UiHd
