// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <catch2/catch_test_macros.hpp>
#include "common/color.h"
#include "video_core/rasterizer_cache/surface_scale.h"

using Common::ResolutionScale;
using VideoCore::SurfaceScale;

namespace {

constexpr u32 LOWEST = ResolutionScale::STEPS;
constexpr u32 HIGHEST = 18 * ResolutionScale::STEPS;

/// Calls `func` with each scale a surface can have
void ForEachScale(auto&& func) {
    for (u32 steps = LOWEST; steps <= HIGHEST; steps++) {
        const auto res_scale = ResolutionScale::FromSteps(steps);
        func(SurfaceScale{res_scale, false, false});
        // Half of it only from twice the console's resolution on
        if (res_scale >= ResolutionScale::Whole(2)) {
            func(SurfaceScale{res_scale, true, true});
        }
    }
}

} // Anonymous namespace

TEST_CASE("SurfaceScale::X (a host pixel belongs to the guest pixel its centre is in)",
          "[video_core][surface_scale]") {
    ForEachScale([](const SurfaceScale& scale) {
        const double factor = scale.res_scale.Factor() / (scale.half_x ? 2.0 : 1.0);
        REQUIRE(scale.X(0u) == 0);
        for (u32 pixel = 0; pixel < 1024; pixel++) {
            const u32 first = scale.X(pixel);
            const u32 end = scale.X(pixel + 1);
            // Every guest pixel has host pixels of its own
            REQUIRE(first < end);
            REQUIRE(first + 0.5 >= pixel * factor);
            REQUIRE(first - 0.5 < pixel * factor);
            REQUIRE(scale.BorderX(pixel) == static_cast<float>(pixel * factor));
            REQUIRE(scale.GuestX(end) == pixel + 1);
            REQUIRE(scale.GuestRect({first, 1, end, 0}).left == pixel);
            REQUIRE(scale.GuestRect({first, 1, end, 0}).right == pixel + 1);
        }
    });
}

TEST_CASE("SurfaceScale::X (whole tiles take up whole host pixels)",
          "[video_core][surface_scale]") {
    ForEachScale([](const SurfaceScale& scale) {
        const u32 tile = scale.X(8u);
        for (u32 pixel = 0; pixel < 1024; pixel++) {
            for (const u32 tiles : {1, 3, 30, 64}) {
                REQUIRE(scale.X(pixel + 8 * tiles) == scale.X(pixel) + tile * tiles);
            }
        }
    });
}

TEST_CASE("SurfaceScale::X (before the first pixel)", "[video_core][surface_scale]") {
    ForEachScale([](const SurfaceScale& scale) {
        const s32 tile = scale.X(8);
        for (s32 pixel = -1024; pixel < 0; pixel++) {
            REQUIRE(scale.X(pixel) == scale.X(pixel + 1024) - 128 * tile);
        }
    });
}

TEST_CASE("SurfaceScale::Rect (whole factors)", "[video_core][surface_scale]") {
    for (u32 factor = 1; factor <= 18; factor++) {
        const SurfaceScale scale{ResolutionScale::Whole(factor)};
        for (u32 pixel = 0; pixel < 1024; pixel++) {
            REQUIRE(scale.X(pixel) == pixel * factor);
            REQUIRE(scale.GuestX(pixel * factor) == pixel);
        }
        for (u32 pixel = 0; pixel < 1024; pixel++) {
            REQUIRE(scale.GuestX(pixel) == (pixel + factor - 1) / factor);
            REQUIRE(scale.GuestRect({pixel, 0, pixel, 0}).left == pixel / factor);
        }
    }
}

TEST_CASE("ResolutionScale::Covering", "[common][resolution_scale]") {
    // The top screen in a window: as large as it takes to be no smaller than shown
    REQUIRE(ResolutionScale::Covering(1800, 400) == ResolutionScale::Closest(4.5f));
    REQUIRE(ResolutionScale::Covering(1416, 400) == ResolutionScale::Closest(3.75f));
    REQUIRE(ResolutionScale::Covering(1801, 400) == ResolutionScale::Closest(4.75f));
    REQUIRE(ResolutionScale::Covering(400, 400).IsNative());
    REQUIRE(ResolutionScale::Covering(100, 400).IsNative());
    REQUIRE(ResolutionScale::Covering(0, 400).IsNative());
}

