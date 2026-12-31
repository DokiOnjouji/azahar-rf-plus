// Licensed under GPLv3 or any later version
#pragma once

#include <cstdint>

namespace VideoCore {

// Android choice 5 is a composite setting. Only its base sampler reaches
// PICA, so the draw prepass, texture cache and sampler use the same footprint.
struct EnhancementPolicy {
    /// First free Android preference ID after the five original samplers (0–4).
    static constexpr int GP = 5;

    enum class Sprite : std::uint8_t { Off, Edge, Ravu, Pixel, Auto, ACNet, CuNNy };

    struct Mode {
        std::uint8_t font{};
        Sprite sprite{};
        bool isolate{true};
        bool enabled{};

        constexpr bool Sprites() const {
            return sprite != Sprite::Off;
        }
        constexpr bool UsesAtlas() const {
            return sprite == Sprite::Pixel || sprite == Sprite::Auto ||
                   sprite == Sprite::ACNet || sprite == Sprite::CuNNy;
        }
        constexpr bool Active() const {
            return font || Sprites();
        }
    };

    struct Preferences {
        int sampling{};
        int base{3};
        int font{3};
        int sprites{1};
        int ai{1};
        bool isolate{true};
    };

    // Resolve one legacy file at a time, before applying the next layer.
    // A saved level that was incompatible with the old sampler/filter only
    // seeds the new controls. It must not turn on an inactive preset.
    static constexpr Preferences Legacy(Preferences prefs, int sampling, bool smart,
                                        int level, bool filtered) {
        prefs.sampling = sampling;
        if (smart) {
            if (sampling != 1) {
                prefs.sampling = GP;
                prefs.base = sampling >= 2 && sampling <= 4 ? sampling : 3;
            }
        } else if (level >= 1 && level <= 6) {
            if (!filtered && sampling != 1)
                prefs.sampling = GP;
            prefs.base = sampling == 1 ? 3 : sampling;
            prefs.font = level < 3 ? 1 : 3;
            prefs.sprites = level < 3 ? 0 : level == 3 ? 2 : level == 4 ? 4 : 1;
            prefs.ai = level >= 5 ? level - 3 : 0;
        }
        return prefs;
    }

    struct Selection {
        int sampler{};
        Mode mode{};
    };

    static constexpr Selection Resolve(const Preferences& prefs, bool vulkan) {
        if (prefs.sampling != GP)
            return {prefs.sampling >= 0 && prefs.sampling <= 4 ? prefs.sampling : 0, {}};
        if (!vulkan)
            return {};
        const int base = prefs.base == 0 || (prefs.base >= 2 && prefs.base <= 4) ? prefs.base : 3;
        // Saved choice 2 (retired stroke reconstruction) keeps the original typeface.
        const std::uint8_t font = prefs.font == 3 ? 7 : (prefs.font == 1 || prefs.font == 2) ? 2 : 0;
        Sprite sprite = Sprite::Off;
        switch (prefs.sprites) {
        case 1:
            switch (prefs.ai) {
            case 1: sprite = Sprite::Auto; break;
            case 2: sprite = Sprite::ACNet; break;
            case 3: sprite = Sprite::CuNNy; break;
            default: sprite = Sprite::Edge; break;
            }
            break;
        case 2: sprite = Sprite::Edge; break;
        case 3: sprite = Sprite::Pixel; break;
        case 4: sprite = Sprite::Ravu; break;
        }
        return {base, {font, sprite, prefs.isolate, true}};
    }
};

} // namespace VideoCore
