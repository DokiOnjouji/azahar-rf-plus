// Copyright 2023 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <cstring>
#include <vector>
#include "common/alignment.h"
#include "common/swap.h"
#include "video_core/rasterizer_cache/surface_params.h"
#include "video_core/rasterizer_cache/texture_codec.h"
#include "video_core/rasterizer_cache/utils.h"

namespace VideoCore {

u32 MipLevels(u32 width, u32 height, u32 max_level) {
    u32 levels = 1;
    while (width > 8 && height > 8) {
        levels++;
        width >>= 1;
        height >>= 1;
    }

    return std::min(levels, max_level + 1);
}

void EncodeTexture(const SurfaceParams& surface_info, PAddr start_addr, PAddr end_addr,
                   std::span<u8> source, std::span<u8> dest, bool convert) {
    const PixelFormat format = surface_info.pixel_format;
    const u32 func_index = static_cast<u32>(format);

    if (surface_info.is_tiled) {
        const MortonFunc SwizzleImpl =
            (convert ? SWIZZLE_TABLE_CONVERTED : SWIZZLE_TABLE)[func_index];
        if (SwizzleImpl) {
            SwizzleImpl(surface_info.width, surface_info.height, start_addr - surface_info.addr,
                        end_addr - surface_info.addr, source, dest);
            return;
        }
    } else {
        const LinearFunc LinearEncodeImpl =
            (convert ? LINEAR_ENCODE_TABLE_CONVERTED : LINEAR_ENCODE_TABLE)[func_index];
        if (LinearEncodeImpl) {
            // The image handed over begins with the row that start_addr lies in, not with
            // start_addr itself. (Luigi's Mansion 2 puts its picture together out of columns, and
            // after a save state was loaded one that began in the middle of a row was an image of
            // its own: what was read back from it came to lie that far beside its place in every
            // row, and the picture was shown wrapped round.)
            const u32 bytes_per_pixel = surface_info.GetFormatBpp() / 8;
            const u32 host_bytes_per_pixel = convert ? 4 : bytes_per_pixel;
            const u32 offset = start_addr - surface_info.addr;
            const u32 first_pixel = offset / bytes_per_pixel;
            const u32 lead = offset % bytes_per_pixel;
            const std::size_t source_offset = std::size_t{first_pixel} * host_bytes_per_pixel;
            if (source_offset >= source.size()) {
                return;
            }
            source = source.subspan(source_offset);
            if (lead == 0 && dest.size() % bytes_per_pixel == 0) {
                LinearEncodeImpl(source, dest);
                return;
            }
            // Begins or ends inside a pixel
            std::vector<u8> pixels(Common::AlignUp(lead + dest.size(), bytes_per_pixel));
            LinearEncodeImpl(source, pixels);
            std::memcpy(dest.data(), pixels.data() + lead, dest.size());
            return;
        }
    }

    LOG_ERROR(HW_GPU, "Unimplemented texture encode function for pixel format = {}, tiled = {}",
              func_index, surface_info.is_tiled);
    UNIMPLEMENTED();
}

void DecodeTexture(const SurfaceParams& surface_info, PAddr start_addr, PAddr end_addr,
                   std::span<u8> source, std::span<u8> dest, bool convert) {
    const PixelFormat format = surface_info.pixel_format;
    const u32 func_index = static_cast<u32>(format);

    if (surface_info.is_tiled) {
        const MortonFunc UnswizzleImpl =
            (convert ? UNSWIZZLE_TABLE_CONVERTED : UNSWIZZLE_TABLE)[func_index];
        if (UnswizzleImpl) {
            UnswizzleImpl(surface_info.width, surface_info.height, start_addr - surface_info.addr,
                          end_addr - surface_info.addr, dest, source);
            return;
        }
    } else {
        const LinearFunc LinearDecodeImpl =
            (convert ? LINEAR_DECODE_TABLE_CONVERTED : LINEAR_DECODE_TABLE)[func_index];
        if (LinearDecodeImpl) {
            LinearDecodeImpl(source, dest);
            return;
        }
    }

    LOG_ERROR(HW_GPU, "Unimplemented texture decode function for pixel format = {}, tiled = {}",
              func_index, surface_info.is_tiled);
    UNIMPLEMENTED();
}

namespace {

[[nodiscard]] bool IsOverflowingETC1Block(u64 block) noexcept {
    if ((block & (1ULL << 33)) == 0) {
        return false;
    }
    const auto channel_overflows = [block](u32 shift) -> bool {
        const s32 base = static_cast<s32>((block >> (shift + 3)) & 0x1Fu);
        const s32 raw = static_cast<s32>((block >> shift) & 7u);
        const s32 delta = (raw >= 4) ? (raw - 8) : raw;
        return static_cast<u32>(base + delta) > 31u;
    };
    return channel_overflows(56) || channel_overflows(48) || channel_overflows(40);
}

} // namespace

bool HasOverflowingETC1Block(std::span<const u8> source) noexcept {
    const std::size_t block_count = source.size() / sizeof(u64);
    for (std::size_t i = 0; i < block_count; ++i) {
        u64 block;
        std::memcpy(&block, source.data() + i * sizeof(u64), sizeof(block));
        if (IsOverflowingETC1Block(block)) [[unlikely]] {
            return true;
        }
    }
    return false;
}

void TranscodeETC1(const SurfaceParams& surface_info, std::span<const u8> source,
                   std::span<u8> dest) {
    // The guest's tiles of 8x8 pixels come row by row from the top of the picture, and each is
    // four blocks of 4x4: top left, top right, bottom left, bottom right. A block read as a
    // little-endian number is the ETC1 block, whose bytes are in the other order, the most
    // significant first. The blocks go out row by row from the top as well.
    constexpr u32 TILE_SIZE = 32;
    const u32 tiles_x = surface_info.width / 8;
    const u32 blocks_x = surface_info.width / 4;
    if (tiles_x == 0) {
        return;
    }
    const u32 tiles = std::min<u32>(static_cast<u32>(source.size() / TILE_SIZE),
                                    tiles_x * (surface_info.height / 8));
    ASSERT(dest.size() >= std::size_t{tiles} * TILE_SIZE);
    for (u32 tile = 0; tile < tiles; tile++) {
        const u32 tile_x = tile % tiles_x;
        const u32 tile_y = tile / tiles_x;
        for (u32 i = 0; i < 4; i++) {
            u64 block;
            std::memcpy(&block, source.data() + tile * TILE_SIZE + i * 8, sizeof(block));
            // PICA200 only supports ETC1 and wraps 5-bit differential (base + delta) modulo 32.
            // Vulkan's ETC2_R8G8B8 decoder reinterprets overflowing differential blocks as ETC2
            // T/H/Planar mode, producing garbage colors. Convert any overflowing differential block
            // to ETC1 individual mode (diff=0) with the exact wrapped 5-bit target quantized to
            // nearest 4-bit, preserving tables, flip bit, and all 16 pixel indices.
            if (IsOverflowingETC1Block(block)) [[unlikely]] {
                const auto to_4bit = [](u32 v5) -> u64 { return (v5 * 15u + 15u) / 31u; };
                u64 new_colors = 0;
                for (const u32 shift : {56u, 48u, 40u}) {
                    const u32 base = static_cast<u32>((block >> (shift + 3)) & 0x1Fu);
                    const s32 raw = static_cast<s32>((block >> shift) & 7u);
                    const s32 delta = (raw >= 4) ? (raw - 8) : raw;
                    const u32 c2 = static_cast<u32>(static_cast<s32>(base) + delta) & 0x1Fu;
                    new_colors |= ((to_4bit(base) << 4) | to_4bit(c2)) << shift;
                }
                // Replace RGB header bytes [63:40] and clear diff bit [33]; keep tables, flip,
                // and pixel index bits untouched.
                block = (block & 0x000000FDFFFFFFFFULL) | new_colors;
            }
            block = Common::swap64(block);
            const u32 block_x = 2 * tile_x + (i & 1);
            const u32 block_y = 2 * tile_y + (i >> 1);
            std::memcpy(dest.data() + (std::size_t{block_y} * blocks_x + block_x) * 8, &block,
                        sizeof(block));
        }
    }
}

} // namespace VideoCore
