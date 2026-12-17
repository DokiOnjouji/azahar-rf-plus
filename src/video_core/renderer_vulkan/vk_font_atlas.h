// Licensed under GPLv3 or any later version
#pragma once
#ifdef __ANDROID__

#include <future>
#include "video_core/heuristics/font_atlas_policy.h"
#include "video_core/renderer_vulkan/vk_texture_runtime.h"

namespace Memory {
class MemorySystem;
}

namespace Vulkan {

class FontAtlasCache {
    using Policy = VideoCore::FontAtlasPolicy;
    using T = Policy::Thresholds;

public:
    bool BackgroundInspection() const {
        return policy.Background();
    }
    bool NeedsInspection() const {
        return requested && !policy.Finished();
    }
    void Inspect(Memory::MemorySystem& memory);
    Surface* Lookup(Surface& source, Memory::MemorySystem& memory, u64 frame);
    void Poll(TextureRuntime& runtime, u64 frame);
    bool DrainDisabled();
    ~FontAtlasCache();

private:
    using Key = Policy::Key;
    void Retire(std::unique_ptr<Surface>& image);
    struct Result {
        Key key;
        std::size_t revision;
        std::vector<u8> alpha;
    };
    Policy policy;
    Policy::Cache cache;
    std::array<std::unique_ptr<Surface>, T::MAX_IMAGES> images;
    std::future<Result> pending;
    bool requested{};
    u64 last_request{};
};

} // namespace Vulkan
#endif
