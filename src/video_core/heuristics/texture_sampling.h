// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include "common/settings.h"
#include "video_core/pica/regs_texturing.h"

namespace VideoCore::Sampling {
using Config = Pica::TexturingRegs::TextureConfig;
using Mode = Settings::TextureSampling;

constexpr Config::TextureFilter Resolve(Config::TextureFilter game, Mode mode) {
    return mode == Mode::NearestNeighbor ? Config::Nearest
         : mode == Mode::Linear          ? Config::Linear
                                         : game;
}

inline bool LinearFootprint(const Config& config) {
    const auto mode = Settings::values.texture_sampling.GetValue();
    return Resolve(config.mag_filter, mode) == Config::Linear ||
           Resolve(config.min_filter, mode) == Config::Linear;
}

// Shared by the draw prepass and the final sampler. A negative radius requires
// all outstanding regions. A sprite or HD override can still change the sampler.
constexpr int FetchRadius(bool mag_linear, bool min_linear, bool anisotropy, bool mipmapped,
                          bool wraps) {
    const bool linear = mag_linear || min_linear;
    return mipmapped || (anisotropy && mag_linear && min_linear) || (linear && wraps)
               ? -1
               : int(linear);
}

struct TexelInterval {
    u32 begin, end;
};

inline TexelInterval SampledAxis(float lo, float hi, float scale, u32 extent, int radius,
                                 Config::WrapMode wrap) {
    // Repeating at 1 can touch the opposite edge. A single interval cannot encode
    // both sides of the seam. Keep the existing narrow range away from that seam.
    if (wrap > Config::ClampToBorder && hi * scale >= static_cast<float>(extent)) {
        return {0, extent};
    }
    const u32 begin = static_cast<u32>(std::max(std::floor(lo * scale) - radius, 0.f));
    const u32 end = static_cast<u32>(std::ceil(hi * scale) + radius);
    if (!radius && begin == end && extent) {
        const u32 texel = std::min(begin, extent - 1);
        return {texel, texel + 1};
    }
    return {begin, end};
}

struct Vertex {
    float x, y, z, w;
    float u, v;
};

// Validate both triangles and the corner correspondence. A bounding box alone
// would also match diagonal strips, perspective quads and slanted decals.
inline bool IsSprite(const std::array<Vertex, 6>& points, u32 count, bool fan,
                     float left, float bottom, float right, float top) {
    const auto integral = [](float v) { return std::abs(v - std::round(v)) < 0.001f; };
    if ((count != 4 && count != 6) || !integral(left) || !integral(right) ||
        !integral(bottom) || !integral(top) || right - left < 0.999f || top - bottom < 0.999f) {
        return false;
    }

    const Vertex& first = points[0];
    float x = first.x, y = first.y;
    std::array<u32, 6> corners{};
    u32 mask = 0;
    for (u32 i = 0; i < count; ++i) {
        const auto& p = points[i];
        if (p.w != first.w || p.z != first.z || !std::isfinite(p.x) || !std::isfinite(p.y) ||
            !std::isfinite(p.z) || !std::isfinite(p.w) || p.w <= 0 ||
            (p.u != left && p.u != right) || (p.v != bottom && p.v != top)) {
            return false;
        }
        if (p.x != first.x) {
            if (x != first.x && x != p.x) {
                return false;
            }
            x = p.x;
        }
        if (p.y != first.y) {
            if (y != first.y && y != p.y) {
                return false;
            }
            y = p.y;
        }
        corners[i] = (p.u == right ? 1u : 0u) | (p.v == top ? 2u : 0u);
        mask |= 1u << corners[i];
    }
    if (mask != 15 || x == first.x || y == first.y) {
        return false;
    }
    bool normal = true, rotated = true;
    for (u32 i = 1; i < count; ++i) {
        const u32 screen = (points[i].x != first.x ? 1u : 0u) | (points[i].y != first.y ? 2u : 0u);
        const u32 uv = corners[i] ^ corners[0];
        normal &= screen == uv;
        rotated &= screen == ((uv >> 1) | ((uv & 1) << 1));
    }
    if (!normal && !rotated) {
        return false;
    }
    if (count == 4) {
        return (corners[fan ? 0 : 1] ^ corners[2]) == 3;
    }
    // The two missing corners must be opposite, so the triangles share a diagonal.
    const auto triangle = [&](u32 i) {
        return (1u << corners[i]) | (1u << corners[i + 1]) | (1u << corners[i + 2]);
    };
    const u32 a = triangle(0), b = triangle(3);
    return (a == 7 && b == 14) || (a == 14 && b == 7) ||
           (a == 11 && b == 13) || (a == 13 && b == 11);
}

} // namespace VideoCore::Sampling
