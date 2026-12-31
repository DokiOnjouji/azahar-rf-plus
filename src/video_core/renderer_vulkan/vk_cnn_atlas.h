// Licensed under GPLv3 or any later version
#pragma once

#ifdef __ANDROID__
#include <future>
#include "video_core/heuristics/cnn_atlas_policy.h"
#include "video_core/renderer_vulkan/vk_texture_runtime.h"

namespace Memory {
class MemorySystem;
}

namespace Vulkan {

class CnnAtlasCache {
    using Policy = VideoCore::CnnAtlasPolicy;
    using T = Policy::Thresholds;

public:
    Surface* Lookup(Surface& source, Memory::MemorySystem& memory, u64 frame, u8 mode, bool straight,
                    std::span<const Policy::Cell> cells);
    void Poll(TextureRuntime& runtime, u64 frame);
    void Reset();
    ~CnnAtlasCache();

private:
    struct Work {
        Policy::Key key;
        Policy::Request request;
        std::vector<std::vector<u8>> pixels;
        unsigned routes{};
        std::vector<u8> source{};
    };
    static Work Infer(Policy::Key key, Policy::Request request, std::vector<u8> raw, bool verified);
    void Retire(unsigned slot);
    Policy policy;
    std::array<std::unique_ptr<Surface>, T::PAGES> images;
    std::future<Work> pending;
    // One verified guest snapshot (at most 1024x1024 RGBA8), moved to and
    // from the worker when another draw needs more cells of the same sheet.
    std::vector<u8> snapshot;
    unsigned snapshot_slot{T::PAGES};
    bool discard{};
    bool reported{};
    unsigned reported_routes{};
};
} // namespace Vulkan
#endif
