// Licensed under GPLv3 or any later version
#ifdef __ANDROID__

#include <chrono>
#include "common/cityhash.h"
#include "common/logging/log.h"
#include "core/memory.h"
#include "video_core/heuristics/font_atlas_policy.h"
#include "video_core/heuristics/sprite_content_policy.h"
#include "video_core/renderer_vulkan/ui_hd.h"
#include "video_core/renderer_vulkan/vk_cnn_atlas.h"
#include "video_core/texture/texture_decode.h"
#include "video_core/texture_filters/gp_cnn.h"

namespace Vulkan {

CnnAtlasCache::Work CnnAtlasCache::Infer(Policy::Key key, Policy::Request request,
                                        std::vector<u8> raw, bool verified) {
    using namespace VideoCore::Cnn;
    Work work{key, request, {}};
    if (!verified &&
        Common::CityHash64(reinterpret_cast<const char*>(raw.data()), raw.size()) != key.hash)
        return work;
    using Content = VideoCore::SpriteContentPolicy;
    using Route = Content::Route;
    // PICA and PixelFormat use the same indices for the guest texture formats.
    Pica::Texture::TextureInfo info{};
    info.width = key.width;
    info.height = key.height;
    info.format = static_cast<Pica::TexturingRegs::TextureFormat>(key.format);
    info.SetDefaultStride();
    for (const auto& c : request.missing.View()) {
        const unsigned w = c.right - c.left, h = c.top - c.bottom;
        std::vector<u8> rgba(w * h * 4);
        for (unsigned y = 0; y < h; ++y) {
            for (unsigned x = 0; x < w; ++x) {
                const auto color = Pica::Texture::LookupTexture(
                    raw.data(), c.left + x, key.height - c.top + y, info);
                auto* dst = rgba.data() + (y * w + x) * 4;
                dst[0] = color.x;
                dst[1] = color.y;
                dst[2] = color.z;
                dst[3] = color.w;
            }
        }
        // Run in the orientation the model was trained on. Vulkan stores row zero at v=0.
        const auto method = static_cast<UiHd::Sprite>(key.mode);
        auto route = method == UiHd::Sprite::Pixel ? Route::PixelArt :
                     method == UiHd::Sprite::ACNet ? Route::Lines : Route::Shaded;
        if (method == UiHd::Sprite::Auto) {
            route = Content::Classify(rgba, w, h, key.straight_alpha);
            work.routes |= 1u << static_cast<unsigned>(route);
        }
        const auto model = route == Route::Lines ? Model::ACNet : Model::CuNNy;
        auto pixels = route == Route::PixelArt ? Content::Scale2x(rgba, w, h)
                                              : Upscale(model, rgba, w, h, key.straight_alpha);
        const auto pitch = w * T::SCALE * 4;
        if (pixels.size() != pitch * h * T::SCALE)
            return work;
        for (unsigned y = 0; y < h * T::SCALE / 2; ++y)
            std::swap_ranges(pixels.begin() + y * pitch, pixels.begin() + (y + 1) * pitch,
                             pixels.end() - (y + 1) * pitch);
        work.pixels.emplace_back(std::move(pixels));
    }
    work.source = std::move(raw);
    return work;
}

Surface* CnnAtlasCache::Lookup(Surface& source, Memory::MemorySystem& memory, u64 frame, u8 mode, bool straight,
                               std::span<const Policy::Cell> cells) {
    const Policy::Key key{source.ui_source_hash, source.width, source.height,
                          static_cast<unsigned>(source.pixel_format), mode, straight};
    const auto request = policy.Lookup(key, cells, frame, pending.valid());
    if (request.action == Policy::Action::Bind) {
        if (!reported) {
            const auto method = static_cast<UiHd::Sprite>(mode);
            const auto* name = method == UiHd::Sprite::Auto ? "Smart" :
                               method == UiHd::Sprite::Pixel ? "Scale2x" :
                               method == UiHd::Sprite::ACNet ? "ACNet F8B4" : "CuNNy veryfast NVL";
            LOG_INFO(Render_Vulkan, "[UIHD] {} bound {}x{} -> {}x{}, {} sprites, straight alpha={}",
                     name, key.width,
                     key.height, key.width * T::SCALE, key.height * T::SCALE, cells.size(), straight);
            reported = true;
        }
        return images[request.slot].get();
    }
    if (request.action != Policy::Action::Generate)
        return nullptr;
    try {
        auto raw = std::move(snapshot);
        const bool verified = !raw.empty() && request.slot == snapshot_slot &&
                              policy.Matches(request.slot, key);
        if (!verified) {
            const auto size = key.width * key.height * source.GetFormatBpp() / 8;
            if (memory.PhysicalBytesFrom(source.addr) < size)
                return nullptr;
            const auto* src = memory.GpuRead(source.addr, size);
            if (!src)
                return nullptr;
            raw.assign(src, src + size);
        }
        // Only a successfully committed private copy can skip the worker's hash check.
        pending = std::async(std::launch::async, Infer, key, request, std::move(raw), verified);
    } catch (const std::exception&) {
        policy.Defer(frame);
    }
    return nullptr;
}

void CnnAtlasCache::Poll(TextureRuntime& runtime, u64 frame) {
    if (!pending.valid()) {
        policy.Expire(frame, [&](unsigned slot) { Retire(slot); });
        return;
    }
    if (pending.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
        return;
    Work work{};
    try {
        work = pending.get();
    } catch (const std::exception&) {
        discard = false;
        policy.Defer(frame);
        LOG_WARNING(Render_Vulkan, "[UIHD] Sprite inference failed, using direction reconstruction");
        return;
    }
    if (std::exchange(discard, false))
        return;
    auto& [key, request, pixels, routes, raw] = work;
    if (pixels.size() != request.missing.size) {
        policy.Defer(frame);
        return;
    }
    auto& image = images[request.slot];
    if (!policy.Matches(request.slot, key)) {
        VideoCore::SurfaceParams params{};
        params.width = key.width * T::SCALE;
        params.height = key.height * T::SCALE;
        params.pixel_format = VideoCore::PixelFormat::RGBA8;
        params.UpdateParams();
        try {
            runtime.ReserveUiRetirement(VideoCore::FontAtlasPolicy::Thresholds::MAX_IMAGES + 1);
        } catch (const std::bad_alloc&) {
            policy.Defer(frame);
            return;
        }
        auto next = Surface::TryCreateUiAtlas(runtime, params);
        if (!next) {
            policy.Defer(frame);
            return;
        }
        Retire(request.slot);
        image = std::move(next);
    }
    u32 size = 0;
    for (const auto& cell : pixels)
        size += static_cast<u32>(cell.size());
    const auto staging = runtime.FindStaging(size, true);
    auto dst = staging.mapped.begin();
    for (const auto& cell : pixels)
        dst = std::copy(cell.begin(), cell.end(), dst);
    image->UploadUiCells(request.missing, staging);
    policy.Commit(key, request, frame);
    snapshot = std::move(raw);
    snapshot_slot = request.slot;
    if (const auto first = routes & ~reported_routes) {
        using Route = VideoCore::SpriteContentPolicy::Route;
        const auto used = [first](Route r) { return (first & (1u << static_cast<unsigned>(r))) != 0; };
        LOG_INFO(Render_Vulkan, "[UIHD] Smart first upload: {} cells, {} bytes,{}{}{}",
                 request.missing.size, size,
                 used(Route::PixelArt) ? " Scale2x" : "", used(Route::Lines) ? " ACNet" : "",
                 used(Route::Shaded) ? " CuNNy" : "");
        reported_routes |= first;
    }
}

void CnnAtlasCache::Retire(unsigned slot) {
    if (slot == snapshot_slot) {
        std::vector<u8>().swap(snapshot);
        snapshot_slot = T::PAGES;
    }
    if (auto& image = images[slot]) {
        image->runtime.RetireUiAtlas(std::move(image->handles[Type::Base]));
        image.reset();
    }
}

void CnnAtlasCache::Reset() {
    discard = pending.valid();
    reported = false;
    reported_routes = 0;
    policy.Reset();
    for (unsigned i = 0; i < images.size(); ++i)
        Retire(i);
}

CnnAtlasCache::~CnnAtlasCache() {
    Reset();
}
} // namespace Vulkan
#endif
