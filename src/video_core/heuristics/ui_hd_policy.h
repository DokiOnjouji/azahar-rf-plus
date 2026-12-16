// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// The decisions of the HD font enhancement, ported from Azahar-RF-GP 1.1.0 (ui_hd.h).
//
// Above 1.5x resolution the UI text is drawn from low resolution glyph textures and goes soft under
// plain bilinear sampling. This policy picks, per draw, whether the draw is such text and which
// fragment shader variant reconstructs it. The decision is made per draw, never by texture address:
// a menu and a 3D object may share an atlas.
//
// Pure C++ with no Vulkan, OpenGL, RasterizerCache or PicaCore dependencies, for headless testing.

#pragma once

#include "common/common_types.h"

namespace VideoCore::UiHd {

/// The fragment shader variant a draw is given (the value of TextureConfig::ui_hd)
enum class Variant : u8 {
    /// No reconstruction: the texture is sampled as it always was
    Off = 0,
    /// Footprint-adaptive bilinear sampling, cheaper than the two below
    Adaptive = 2,
    /// Adaptive sampling plus the 50% coverage contour reconstructed from the source alphas
    Contour = 6,
    /// A Catmull-Rom alpha field fitted over the glyph, with the half-coverage isoline rasterized
    Glyph = 7,
};

/**
 * Isolated zero-cost draw classification and variant choice for the HD font enhancement.
 */
class UiHdPolicy {
public:
    struct Thresholds {
        /// Magnification below which the text already has the console's resolution: 1.5x, the
        /// smallest magnification the feature offers (in the renderer's 1/8 resolution steps).
        static constexpr u32 MIN_SCALE_EIGHTHS = 12;
        /// Textures smaller than this in either direction are icons or sprites, not text sheets.
        static constexpr u32 MIN_DIMENSION = 8;
        /// Largest alpha-mask texture considered: font sheets are commonly 1024x1024.
        static constexpr u32 MAX_ALPHA_DIMENSION = 1024;
        /// Largest colour texture considered: bigger colour sheets are usually background art.
        static constexpr u32 MAX_COLOR_DIMENSION = 512;
        /// Largest colour texture that gets the requested variant rather than the cheaper adaptive
        /// one: larger colour textures are more often scene art and full-screen effects.
        static constexpr u32 MAX_COLOR_ADAPTIVE_DIMENSION = 256;
        /// Smallest alpha-mask texture that may use the glyph field: below this the field has too
        /// few texels to fit, and small icons are better served by the contour path.
        static constexpr u32 MIN_GLYPH_DIMENSION = 256;
        /// Magnification at which the glyph field is offered: 2x, where a stroke is wide enough
        /// for the fitted field to reconstruct it.
        static constexpr u32 MIN_GLYPH_SCALE_EIGHTHS = 16;
    };

    struct Draw {
        /// The source texture's size in texels
        u32 width = 0;
        u32 height = 0;
        /// The renderer's resolution scale in eighths (8 = the console's own resolution)
        u32 scale_x_eighths = 0;
        u32 scale_y_eighths = 0;
        /// Only texture unit 0 samples a plain clamped single-level 2D texture of the game's own
        /// image (no mip level, not a render target, not sharing the target's view)
        bool single_plain_texture = false;
        bool clamped = false;
        /// The format holds only alpha (A4, A8, IA4, IA8), as font sheets usually do
        bool alpha_mask = false;
        /// The format holds colour with alpha (RGBA4, RGBA8, RGB5A1)
        bool color_with_alpha = false;
        /// The draw blends with source-over: the text is drawn over what is there
        bool source_over = false;
        /// Flat 2D drawing: no lighting, no depth write, no depth test, default fragment operation
        bool flat = false;
        /// The texture is the game's own image at the configure-time size and address, not a scaled
        /// or custom one, and the texture filtering the feature needs is off
        bool original = false;
        /// The format is a pure alpha mask (A4, A8)
        bool alpha_only = false;
    };

    /// The request the menu makes (0 off, 1 light, 2 balanced, 3 HD) as a shader variant
    static constexpr u8 Resolve(int level) {
        switch (level) {
        case 1:
            return static_cast<u8>(Variant::Adaptive);
        case 2:
            return static_cast<u8>(Variant::Contour);
        case 3:
            return static_cast<u8>(Variant::Glyph);
        default:
            return static_cast<u8>(Variant::Off);
        }
    }

    /// Whether a draw is text-like enough to be worth reconstructing at all
    static constexpr bool Eligible(const Draw& d) {
        if (!d.single_plain_texture || !d.clamped || !d.source_over || !d.flat || !d.original ||
            d.scale_x_eighths < Thresholds::MIN_SCALE_EIGHTHS ||
            d.scale_y_eighths < Thresholds::MIN_SCALE_EIGHTHS ||
            d.width < Thresholds::MIN_DIMENSION || d.height < Thresholds::MIN_DIMENSION) {
            return false;
        }
        // Large single-channel font sheets are common. Be stricter for colour sprites, which are
        // more easily confused with scene textures and full-screen effects.
        const u32 limit = d.alpha_mask ? Thresholds::MAX_ALPHA_DIMENSION
                                       : Thresholds::MAX_COLOR_DIMENSION;
        return (d.alpha_mask || d.color_with_alpha) && d.width <= limit && d.height <= limit;
    }

    /// The variant for the draw: 0 when nothing is reconstructed
    static constexpr u8 Select(u8 requested, const Draw& d) {
        if (!requested || !Eligible(d)) {
            return static_cast<u8>(Variant::Off);
        }
        // Alpha masks are common font sheets. Large colour textures are also used for background
        // art, so keep the cheaper Adaptive path for those.
        if (!d.alpha_mask && (d.width > Thresholds::MAX_COLOUR_ADAPTIVE_DIMENSION ||
                              d.height > Thresholds::MAX_COLOUR_ADAPTIVE_DIMENSION)) {
            return static_cast<u8>(Variant::Adaptive);
        }
        // Treat only atlas-sized pure alpha masks as candidate glyphs. For small icons, intensity
        // maps and colour art the contour path is the better fit.
        if (requested == static_cast<u8>(Variant::Glyph) &&
            (!d.alpha_mask || !d.alpha_only || d.width < Thresholds::MIN_GLYPH_DIMENSION ||
             d.height < Thresholds::MIN_GLYPH_DIMENSION ||
             d.scale_x_eighths < Thresholds::MIN_GLYPH_SCALE_EIGHTHS ||
             d.scale_y_eighths < Thresholds::MIN_GLYPH_SCALE_EIGHTHS)) {
            return static_cast<u8>(Variant::Contour);
        }
        return requested;
    }
};

} // namespace VideoCore::UiHd
