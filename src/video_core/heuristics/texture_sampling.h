// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include "common/settings.h"
#include "video_core/heuristics/sprite_policy.h"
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
                     float left, float bottom, float right, float top, bool emitted = false) {
    const auto integral = [](float v) { return std::abs(v - std::round(v)) < 0.001f; };
    // Accept texel edges or centres, never a mixture on one axis.
    const auto aligned = [&](float lo, float hi) {
        return (integral(lo) && integral(hi)) ||
               (integral(lo + .5f) && integral(hi + .5f));
    };
    if ((count != 4 && count != 6) || !aligned(left, right) || !aligned(bottom, top) ||
        right - left < 0.999f || top - bottom < 0.999f) {
        return false;
    }

    const Vertex& first = points[0];
    const float drift = emitted ? SpritePolicy::Thresholds::AXIS_EPSILON * first.w : 0.f;
    const auto different = [drift](float a, float b) { return std::abs(a - b) > drift; };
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
        if (different(p.x, first.x)) {
            if (x != first.x && different(x, p.x)) {
                return false;
            }
            x = p.x;
        }
        if (different(p.y, first.y)) {
            if (y != first.y && different(y, p.y)) {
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
        const u32 screen = (different(points[i].x, first.x) ? 1u : 0u) |
                           (different(points[i].y, first.y) ? 2u : 0u);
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

// Half-texel centres and integer edges map to the same half-open interval.
inline float CellStart(float x) {
    return std::floor(std::round(2.f * x) * .5f);
}
inline float CellEnd(float x) {
    return std::ceil(std::round(2.f * x) * .5f);
}

// Software vertex shading can combine many separate sprites into one triangle
// list. Check each pair in place. Never reuse one cell's bounds for another.
template <typename ReadVertex, typename VisitCell>
bool IsSpriteBatch(std::size_t count, float width, float height, ReadVertex read, VisitCell visit) {
    using T = SpritePolicy::Thresholds;
    if (!count || count > T::MAX_BATCH_VERTICES || count % 6)
        return false;
    for (std::size_t base = 0; base < count; base += 6) {
        std::array<Vertex, 6> points;
        float left = width, bottom = height, right = 0, top = 0;
        for (std::size_t i = 0; i < points.size(); ++i) {
            points[i] = read(base + i);
            const auto& p = points[i];
            if (!(p.u >= 0 && p.u <= width && p.v >= 0 && p.v <= height))
                return false;
            left = std::min(left, p.u);
            right = std::max(right, p.u);
            bottom = std::min(bottom, p.v);
            top = std::max(top, p.v);
        }
        if (!IsSprite(points, 6, false, left, bottom, right, top, true))
            return false;
        // IsSprite already proved integer edges or half-texel centres. Snap the
        // accepted drift before floor/ceil so 15.9999 cannot read the adjacent cell.
        visit(base, CellStart(left), CellStart(bottom), CellEnd(right) - 1.f, CellEnd(top) - 1.f);
    }
    return true;
}

} // namespace VideoCore::Sampling
