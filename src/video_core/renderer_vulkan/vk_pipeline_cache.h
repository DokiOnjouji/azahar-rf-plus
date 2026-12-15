// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <atomic>
#include <bitset>
#include <chrono>
#include <mutex>
#include <unordered_set>

#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_shader_disk_cache.h"
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/shader/generator/profile.h"
#include "video_core/shader/generator/shader_gen.h"

namespace Pica {
struct RegsInternal;
struct ShaderSetup;
} // namespace Pica

namespace Vulkan {

class Instance;
class Scheduler;
class RenderManager;
class DescriptorUpdateQueue;

enum class DescriptorHeapType : u32 {
    Buffer,
    Texture,
    Utility,
};

/**
 * Stores a collection of rasterizer pipelines used during rendering.
 */
class PipelineCache {
    static constexpr u32 NumRasterizerSets = 3;
    static constexpr u32 NumDescriptorHeaps = 3;
    static constexpr u32 NumDynamicOffsets = 3;

public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           RenderManager& renderpass_cache, DescriptorUpdateQueue& update_queue);
    ~PipelineCache();

    /// Acquires and binds a free descriptor set from the appropriate heap.
    vk::DescriptorSet Acquire(DescriptorHeapType type) {
        const u32 index = static_cast<u32>(type);
        const auto descriptor_set = descriptor_heaps[index].Commit();
        bound_descriptor_sets[index] = descriptor_set;
        return descriptor_set;
    }

    /// Sets the dynamic offset for the uniform buffer at binding
    void UpdateRange(u8 binding, u32 offset) {
        offsets[binding] = offset;
    }

    /// Loads the driver pipeline cache and the disk shader cache
    void LoadCache(const std::atomic_bool& stop_loading = std::atomic_bool{false},
                   const VideoCore::DiskResourceLoadCallback& callback = {});

    /// Switches the driver pipeline cache and the shader disk cache to the specified title
    void SwitchCache(u64 title_id, const std::atomic_bool& stop_loading = std::atomic_bool{false},
                     const VideoCore::DiskResourceLoadCallback& callback = {});

    /// Returns true when the emulator crashed the last time it loaded the caches of the title
    bool LoadCacheCrashed(u64 title_id) const;

    /// Binds a pipeline using the provided information
    /// `vertices` is for the log only: what a draw that had to wait was
    bool BindPipeline(PipelineInfo& info, bool wait_built = false, u32 vertices = 0);

    /// The two halves of BindPipeline, for a draw that is recorded later than it is put
    /// together (RasterizerVulkan::HeldDraw). What a draw is bound with besides its pipeline:
    /// the descriptor sets and the offsets into the uniform buffers.
    struct Bindings {
        std::array<vk::DescriptorSet, NumRasterizerSets> sets;
        std::array<u32, NumDynamicOffsets> offsets;
    };
    [[nodiscard]] Bindings CurrentBindings() const {
        return {bound_descriptor_sets, offsets};
    }
    /// The pipeline for the information with the shaders chosen now. Null if it is not built
    /// and was not to be waited for. Records nothing.
    /// `for_draw` false: the pipeline is asked for beside the draw's own (it is not a draw
    /// left out if it is not there yet)
    GraphicsPipeline* FindPipeline(PipelineInfo& info, bool wait_built, bool for_draw = true);
    /// Records the binding of a pipeline FindPipeline gave for that information
    void BindFound(GraphicsPipeline* pipeline, const PipelineInfo& info, const Bindings& bindings,
                   u32 vertices);

    Pica::Shader::Generator::ExtraVSConfig CalcExtraConfig(
        const Pica::Shader::Generator::PicaVSConfig& config);

    /// What a draw can do about its PICA vertex program: draw with the shader made from it, be
    /// left out while a worker writes that shader's source, or have its vertices shaded on
    /// the CPU (no shader can be made from the program)
    enum class VertexShaderUse { Usable, Pending, Unusable };

    /// Binds a PICA decompiled vertex shader. With `in_background` a shader that is new has
    /// its source written by a worker, and Pending is returned until that is done.
    VertexShaderUse UseProgrammableVertexShader(const Pica::RegsInternal& regs,
                                                Pica::ShaderSetup& setup,
                                                const VertexLayout& layout, bool wide_top_screen,
                                                bool in_background);

    /// Binds a passthrough vertex shader
    void UseTrivialVertexShader(bool wide_top_screen);

    /// Binds a PICA decompiled geometry shader
    bool UseFixedGeometryShader(const Pica::RegsInternal& regs);

    /// Binds a passthrough geometry shader
    void UseTrivialGeometryShader();

