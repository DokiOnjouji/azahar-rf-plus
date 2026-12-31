// Licensed under GPLv3 or any later version
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace VideoCore {

// Stateless. Inspect one verified cell on a cache miss, never an entire sheet.
class SpriteContentPolicy {
    using Byte = std::uint8_t;
    using Pixel = std::array<Byte, 4>;

    static Pixel Read(std::span<const Byte> rgba, unsigned i) {
        const auto* p = rgba.data() + 4 * i;
        return {p[0], p[1], p[2], p[3]};
    }

public:
    enum class Route { PixelArt, Lines, Shaded };
    struct Thresholds {
        /// A 4-bit indexed sprite uses at most sixteen distinct colours.
        static constexpr unsigned PALETTE = 16;
        /// Keep palette reconstruction for small HUD icons up to one 64-square tile.
        static constexpr unsigned ICON_SIDE = 64;
        /// Require a majority or tie of flat horizontal/vertical pairs for line art.
        static constexpr unsigned FLAT_PERCENT = 50;
    };

    static Route Classify(std::span<const Byte> rgba, unsigned w, unsigned h, bool straight) {
        using T = Thresholds;
        std::array<Pixel, T::PALETTE> palette;
        unsigned colors = 0, pairs = 0, flat = 0;
        bool indexed = w <= T::ICON_SIDE && h <= T::ICON_SIDE;
        for (unsigned y = 0; y < h; ++y) {
            for (unsigned x = 0; x < w; ++x) {
                const unsigned i = y * w + x;
                const auto p = Read(rgba, i);
                if (straight && !p[3])
                    continue;
                if (indexed) {
                    const auto end = palette.begin() + colors;
                    if (p[3] != 255)
                        indexed = false;
                    else if (std::find(palette.begin(), end, p) == end) {
                        if (colors == T::PALETTE)
                            indexed = false;
                        else
                            palette[colors++] = p;
                    }
                }
                const auto compare = [&](Pixel other) {
                    if (straight && !other[3])
                        return;
                    ++pairs;
                    flat += p == other;
                };
                if (x)
                    compare(Read(rgba, i - 1));
                if (y)
                    compare(Read(rgba, i - w));
            }
        }
        if (pairs && flat * 100 < pairs * T::FLAT_PERCENT)
            return Route::Shaded;
        return indexed && colors > 1 ? Route::PixelArt : Route::Lines;
    }

    // Scale2x selects existing colours at corners. Preserve coverage exactly
    // so an icon cannot acquire a fringe from neighbouring transparent texels.
    static std::vector<Byte> Scale2x(std::span<const Byte> rgba, unsigned w, unsigned h) {
        std::vector<Byte> out(rgba.size() * 4);
        for (unsigned y = 0; y < h; ++y) {
            for (unsigned x = 0; x < w; ++x) {
                const unsigned i = y * w + x;
                const auto p = Read(rgba, i);
                const auto n = y ? Read(rgba, i - w) : p;
                const auto s = y + 1 < h ? Read(rgba, i + w) : p;
                const auto l = x ? Read(rgba, i - 1) : p;
                const auto r = x + 1 < w ? Read(rgba, i + 1) : p;
                const bool corner = p[3] && n != s && l != r;
                const auto put = [&](unsigned dx, unsigned dy, Pixel a, Pixel b) {
                    const auto& color = corner && a[3] && a == b ? a : p;
                    const auto index = ((2 * y + dy) * 2 * w + 2 * x + dx) * 4;
                    std::copy(color.begin(), color.end(), out.begin() + index);
                };
                put(0, 0, n, l);
                put(1, 0, n, r);
                put(0, 1, s, l);
                put(1, 1, s, r);
            }
        }
        return out;
    }
};

} // namespace VideoCore