TEST_CASE("ResolutionScale::Closest", "[common][resolution_scale]") {
    REQUIRE(ResolutionScale::Closest(5.f) == ResolutionScale::Whole(5));
    REQUIRE(ResolutionScale::Closest(4.6f).Factor() == 4.5f);
    REQUIRE(ResolutionScale::Closest(4.5f).RoundedUp() == 5);
    REQUIRE(ResolutionScale::Closest(5.f).RoundedUp() == 5);
    REQUIRE(ResolutionScale::Closest(0.3f).IsNative());
    REQUIRE(fmt::format("{} {}", ResolutionScale::Closest(4.75f), ResolutionScale::Whole(5)) ==
            "4.75 5");
}

TEST_CASE("Format reinterpretation bit-packing matches Common::Color codecs", "[video_core]") {
    // 1. RG8 -> D16 (vulkan_rg8_to_d16.frag)
    for (u32 d16 : {0u, 1u, 0x00FFu, 0x0100u, 0x1234u, 0xABCDu, 0xFFFFu}) {
        u8 bytes[2]{};
        Common::Color::EncodeD16(d16, bytes);
        const auto rg = Common::Color::DecodeRG8(bytes);
        const u32 reconstructed = (static_cast<u32>(rg.r()) << 8u) | static_cast<u32>(rg.g());
        REQUIRE(reconstructed == d16);
        // Round-trip via float unorm16 quantization
        const float f = static_cast<float>(reconstructed) / 65535.0f;
        const u32 quantized = static_cast<u32>(f * 65535.0f + 0.5f);
        REQUIRE(quantized == d16);
    }

    // 2. RGBA8 -> D24S8 (vulkan_rgba8_to_d24s8.frag)
    for (u32 depth : {0u, 1u, 0x0000FFu, 0x00FF00u, 0xFF0000u, 0x123456u, 0xABCDEFu, 0xFFFFFFu}) {
        for (u8 stencil : {u8{0}, u8{1}, u8{0x5Au}, u8{0xFFu}}) {
            u8 bytes[4]{};
            Common::Color::EncodeD24S8(depth, stencil, bytes);
            const auto rgba = Common::Color::DecodeRGBA8(bytes);
            const u32 d24 = (static_cast<u32>(rgba.g()) << 16u) |
                            (static_cast<u32>(rgba.b()) << 8u) | static_cast<u32>(rgba.a());
            const u8 s8 = rgba.r();
            REQUIRE(d24 == depth);
            REQUIRE(s8 == stencil);
            // Round-trip via float unorm24 quantization (FP32 has 24-bit mantissa -> <= 1 LSB)
            const float f = static_cast<float>(d24) / 16777215.0f;
            const u32 quantized = static_cast<u32>(f * 16777215.0f + 0.5f);
            REQUIRE(std::abs(static_cast<s64>(quantized) - static_cast<s64>(depth)) <= 1);
        }
    }

    // 3. RGBA4 -> RGB5A1 (vulkan_rgba4_to_rgb5a1.frag)
    for (u32 pattern : {0x0000u, 0x0001u, 0x000Fu, 0xF000u, 0x1234u, 0xA5A5u, 0xFFFFu}) {
        u8 bytes[2]{static_cast<u8>(pattern & 0xFFu), static_cast<u8>(pattern >> 8u)};
        const auto src = Common::Color::DecodeRGBA4(bytes);
        const auto dst_expected = Common::Color::DecodeRGB5A1(bytes);
        const u32 r4 = static_cast<u32>(static_cast<float>(src.r()) / 255.0f * 15.0f + 0.5f);
        const u32 g4 = static_cast<u32>(static_cast<float>(src.g()) / 255.0f * 15.0f + 0.5f);
        const u32 b4 = static_cast<u32>(static_cast<float>(src.b()) / 255.0f * 15.0f + 0.5f);
        const u32 a4 = static_cast<u32>(static_cast<float>(src.a()) / 255.0f * 15.0f + 0.5f);
        const u32 r5 = ((r4 << 1u) | (g4 >> 3u)) & 0x1Fu;
        const u32 g5 = ((g4 << 2u) | (b4 >> 2u)) & 0x1Fu;
        const u32 b5 = ((b4 << 3u) | (a4 >> 1u)) & 0x1Fu;
        const u32 a1 = a4 & 1u;
        REQUIRE(Common::Color::Convert5To8(static_cast<u8>(r5)) == dst_expected.r());
        REQUIRE(Common::Color::Convert5To8(static_cast<u8>(g5)) == dst_expected.g());
        REQUIRE(Common::Color::Convert5To8(static_cast<u8>(b5)) == dst_expected.b());
        REQUIRE(Common::Color::Convert1To8(static_cast<u8>(a1)) == dst_expected.a());
    }
}