    /// The shader a stage is set to, as one of the Use... calls left it
    struct ChosenShader {
        Shader* shader{};
        u64 hash{};
    };
    [[nodiscard]] ChosenShader ChosenFor(Pica::Shader::Generator::ProgramType type) const {
        return {current_shaders[type], shader_hashes[type]};
    }
    /// Sets a stage to what ChosenFor gave earlier, without the looking up. Only while the
    /// shaders are still those of the same title (DiskCacheIdentity).
    void RestoreShader(Pica::Shader::Generator::ProgramType type, const ChosenShader& chosen) {
        current_shaders[type] = chosen.shader;
        shader_hashes[type] = chosen.hash;
    }
    [[nodiscard]] const void* DiskCacheIdentity() const {
        return curr_disk_cache.get();
    }

    /// Binds a fragment shader generated from PICA state
    /// depth_from_viewport: the caller maps depth through the viewport depth range, so the
    /// shader must not write depth (see Pica::Shader::GetViewportDepthRange).
    /// With `host_scissor` the scissor test, if it keeps what is inside its rectangle, is left
    /// to the scissor the pipeline is drawn with.
    /// color_unused: the draw writes no colour and no test reads it, so the shader need not
    /// compute it (see Pica::Shader::FSConfig::KeepDepthOnly)
    /// rows_from_top: a bit for each texture unit whose bound texture has its rows from the top
    /// (an ETC1 texture kept in its blocks); the shader turns t over for those units only
    /// own_pixel: a bit for each texture unit that reads the colour target at the fragment's own
    /// pixel; the shader reads the framebuffer for those (the pass has to have its colour
    /// attachment as an input, see RenderManager)
    void UseFragmentShader(const Pica::RegsInternal& regs, const Pica::Shader::UserConfig& user,
                           bool depth_from_viewport, bool host_scissor, bool color_unused,
                           u32 rows_from_top, u32 flat_zero = 0, u32 flat_one = 0,
                           u32 own_pixel = 0, u8 ui_hd = 0);

    /// Queries which channels need min/max blend emulation in the fragment shader
    void QueryBlendEmulation(const Pica::RegsInternal& regs, bool& rgb_emulation,
                             bool& alpha_emulation) const;

    /// Gets the current program ID
    u64 GetProgramID() const {
        return current_program_id;
    }

    void SetProgramID(u64 program_id) {
        current_program_id = program_id;
    }

    void SetAccurateMul(bool _accurate_mul) {
        profile.enable_accurate_mul = _accurate_mul;
    }

private:
    friend ShaderDiskCache;

    /// Loads the driver pipeline cache
    void LoadDriverPipelineDiskCache(const std::atomic_bool& stop_loading = std::atomic_bool{false},
                                     const VideoCore::DiskResourceLoadCallback& callback = {});

    /// Stores the generated pipeline cache
    void SaveDriverPipelineDiskCache();

    /// A pipeline that is not in the caches on disk yet was requested
    void NoteNewPipeline();

    /// Stores the driver's pipeline cache some time after new pipelines came up, on a worker.
    /// The cache is otherwise only stored when the emulation shuts down in an orderly way,
    /// which on Android is the exception: what the driver compiled would be compiled again in
    /// the next session.
    void SaveDriverPipelineDiskCacheWhenDue();

    /// Where pipelines go away (a save state is loaded, the game ends, another title's caches
    /// are taken): what the optimizer has not begun is taken off its list, and the pipeline it
    /// is at is waited for. Called after the pipeline workers are done, which add to that list.
    void EndOptimizerWork();

    /// Loads the shader disk cache
    void LoadDiskCache(const std::atomic_bool& stop_loading = std::atomic_bool{false},
                       const VideoCore::DiskResourceLoadCallback& callback = {});

    /// Switches the disk cache at runtime to use a different title ID
    void SwitchDiskCache(u64 title_id, const std::atomic_bool& stop_loading,
                         const VideoCore::DiskResourceLoadCallback& callback);

    /// Marks the cache of the title as being loaded. Returns true when the flag was created.
    bool SetCacheLoadFlag(u64 title_id);

    /// Clears the load flag of the title once the cached pipelines are built
    void QueueClearCacheLoadFlag(u64 title_id);

    /// Returns the path of the file that marks the caches of the title as being loaded
    std::string GetLoadFlagPath(u64 title_id) const;

    /// Builds the rasterizer pipeline layout
    void BuildLayout();

    /// Returns true when the disk data can be used by the current driver
    bool IsCacheValid(std::span<const u8> cache_data) const;

    /// Sets driver_identity and driver_key from what the driver says of itself and the content
    /// of its library
    void IdentifyDriver();

    /// The file of the title's driver pipeline cache for the driver in use
    std::string GetDriverCachePath(u64 program_id) const;

    /// The file of the title's driver pipeline cache from before the files were kept per driver
    std::string GetLegacyDriverCachePath(u64 program_id) const;

