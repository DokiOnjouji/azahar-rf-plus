// Licensed under GPLv3 or any later version
#pragma once

namespace VideoCore {

/// Keep the PICA sprite prepass and Vulkan text rendering consistent.
struct SpritePolicy {
    struct Thresholds {
        /// A cubic footprint reaches two texels from an atlas edge.
        static constexpr unsigned CUBIC_RADIUS = 2;
        /// MMPX reads up to three texels away. The Sobel pass also needs the
        /// neighbouring bilinear footprint outside its two-texel stencil.
        static constexpr unsigned FILTER_RADIUS = 3;
        /// Bound CPU validation to 64 quads, matching the Vulkan draw rectangle scan.
        static constexpr unsigned MAX_BATCH_VERTICES = 384;
        /// PICA rotations by 90 degrees leave ~6e-7 of drift in clip space.
        static constexpr float AXIS_EPSILON = 0.00001f;
        /// Keep the reciprocal finite, including degenerate derivatives. A pixel
        /// at 16x zoom still has a full one-pixel transition.
        static constexpr float MIN_FOOTPRINT = 1.f / 16.f;
        /// One RGBA8 step keeps a nearly flat diagonal from amplifying noise.
        static constexpr float COLOR_STEP = 1.f / 255.f;
        /// Allow 1.5 pixels of local alpha variation. A subpixel limit left
        /// the 5x A4 edges softer than the old sampler. Flat fills stay unchanged.
        static constexpr float TEXT_EDGE_LIMIT = 1.5f;
        /// UI enhancement starts at 1.5x, expressed in eighths by the framebuffer.
        static constexpr unsigned MIN_SCALE = 12;
        /// Smallest native tiled texture on PICA.
        static constexpr unsigned MIN_SIDE = 8;
        /// Allow full guest atlas pages for masks and verified 2D rectangles.
        static constexpr unsigned MAX_ATLAS_SIDE = 1024;
    };

    // Clamp is common on translucent geometry too. Only a pure alpha mask can
    // sharpen text without a verified rectangle. IA4/IA8 also carry colour.
    template <typename Draw>
    static constexpr bool RequiresGeometry(const Draw& d) {
        return !d.alpha_only || !d.clamped;
    }

    template <typename Draw>
    static constexpr bool Eligible(const Draw& d, bool verified) {
        using T = Thresholds;
        return d.single_plain_texture && (verified || !RequiresGeometry(d)) && d.source_over &&
               (d.flat || (verified && d.overlay_candidate)) &&
               d.original && (d.alpha_mask || d.color_with_alpha) &&
               d.scale_x_eighths >= T::MIN_SCALE && d.scale_y_eighths >= T::MIN_SCALE &&
               d.width >= T::MIN_SIDE && d.height >= T::MIN_SIDE &&
               d.width <= T::MAX_ATLAS_SIDE && d.height <= T::MAX_ATLAS_SIDE;
    }

    static constexpr unsigned FilterRadius(bool cubic) {
        return cubic ? Thresholds::CUBIC_RADIUS : Thresholds::FILTER_RADIUS;
    }

    enum class AtlasSource { Regular, FilteredEdges, NativeOnly };

    // A filtered cell needs the original upload at internal seams. If the guest
    // combiner owns the second binding, use only the isolated original cell.
    static constexpr AtlasSource SelectAtlas(bool filtered_atlas, bool can_bind_base) {
        if (!filtered_atlas)
            return AtlasSource::Regular;
        return can_bind_base ? AtlasSource::FilteredEdges : AtlasSource::NativeOnly;
    }

    // An interpolating filter already smooths the cell interior. At a protected
    // edge use a clamped linear lookup instead of switching back to a blocky
    // source texel. Keep explicit sampler choices and palette filters intact.
    static constexpr bool SmoothBaseEdges(bool game_controlled, bool interpolating) {
        return game_controlled && interpolating;
    }

    // Forced linear already interpolates alpha. Limit its footprint even on
    // depth-writing layers. Adaptive modes must not introduce interpolation
    // where the alpha test decides which pixels write depth.
    template <typename Draw>
    static constexpr bool SampleBatch(const Draw& d, bool unlit, bool discard, bool stencil,
                                      bool already_filtered) {
        return d.single_plain_texture && d.original && unlit && !stencil &&
               (d.flat || (d.source_over && (already_filtered || !discard)));
    }

    // A replacement atlas already contains high-resolution coverage. Use the
    // derivative-based kernel only if the target can magnify it further.
    static constexpr bool MagnifiesAtlas(unsigned sx, unsigned sy, unsigned atlas_scale) {
        return sx > atlas_scale * 8 || sy > atlas_scale * 8;
    }

    static constexpr bool FlatDepth(bool write, bool test, bool always, bool stencil) {
        return !stencil && !write && (!test || always);
    }

    // A depth write flag may be left set on an unlit screen-space quad. With
    // comparisons disabled and no texture-dependent discard, changing colour
    // sampling cannot affect depth coverage. Require geometric proof separately.
    static constexpr bool OverlayCandidate(bool write, bool test, bool writable,
                                           bool discard, bool stencil) {
        return write && !test && !stencil && (!writable || !discard);
    }

    // Restrict contrast adjustment to the original clamped A4/A8 mask.
    // Repeated cells retain their pixel-coverage and atlas handling.
    template <typename Draw>
    static constexpr bool SharpenText(const Draw& draw) {
        return draw.alpha_only && draw.clamped;
    }

    // Single-fetch text and sharp sprites can use the same cell bounds.
    // Keep verified replacement glyphs on their own sampler.
    static constexpr bool BoundAsSprite(bool color_icon, bool single_fetch, bool replaced,
                                        bool smart_cell = false) {
        return !replaced && (color_icon || single_fetch || smart_cell);
    }
};

} // namespace VideoCore