    /// Writes the driver's data headed by the driver's identity, through a file next to it that
    /// is moved into place. Returns true on success.
    bool WriteDriverCacheFile(const std::string& path, std::span<const u8> driver_data) const;

    /// Leaves the title the files of the drivers used last, MAX_DRIVER_CACHES of them, and of
    /// those none that was not used for a month
    void PruneDriverCaches(u64 program_id) const;

    /// Create pipeline cache directories. Returns true on success.
    bool EnsureDirectories() const;

    /// Returns the Vulkan shader directory
    std::string GetVulkanDir() const;

    /// Returns the pipeline cache storage dir
    std::string GetPipelineCacheDir() const;

    /// Returns the transferable shader dir
    std::string GetTransferableDir() const;

private:
    const Instance& instance;
    Scheduler& scheduler;
    RenderManager& renderpass_cache;
    DescriptorUpdateQueue& update_queue;

    Pica::Shader::Profile profile{};
    vk::UniquePipelineCache driver_pipeline_cache;
    /// Held while the driver's cache is replaced or written out
    std::mutex driver_cache_mutex;
    /// The size of the driver's cache as the file holds it: what was loaded from it or last
    /// written to it (under the mutex). A cache of that size is not written again.
    std::size_t driver_cache_stored_size{};
    /// The driver the driver's pipeline cache files are for, in full: what the driver says of
    /// itself (ids, version, pipeline cache UUID, name, build info) and the size and content hash
    /// of the library that builds the pipelines. It heads each file and must match in full for
    /// the file to be taken, so that two drivers that give the same version (or the same UUID)
    /// never get each other's data. Its hash names the files, one per driver and title, so that
    /// a change of driver no longer deletes the other driver's cache.
    std::string driver_identity;
    u64 driver_key{};
    /// Pipelines requested since the driver's cache was last stored, and when the first came
    u32 unsaved_pipelines{};
    std::chrono::steady_clock::time_point first_unsaved_pipeline{};
    vk::UniquePipelineLayout pipeline_layout;
    std::size_t num_worker_threads;
    Common::ThreadWorker pipeline_workers;
    /// Build the pipelines that a draw waits for, so that those never queue behind the rest
    Common::ThreadWorker urgent_pipeline_workers;
    Common::ThreadWorker shader_workers;
    /// Builds in one piece, at its leisure, the pipelines that were put together from parts
    Common::ThreadWorker pipeline_optimizer;
    PipelineInfo current_info{};
    GraphicsPipeline* current_pipeline{};
    /// The cache current_pipeline is from: it is only good for another draw while that is
    /// still the one in use
    const ShaderDiskCache* current_pipeline_cache{};
    std::array<DescriptorHeap, NumDescriptorHeaps> descriptor_heaps;
    std::array<vk::DescriptorSet, NumRasterizerSets> bound_descriptor_sets{};
    std::array<u32, NumDynamicOffsets> offsets{};

    std::array<u64, MAX_SHADER_STAGES> shader_hashes;
    std::array<Shader*, MAX_SHADER_STAGES> current_shaders;

public:
    /// For the log: pipelines bound, by what changed from the one bound before. A switch costs
    /// the GPU far more than a draw (on an A650 about 2 us at 400 MHz against 0.6), as the driver
    /// renews the state of every stage and loads the shaders' code again.
    struct SwitchCounts {
        u32 draws{};
        u32 switches{};
        /// Of the switches: both shaders the same (only fixed state differs), only the
        /// fragment shader new, only the vertex shader new, both new
        u32 same_shaders{};
        u32 new_fragment{};
        u32 new_vertex{};
        u32 both_new{};
        /// Of those with the same shaders, where the state differs: blending, attachments,
        /// vertex layout, rasterization, depth and stencil (a switch may count in several)
        std::array<u32, 5> state_differs{};
    };
    SwitchCounts TakeSwitchCounts() {
        return std::exchange(switch_counts, {});
    }

private:
    SwitchCounts switch_counts;
    StaticPipelineInfo last_bound_state{};

    /// The passthrough vertex shader, and the one for a top screen of another shape, by the ids
    /// pipelines know them by
    static constexpr u64 TRIVIAL_VERTEX_SHADER = 0;
    static constexpr u64 WIDE_TRIVIAL_VERTEX_SHADER = 1;
    Shader trivial_vertex_shader;
    Shader wide_trivial_vertex_shader;

    u64 current_program_id{0};
    std::vector<std::shared_ptr<ShaderDiskCache>> disk_caches;
    std::shared_ptr<ShaderDiskCache> curr_disk_cache{};

    std::unordered_set<u64> load_flag_titles;
};

} // namespace Vulkan
