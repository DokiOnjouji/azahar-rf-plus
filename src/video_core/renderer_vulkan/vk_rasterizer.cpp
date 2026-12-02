// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <cmath>
#include "common/alignment.h"
#include "common/data_cache.h"
#include "common/hitch_tracker.h"
#include "common/literals.h"
#include "common/logging/log.h"
#include "common/math_util.h"
#include "common/microprofile.h"
#include "common/settings.h"
#include "common/trace_markers.h"
#include "core/core.h"
#include "core/loader/loader.h"
#include "core/memory.h"
#include "video_core/frame_state_dump.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_vulkan/pica_to_vk.h"
#include "video_core/renderer_vulkan/renderer_vulkan.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_timing.h"
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/texture/texture_decode.h"

namespace Vulkan {

namespace {

MICROPROFILE_DEFINE(Vulkan_VS, "Vulkan", "Vertex Shader Setup", MP_RGB(192, 128, 128));
MICROPROFILE_DEFINE(Vulkan_GS, "Vulkan", "Geometry Shader Setup", MP_RGB(128, 192, 128));
MICROPROFILE_DEFINE(Vulkan_Drawing, "Vulkan", "Drawing", MP_RGB(128, 128, 192));

using TriangleTopology = Pica::PipelineRegs::TriangleTopology;
using VideoCore::SurfaceType;

using namespace Common::Literals;
using namespace Pica::Shader::Generator;

constexpr u64 STREAM_BUFFER_SIZE = 64_MiB;
constexpr u64 UNIFORM_BUFFER_SIZE = 8_MiB;
constexpr u64 TEXTURE_BUFFER_SIZE = 2_MiB;

constexpr vk::BufferUsageFlags BUFFER_USAGE =
    vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eIndexBuffer;

struct DrawParams {
    u32 vertex_count;
    s32 vertex_offset;
    u32 binding_count;
    std::array<u32, 16> bindings;
    u16 in_guest_memory; ///< See RasterizerVulkan::bindings_in_guest_memory
    bool is_indexed;
};

} // Anonymous namespace

/// A draw put together and not recorded yet
struct RasterizerVulkan::HeldDraw {
    /// As it is drawn in the game's order. Of a draw whose depth is drawn first: with the
    /// depth test at "equal" and depth not written.
    PipelineInfo info{};
    GraphicsPipeline* pipeline{};
    /// For its depth alone, drawn before all of the run; no pipeline if it is not
    PipelineInfo first_info{};
    GraphicsPipeline* first_pipeline{};
    PipelineCache::Bindings bindings{};
    /// Its vertices: arrays the GPU shades, or shaded here and in the stream buffer
    bool accelerated{};
    DrawParams params{};
    IndexBinding index{};
    u32 stream_offset{};
    u32 stream_count{};
    /// Its shader reads the colour attachment at the pixel it writes to
    bool reads_target{};
};

struct RasterizerVulkan::DepthFirst {
    /// What is known of a target: whether its passes have runs worth it, and what the turns
    /// with and without came to
    struct Target {
        enum class State : u8 { Trying, On, Off };
        u64 framebuffer{};
        /// The viewport its draws have: a framebuffer can take passes of more than one kind (a
        /// buffer the game draws the top screen's scene into and, lower down, the bottom
        /// screen's sprites), and what is known of one says nothing of the other
        u64 area{};
        u64 frame{};
        /// Draws that depth can be drawn first for, in the frame under way and the one before
        u32 eligible{};
        u32 eligible_before{};
        /// (Off at first: a target is watched for a while before the turns are taken)
        State state{State::Off};
        u32 frames{};
        bool on_now{};
        bool decided_before{};
        bool decided_on{};
        /// Frames the decision holds: longer every time the turns find it does not pay
        u32 hold{WARM_FRAMES};
        /// The GPU's time for its passes in the turns, [1] with depth first, and how many
        std::array<u64, 2> time_ns{};
        std::array<u32, 2> passes{};
    };
    /// A run has to have this many such draws (in the frame before) to be worth the turns
    static constexpr u32 MIN_ELIGIBLE = 12;
    /// Frames a turn; frames of turns before the times are compared; frames to wait for the
    /// last times to come back from the GPU; passes each way that make a comparison; frames a
    /// decision holds before the turns are taken again
    static constexpr u32 TURN_FRAMES = 8;
    static constexpr u32 TRIAL_FRAMES = 4 * TURN_FRAMES;
    static constexpr u32 WAIT_FRAMES = 30;
    static constexpr u32 MIN_PASSES = 10;
    static constexpr u32 HOLD_FRAMES = 1200;
    static constexpr u32 LONGEST_HOLD = 16 * HOLD_FRAMES;
    /// Frames a new target is drawn as it is before the first turns: what a scene costs while
    /// it is being loaded says nothing
    static constexpr u32 WARM_FRAMES = 180;

    std::array<Target, 8> targets{};
    std::vector<HeldDraw> held;
    bool holding{};
    /// Checking aid (DepthFirstOrderLog): the draws of the pass under way, a letter each
    std::string order;
    // Of the draw being put together (Draw): whether its depth can be drawn first, whether it
    // ends a run, and what its fragment shader was chosen with
    bool eligible{};
    bool ends_run{};
    bool veils{};
    bool host_scissor{};

    /// The target if it is known, for a draw whose depth cannot be drawn first
    Target* Known(u64 framebuffer, u64 area, u64 frame) {
        for (Target& target : targets) {
            if (target.framebuffer == framebuffer && target.area == area) {
                if (target.frame != frame) {
                    NextFrame(target, frame);
                }
                return &target;
            }
        }
        return nullptr;
    }

    Target& TargetFor(u64 framebuffer, u64 area, u64 frame) {
        Target* found = nullptr;
        Target* oldest = &targets[0];
        for (Target& target : targets) {
            if (target.framebuffer == framebuffer && target.area == area) {
                found = &target;
                break;
            }
            if (target.frame < oldest->frame) {
                oldest = &target;
            }
        }
        if (!found) {
            *oldest = Target{};
            // A pass is timed as a whole: the targets a framebuffer has take their turns
            // together, or its passes would be with for one and without for another, and none
            // of them counted
            for (const Target& other : targets) {
                if (&other != oldest && other.framebuffer == framebuffer && other.frame != 0) {
                    *oldest = other;
                    oldest->eligible = 0;
                    oldest->eligible_before = 0;
                    break;
                }
            }
            oldest->framebuffer = framebuffer;
            oldest->area = area;
            found = oldest;
        }
        if (found->frame != frame) {
            NextFrame(*found, frame);
        }
        return *found;
    }

    void NextFrame(Target& target, u64 frame) {
        using State = Target::State;
        target.eligible_before = target.eligible;
        target.eligible = 0;
        target.frame = frame;
        target.frames++;
        if (target.state != State::Trying) {
            target.on_now = target.state == State::On;
            if (target.frames <= target.hold) {
                return;
            }
            target.state = State::Trying;
            target.frames = 1;
            target.time_ns = {};
            target.passes = {};
        }
        if (target.frames <= TRIAL_FRAMES) {
            // With, without, without, with: what drifts over the turns counts for both alike
            const u32 turn = (target.frames - 1) / TURN_FRAMES;
            target.on_now = turn == 0 || turn == 3;
            return;
        }
        target.on_now = false;
        const bool measured = target.passes[0] >= MIN_PASSES && target.passes[1] >= MIN_PASSES;
        if (!measured && target.frames <= TRIAL_FRAMES + WAIT_FRAMES) {
            return;
        }
        const double without =
            measured ? static_cast<double>(target.time_ns[0]) / target.passes[0] : 0.0;
        const double with =
            measured ? static_cast<double>(target.time_ns[1]) / target.passes[1] : 0.0;
        // (Worth it only by more than the times vary from turn to turn)
        const bool on = measured && with < 0.97 * without;
        if (measured && (!target.decided_before || on != target.decided_on)) {
            LOG_INFO(Render_Vulkan,
                     "Depth first for the passes into {:X}: {:.2f} ms a pass against {:.2f} "
                     "without, over {} and {} passes of about {} such draws: {}",
                     target.framebuffer, with / 1e6, without / 1e6, target.passes[1],
                     target.passes[0], target.eligible_before,
                     on ? "kept for now" : "left for now");
        }
        target.decided_before = target.decided_before || measured;
        target.decided_on = measured ? on : target.decided_on;
        target.state = on ? State::On : State::Off;
        target.hold =
            on ? HOLD_FRAMES : std::min(std::max(target.hold, HOLD_FRAMES / 2) * 2, LONGEST_HOLD);
        target.frames = 0;
        target.on_now = on;
    }
};

namespace {

/// How many states of draws are kept (RasterizerVulkan::DrawSite), each in the one slot its
/// hash comes to
constexpr u32 DRAW_SITE_BITS = 12;

/// The emulated memory for the host GPU to use where it is, if that is asked for
[[nodiscard]] std::span<u8> PoolForGpu(Memory::MemorySystem& memory) {
    if ((Common::TraceMarkers::Experiments2() & Common::TraceMarkers::LegacyVertexCopies) != 0) {
        return {};
    }
    return memory.GetHostPool();
}

[[nodiscard]] u64 TextureBufferSize(const Instance& instance) {
    // Use the smallest texel size from the texel views
    // which corresponds to eR32G32Sfloat
    const u64 max_size = instance.MaxTexelBufferElements() * 8;
    return std::min(max_size, TEXTURE_BUFFER_SIZE);
}

/// The colour a draw writes to every pixel it covers, where that is one colour known before it
/// is drawn and nothing after the combiners changes it: a clear can then stand in for the draw.
/// Taken only where the generated shader writes exactly these bytes. The combiner stages may
/// replace, add or subtract (the operations the shader works out exactly in any precision),
/// from the stages' constants, the vertex colour where every vertex has the same one
/// (`vertex_colour`, rounded as the shader rounds it), or what the stages before and the
/// combiner buffer hold of those, through modifiers that pick or invert components, and a
/// scale; the shader rounds to 8 bits at every stage as this does. Nothing after them: no fog,
/// alpha test, blending other than a plain copy, logic operation other than copy, partial write
/// mask, depth or stencil test, depth write, or scissor that excludes its inside. `why` gets
/// the first reason a draw is not taken (see Common::Hitches::NoteFullAreaDraw). With
/// `depth_stencil_cleared` (DrawAsDepthClear) the draw's depth and stencil are cleared with it:
/// a depth write and a stencil test that every fragment passes are then no reason.
[[nodiscard]] std::optional<std::array<u8, 4>> ConstantDrawColour(
    const Pica::RegsInternal& regs, const std::optional<std::array<u8, 4>>& vertex_colour,
    u32* why = nullptr, bool depth_stencil_cleared = false) {
    using Colour = std::array<u8, 4>;
    using Rgb = std::array<u8, 3>;
    using Stage = Pica::TexturingRegs::TevStageConfig;
    const auto no = [why](u32 reason) -> std::optional<Colour> {
        if (why) {
            *why = reason;
        }
        return std::nullopt;
    };
    const auto& merger = regs.framebuffer.output_merger;
    if (merger.fragment_operation_mode != Pica::FramebufferRegs::FragmentOperationMode::Default ||
        regs.texturing.fog_mode != Pica::TexturingRegs::FogMode::None) {
        return no(1);
    }
    if (merger.alpha_test.enable &&
        merger.alpha_test.func != Pica::FramebufferRegs::CompareFunc::Always) {
        return no(2);
    }
    if (merger.stencil_test.enable &&
        !(depth_stencil_cleared &&
          merger.stencil_test.func == Pica::FramebufferRegs::CompareFunc::Always)) {
        return no(3);
    }
    if (merger.depth_test_enable &&
        merger.depth_test_func != Pica::FramebufferRegs::CompareFunc::Always) {
        return no(4);
    }
    if (merger.depth_write_enable && !depth_stencil_cleared) {
        return no(5);
    }
    if (!merger.red_enable || !merger.green_enable || !merger.blue_enable ||
        !merger.alpha_enable || regs.framebuffer.framebuffer.allow_color_write == 0) {
        return no(6);
    }
    if (regs.rasterizer.scissor_test.mode == Pica::RasterizerRegs::ScissorMode::Exclude) {
        return no(7);
    }
    if (merger.alphablend_enable) {
        using Equation = Pica::FramebufferRegs::BlendEquation;
        using Factor = Pica::FramebufferRegs::BlendFactor;
        const auto& blend = merger.alpha_blending;
        if (blend.blend_equation_rgb != Equation::Add || blend.blend_equation_a != Equation::Add ||
            blend.factor_source_rgb != Factor::One || blend.factor_dest_rgb != Factor::Zero ||
            blend.factor_source_a != Factor::One || blend.factor_dest_a != Factor::Zero) {
            return no(8);
        }
    } else if (merger.logic_op != Pica::FramebufferRegs::LogicOp::Copy) {
        return no(9);
    }

    const auto& buffer_colour = regs.texturing.tev_combiner_buffer_color;
    const auto& buffer_input = regs.texturing.tev_combiner_buffer_input;
    // As the shader begins: the combiner buffer empty, its next value the buffer colour, and
    // the output zero
    Colour output{};
    Colour buffer{};
    Colour next{static_cast<u8>(buffer_colour.r), static_cast<u8>(buffer_colour.g),
                static_cast<u8>(buffer_colour.b), static_cast<u8>(buffer_colour.a)};
    const auto inverse = [](u8 v) { return static_cast<u8>(255 - v); };
    const auto stages = regs.texturing.GetTevStages();
    for (u32 index = 0; index < stages.size(); index++) {
        const Stage& stage = stages[index];
        const bool passes_through =
            stage.color_op == Stage::Operation::Replace &&
            stage.alpha_op == Stage::Operation::Replace &&
            stage.color_source1 == Stage::Source::Previous &&
            stage.alpha_source1 == Stage::Source::Previous &&
            stage.color_modifier1 == Stage::ColorModifier::SourceColor &&
            stage.alpha_modifier1 == Stage::AlphaModifier::SourceAlpha &&
            stage.GetColorMultiplier() == 1 && stage.GetAlphaMultiplier() == 1;
        if (!passes_through) {
            const auto exact = [](Stage::Operation op) {
                return op == Stage::Operation::Replace || op == Stage::Operation::Add ||
                       op == Stage::Operation::Subtract;
            };
            if (!exact(stage.color_op) || !exact(stage.alpha_op)) {
                return no(10);
            }
            // What a source holds. (The first stage's "previous" is its third source, as in
            // the shader.)
            Stage::Source unknown{};
            const auto source = [&](Stage::Source from,
                                    Stage::Source third) -> std::optional<Colour> {
                if (index == 0 && from == Stage::Source::Previous) {
                    from = third;
                }
                switch (from) {
                case Stage::Source::Constant:
                    return Colour{static_cast<u8>(stage.const_r), static_cast<u8>(stage.const_g),
                                  static_cast<u8>(stage.const_b), static_cast<u8>(stage.const_a)};
                case Stage::Source::Previous:
                    return output;
                case Stage::Source::PreviousBuffer:
                    return buffer;
                case Stage::Source::PrimaryColor:
                    if (vertex_colour) {
                        return *vertex_colour;
                    }
                    unknown = from;
                    return std::nullopt;
                default:
                    unknown = from;
                    return std::nullopt;
                }
            };
            const auto colour_operand = [&](Stage::Source from,
                                            Stage::ColorModifier modifier) -> std::optional<Rgb> {
                const auto in = source(from, stage.color_source3);
                if (!in) {
                    return std::nullopt;
                }
                const Colour& c = *in;
                switch (modifier) {
                case Stage::ColorModifier::SourceColor:
                    return Rgb{c[0], c[1], c[2]};
                case Stage::ColorModifier::OneMinusSourceColor:
                    return Rgb{inverse(c[0]), inverse(c[1]), inverse(c[2])};
                case Stage::ColorModifier::SourceAlpha:
                    return Rgb{c[3], c[3], c[3]};
                case Stage::ColorModifier::OneMinusSourceAlpha:
                    return Rgb{inverse(c[3]), inverse(c[3]), inverse(c[3])};
                case Stage::ColorModifier::SourceRed:
                    return Rgb{c[0], c[0], c[0]};
                case Stage::ColorModifier::OneMinusSourceRed:
                    return Rgb{inverse(c[0]), inverse(c[0]), inverse(c[0])};
                case Stage::ColorModifier::SourceGreen:
                    return Rgb{c[1], c[1], c[1]};
                case Stage::ColorModifier::OneMinusSourceGreen:
                    return Rgb{inverse(c[1]), inverse(c[1]), inverse(c[1])};
                case Stage::ColorModifier::SourceBlue:
                    return Rgb{c[2], c[2], c[2]};
                case Stage::ColorModifier::OneMinusSourceBlue:
                    return Rgb{inverse(c[2]), inverse(c[2]), inverse(c[2])};
                default:
                    unknown = Stage::Source{};
                    return std::nullopt;
                }
            };
            const auto alpha_operand = [&](Stage::Source from,
                                           Stage::AlphaModifier modifier) -> std::optional<u8> {
                const auto in = source(from, stage.alpha_source3);
                if (!in) {
                    return std::nullopt;
                }
                const Colour& a = *in;
                switch (modifier) {
                case Stage::AlphaModifier::SourceAlpha:
                    return a[3];
                case Stage::AlphaModifier::OneMinusSourceAlpha:
                    return inverse(a[3]);
                case Stage::AlphaModifier::SourceRed:
                    return a[0];
                case Stage::AlphaModifier::OneMinusSourceRed:
                    return inverse(a[0]);
                case Stage::AlphaModifier::SourceGreen:
                    return a[1];
                case Stage::AlphaModifier::OneMinusSourceGreen:
                    return inverse(a[1]);
                case Stage::AlphaModifier::SourceBlue:
                    return a[2];
                case Stage::AlphaModifier::OneMinusSourceBlue:
                    return inverse(a[2]);
                default:
                    unknown = Stage::Source{};
                    return std::nullopt;
                }
            };
            const auto failed = [&]() {
                const bool texture = unknown >= Stage::Source::Texture0 &&
                                     unknown <= Stage::Source::Texture3;
                return no(unknown == Stage::Source::PrimaryColor ? 11 : texture ? 12 : 13);
            };
            const auto combine = [](Stage::Operation op, u8 first, u8 second) -> u8 {
                switch (op) {
                case Stage::Operation::Add:
                    return static_cast<u8>(std::min<u32>(u32{first} + second, 255));
                case Stage::Operation::Subtract:
                    return static_cast<u8>(first > second ? first - second : 0);
                default:
                    return first;
                }
            };
            const auto c1 = colour_operand(stage.color_source1, stage.color_modifier1);
            const auto c2 = stage.color_op != Stage::Operation::Replace
                                ? colour_operand(stage.color_source2, stage.color_modifier2)
                                : std::optional<Rgb>{Rgb{}};
            if (!c1 || !c2) {
                return failed();
            }
            const auto a1 = alpha_operand(stage.alpha_source1, stage.alpha_modifier1);
            const auto a2 = stage.alpha_op != Stage::Operation::Replace
                                ? alpha_operand(stage.alpha_source2, stage.alpha_modifier2)
                                : std::optional<u8>{u8{0}};
            if (!a1 || !a2) {
                return failed();
            }
            const auto scaled = [](u8 v, u32 multiplier) {
                return static_cast<u8>(std::min<u32>(u32{v} * multiplier, 255));
            };
            const u32 colour_multiplier = stage.GetColorMultiplier();
            for (u32 c = 0; c < 3; c++) {
                output[c] = scaled(combine(stage.color_op, (*c1)[c], (*c2)[c]), colour_multiplier);
            }
            output[3] = scaled(combine(stage.alpha_op, *a1, *a2), stage.GetAlphaMultiplier());
        }
        buffer = next;
        if (buffer_input.TevStageUpdatesCombinerBufferColor(index)) {
            next[0] = output[0];
            next[1] = output[1];
            next[2] = output[2];
        }
        if (buffer_input.TevStageUpdatesCombinerBufferAlpha(index)) {
            next[3] = output[3];
        }
    }
    return output;
}

} // Anonymous namespace

RasterizerVulkan::RasterizerVulkan(Memory::MemorySystem& memory, Pica::PicaCore& pica,
                                   VideoCore::CustomTexManager& custom_tex_manager,
                                   VideoCore::RendererBase& renderer,
                                   Frontend::EmuWindow& emu_window, const Instance& instance,
                                   Scheduler& scheduler, RenderManager& renderpass_cache,
                                   DescriptorUpdateQueue& update_queue_, u32 image_count)
    : RasterizerAccelerated{memory, pica}, instance{instance}, scheduler{scheduler},
      renderpass_cache{renderpass_cache}, update_queue{update_queue_},
      pipeline_cache{instance, scheduler, renderpass_cache, update_queue},
      runtime{instance, scheduler, renderpass_cache, update_queue, image_count},
      res_cache{memory, custom_tex_manager, runtime, regs, renderer},
      stream_buffer{instance, scheduler, BUFFER_USAGE, STREAM_BUFFER_SIZE},
      uniform_buffer{instance, scheduler, vk::BufferUsageFlagBits::eUniformBuffer,
                     UNIFORM_BUFFER_SIZE},
      texture_buffer{instance, scheduler, vk::BufferUsageFlagBits::eUniformTexelBuffer,
                     TextureBufferSize(instance)},
      texture_lf_buffer{instance, scheduler, vk::BufferUsageFlagBits::eUniformTexelBuffer,
                        TextureBufferSize(instance)},
      guest_memory{instance, PoolForGpu(memory)},
      in_place_data{
          [this](PAddr addr, u32 size, bool watch) {
              this->memory.RasterizerMarkRegionWatched(addr, size, watch);
          },
          [this](PAddr addr, u32 size) {
              // A page is read in place from now on. Where the GPU does not see through the
              // processor's cache, what the cache holds of the page goes to memory first.
              if (guest_memory.IsCoherent()) {
                  return;
              }
              if (const u8* const data = this->memory.GetPhysicalPointer(addr)) {
                  Common::WriteOutDataCache(data, size);
              }
          },
          (Common::TraceMarkers::Experiments2() & Common::TraceMarkers::MeasureVertexData) != 0},
      watch_data{(Common::TraceMarkers::Experiments2() & Common::TraceMarkers::MeasureVertexData) !=
                 0},
      async_shaders{Settings::values.async_shader_compilation.GetValue()} {

    vertex_buffers.fill(stream_buffer.Handle());
    // What the cache writes back into the emulated memory may be vertex or index data that a
    // draw still on its way through the GPU reads there: a game can bring such data to where
    // it draws from with a GPU copy, which lands in a surface first
    res_cache.SetGuestWriteCallback(
        [this](PAddr addr, u32 size) { WaitForDataInPlace(addr, size); });

    // Query uniform buffer alignment.
    uniform_buffer_alignment = instance.UniformMinAlignment();
    uniform_size_aligned_vs_pica =
        Common::AlignUp<u32>(sizeof(VSPicaUniformData), uniform_buffer_alignment);
    uniform_size_aligned_vs = Common::AlignUp<u32>(sizeof(VSUniformData), uniform_buffer_alignment);
    uniform_size_aligned_fs = Common::AlignUp<u32>(sizeof(FSUniformData), uniform_buffer_alignment);

    // Define vertex layout for software shaders
    MakeSoftwareVertexLayout();
    pipeline_info.state.vertex_layout = software_layout;

    const vk::Device device = instance.GetDevice();
    texture_lf_view = device.createBufferViewUnique({
        .buffer = texture_lf_buffer.Handle(),
        .format = vk::Format::eR32G32Sfloat,
        .offset = 0,
        .range = VK_WHOLE_SIZE,
    });
    texture_rg_view = device.createBufferViewUnique({
        .buffer = texture_buffer.Handle(),
        .format = vk::Format::eR32G32Sfloat,
        .offset = 0,
        .range = VK_WHOLE_SIZE,
    });
    texture_rgba_view = device.createBufferViewUnique({
        .buffer = texture_buffer.Handle(),
        .format = vk::Format::eR32G32B32A32Sfloat,
        .offset = 0,
        .range = VK_WHOLE_SIZE,
    });

    scheduler.RegisterOnSubmit([this, &renderpass_cache] {
        renderpass_cache.EndRendering();
        if (watch_data) {
            data_watch.OnSubmit();
        }
    });
    depth_first = std::make_unique<DepthFirst>();
    // (Why from that version on, and only with that driver: the note at DepthFirst)
    depth_first_by_default = instance.OwnDriverVersion() >= 21;
    LOG_INFO(Render_Vulkan, "Depth drawn first by default: {} (the app's own driver: {})",
             depth_first_by_default ? "yes" : "no",
             instance.OwnDriverVersion() != 0 ? fmt::format("v{}", instance.OwnDriverVersion())
                                              : std::string{"not in use"});
    LOG_INFO(Render_Vulkan, "A target that draws read at their own pixel: {}",
             instance.OwnPixelReadsByPrimitive()
                 ? "always from its second image (the driver draws a pass that reads what it "
                   "writes one primitive at a time)"
                 : "from the framebuffer where its second image would have to copy");
    renderpass_cache.SetBeforePassEnds([this] { PassEnds(); });

    // The stand-in fragment shader, where it is asked for: as it comes, where the GPU can shade
    // it coarsely for the frames it is used, which then cost about what the game's own shaders
    // do (shaded pixel by pixel it takes several times as long, and is for whoever asks). It
    // is drawn with only where shaders are compiled in the background (waited for, there is
    // nothing to stand in for) and where the driver puts a pipeline together from stages built
    // one by one, asked whether it can without compiling: with any other a pipeline of the
    // stand-in would be as long in coming as the draw's own.
    const u32 stand_in_switches = Common::TraceMarkers::Experiments5();
    const Settings::StandInShaders stand_in_setting =
        (stand_in_switches & Common::TraceMarkers::NoStandInShaders) != 0
            ? Settings::StandInShaders::Off
        : (stand_in_switches & Common::TraceMarkers::StandInShaders) != 0
            ? Settings::StandInShaders::On
            : Settings::values.stand_in_shaders.GetValue();
    const bool stand_in_wanted =
        stand_in_setting == Settings::StandInShaders::On ||
        (stand_in_setting == Settings::StandInShaders::Auto && instance.MaxShadingRateLog2() != 0);
    if (stand_in_wanted && async_shaders && instance.IsGraphicsPipelineLibrarySupported() &&
        instance.IsPipelineCreationCacheControlSupported()) {
        stand_in = std::make_unique<StandIn>(instance);
        stand_in_profile.has_custom_border_color = instance.IsCustomBorderColorSupported();
        stand_in_profile.has_blend_minmax_factor = false;
        stand_in_profile.has_logic_op = !instance.NeedsLogicOpEmulation();
        stand_in_profile.is_vulkan = true;
        uniform_size_aligned_stand_in =
            Common::AlignUp<u32>(sizeof(StandInUniformData), uniform_buffer_alignment);
        // (Before the set of every draw, which stays the one acquired last)
        stand_in_buffer_set = pipeline_cache.Acquire(DescriptorHeapType::Buffer);
        update_queue.AddBuffer(stand_in_buffer_set, 0, uniform_buffer.Handle(), 0,
                               sizeof(VSPicaUniformData));
        update_queue.AddBuffer(stand_in_buffer_set, 1, uniform_buffer.Handle(), 0,
                               sizeof(VSUniformData));
        update_queue.AddBuffer(stand_in_buffer_set, 2, uniform_buffer.Handle(), 0,
                               sizeof(StandInUniformData));
        update_queue.AddTexelBuffer(stand_in_buffer_set, 3, *texture_lf_view);
        update_queue.AddTexelBuffer(stand_in_buffer_set, 4, *texture_rg_view);
        update_queue.AddTexelBuffer(stand_in_buffer_set, 5, *texture_rgba_view);
    }
    LOG_INFO(Render_Vulkan, "Stand-in fragment shader: {} (setting {}, the GPU shades up to {}x{})",
             stand_in          ? "in use"
             : stand_in_wanted ? "asked for, not possible here"
                               : "off",
             static_cast<u32>(stand_in_setting), 1u << instance.MaxShadingRateLog2(),
             1u << instance.MaxShadingRateLog2());

    // Prepare the static buffer descriptor set.
    const auto buffer_set = pipeline_cache.Acquire(DescriptorHeapType::Buffer);
    update_queue.AddBuffer(buffer_set, 0, uniform_buffer.Handle(), 0, sizeof(VSPicaUniformData));
    update_queue.AddBuffer(buffer_set, 1, uniform_buffer.Handle(), 0, sizeof(VSUniformData));
    update_queue.AddBuffer(buffer_set, 2, uniform_buffer.Handle(), 0, sizeof(FSUniformData));
    update_queue.AddTexelBuffer(buffer_set, 3, *texture_lf_view);
    update_queue.AddTexelBuffer(buffer_set, 4, *texture_rg_view);
    update_queue.AddTexelBuffer(buffer_set, 5, *texture_rgba_view);

    const auto texture_set = pipeline_cache.Acquire(DescriptorHeapType::Texture);
    Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
    Sampler& null_sampler = res_cache.GetSampler(VideoCore::NULL_SAMPLER_ID);

    const vk::ImageView null_surface_view =
        instance.IsNullDescriptorSupported() ? vk::ImageView{} : null_surface.ImageView();
    const vk::ImageView null_surface_storage_view =
        instance.IsNullDescriptorSupported() ? vk::ImageView{} : null_surface.StorageView();

    // Prepare texture and utility descriptor sets.
    for (u32 i = 0; i < 4; i++) {
        update_queue.AddImageSampler(texture_set, i, 0, null_surface_view, null_sampler.Handle());
    }

    const auto utility_set = pipeline_cache.Acquire(DescriptorHeapType::Utility);
    update_queue.AddStorageImage(utility_set, 0, null_surface_storage_view);
    update_queue.AddImageSampler(utility_set, 1, 0, null_surface_view, null_sampler.Handle());
    update_queue.Flush();
}

RasterizerVulkan::~RasterizerVulkan() {
    // (The render manager outlives this: a pass it ends from here on has nothing held)
    renderpass_cache.SetBeforePassEnds({});
}

void RasterizerVulkan::TickFrame() {
    // The cache frees what the GPU is done with, going by how far its submissions got. That
    // is past anything the render thread still has to pass on, so there is nothing to wait
    // for here. With LibRetro the frontend owns the device and that progress is not known.
#ifdef HAVE_LIBRETRO
    scheduler.WaitWorker();
#else
    if (Common::TraceMarkers::Experiments() & Common::TraceMarkers::LegacyFrameHandoff) {
        scheduler.WaitWorker();
    }
#endif
    res_cache.TickFrame();
    runtime.FreeRetired();
    ++frame_count;
    stand_in_cpu_vertices = 0;
    stand_in_cpu_worst_frame_ms = std::max(stand_in_cpu_worst_frame_ms, stand_in_cpu_frame_ms);
    stand_in_cpu_frame_ms = 0.0;
    if (stand_in &&
        (stand_in_draws | stand_in_not_ready | stand_in_not_known | stand_in_cpu_taken) != 0 &&
        frame_count - stand_in_logged_frame >= 30) {
        LOG_INFO(
            Render_Vulkan,
            "Stand-in fragment shader, frames {} to {}: {} draws drawn with it ({} of them "
            "batches with their vertices shaded on the CPU: {} draws, {} vertices, {:.1f} ms of "
            "shading, the longest draw {:.1f} ms, the most in a frame {:.1f} ms, {:.1f} ms of "
            "drawing, {} batches not drawn), {} left out with its pipeline not there either, {} "
            "left out that it does not know",
            stand_in_logged_frame, frame_count, stand_in_draws, stand_in_cpu_draws,
            stand_in_cpu_taken, stand_in_cpu_logged_vertices, stand_in_cpu_shading_ms,
            stand_in_cpu_longest_ms, stand_in_cpu_worst_frame_ms, stand_in_cpu_drawing_ms,
            stand_in_cpu_not_drawn, stand_in_not_ready, stand_in_not_known);
        stand_in_draws = 0;
        stand_in_cpu_draws = 0;
        stand_in_cpu_taken = 0;
        stand_in_cpu_logged_vertices = 0;
        stand_in_cpu_not_drawn = 0;
        stand_in_cpu_shading_ms = 0.0;
        stand_in_cpu_longest_ms = 0.0;
        stand_in_cpu_worst_frame_ms = 0.0;
        stand_in_cpu_drawing_ms = 0.0;
        stand_in_not_ready = 0;
        stand_in_not_known = 0;
        stand_in_logged_frame = frame_count;
    }
    if (stand_in && frame_count % 512 == 0) {
        stand_in->StoreDriverCacheWhenGrown();
    }
    in_place_data.OnFrame();
    if (watch_data) {
        MasterSemaphore* const semaphore = scheduler.GetMasterSemaphore();
        semaphore->Refresh();
        data_watch.OnFrame(semaphore->KnownGpuTick());
    }
}

void RasterizerVulkan::LoadDefaultDiskResources(
    const std::atomic_bool& stop_loading, const VideoCore::DiskResourceLoadCallback& callback) {

    u64 program_id;
    if (Core::System::GetInstance().GetAppLoader().ReadProgramId(program_id) !=
        Loader::ResultStatus::Success) {
        program_id = 0;
    }

    if (callback) {
        callback(VideoCore::LoadCallbackStage::Prepare, 0, 0, "");
    }

    pipeline_cache.SetAccurateMul(accurate_mul);
    if (pipeline_cache.LoadCacheCrashed(program_id)) {
        LOG_WARNING(Render_Vulkan,
                    "Last load of the shader cache of title_id={:016X} crashed, not loading it",
                    program_id);
    } else {
        pipeline_cache.SetProgramID(program_id);
        pipeline_cache.LoadCache(stop_loading, callback);
    }

    if (callback) {
        callback(VideoCore::LoadCallbackStage::Complete, 0, 0, "");
    }
}

void RasterizerVulkan::SyncDrawState() {
    SyncDrawUniforms();

    // SyncCullMode();
    pipeline_info.state.rasterization.cull_mode.Assign(regs.rasterizer.cull_mode);
    // If the framebuffer is flipped, request to also flip vulkan viewport
    const bool is_flipped = regs.framebuffer.framebuffer.IsFlipped();
    pipeline_info.state.rasterization.flip_viewport.Assign(is_flipped);
    // SyncBlendEnabled();
    pipeline_info.state.blending.blend_enable = regs.framebuffer.output_merger.alphablend_enable;
    // SyncBlendFuncs();
    pipeline_info.state.blending.color_blend_eq.Assign(
        regs.framebuffer.output_merger.alpha_blending.blend_equation_rgb);
    pipeline_info.state.blending.alpha_blend_eq.Assign(
        regs.framebuffer.output_merger.alpha_blending.blend_equation_a);
    pipeline_info.state.blending.src_color_blend_factor.Assign(
        regs.framebuffer.output_merger.alpha_blending.factor_source_rgb);
    pipeline_info.state.blending.dst_color_blend_factor.Assign(
        regs.framebuffer.output_merger.alpha_blending.factor_dest_rgb);
    pipeline_info.state.blending.src_alpha_blend_factor.Assign(
        regs.framebuffer.output_merger.alpha_blending.factor_source_a);
    pipeline_info.state.blending.dst_alpha_blend_factor.Assign(
        regs.framebuffer.output_merger.alpha_blending.factor_dest_a);
    // SyncBlendColor();
    const auto blend_color = PicaToVK::ColorRGBA8(regs.framebuffer.output_merger.blend_const.raw);
    if (fs_data.blend_color != blend_color) {
        fs_data.blend_color = blend_color;
        fs_data_dirty = true;
    }
    pipeline_info.dynamic_info.blend_color = regs.framebuffer.output_merger.blend_const.raw;
    // SyncLogicOp();
    // SyncColorWriteMask();
    pipeline_info.state.blending.logic_op = regs.framebuffer.output_merger.logic_op;

    const u32 color_mask = regs.framebuffer.framebuffer.allow_color_write != 0
                               ? (regs.framebuffer.output_merger.depth_color_mask >> 8) & 0xF
                               : 0;
    pipeline_info.state.blending.color_write_mask = color_mask;

    bool rgb_blend_emulation = false;
    bool alpha_blend_emulation = false;
    pipeline_cache.QueryBlendEmulation(regs, rgb_blend_emulation, alpha_blend_emulation);
    pipeline_info.state.blending.rgb_blend_emulation.Assign(rgb_blend_emulation);
    pipeline_info.state.blending.alpha_blend_emulation.Assign(alpha_blend_emulation);

    // SyncStencilTest();
    const auto& stencil_test = regs.framebuffer.output_merger.stencil_test;
    const bool test_enable = stencil_test.enable && regs.framebuffer.framebuffer.depth_format ==
                                                        Pica::FramebufferRegs::DepthFormat::D24S8;

    pipeline_info.state.depth_stencil.stencil_test_enable.Assign(test_enable);
    pipeline_info.state.depth_stencil.stencil_fail_op.Assign(stencil_test.action_stencil_fail);
    pipeline_info.state.depth_stencil.stencil_pass_op.Assign(stencil_test.action_depth_pass);
    pipeline_info.state.depth_stencil.stencil_depth_fail_op.Assign(stencil_test.action_depth_fail);
    pipeline_info.state.depth_stencil.stencil_compare_op.Assign(stencil_test.func);
    pipeline_info.dynamic_info.stencil_reference = stencil_test.reference_value;
    pipeline_info.dynamic_info.stencil_compare_mask = stencil_test.input_mask;
    // SyncStencilWriteMask();
    pipeline_info.dynamic_info.stencil_write_mask =
        (regs.framebuffer.framebuffer.allow_depth_stencil_write != 0)
            ? static_cast<u32>(regs.framebuffer.output_merger.stencil_test.write_mask)
            : 0;
    // SyncDepthTest();
    const bool test_enabled = regs.framebuffer.output_merger.depth_test_enable == 1 ||
                              regs.framebuffer.output_merger.depth_write_enable == 1;
    const auto compare_op = regs.framebuffer.output_merger.depth_test_enable == 1
                                ? regs.framebuffer.output_merger.depth_test_func.Value()
                                : Pica::FramebufferRegs::CompareFunc::Always;

    pipeline_info.state.depth_stencil.depth_test_enable.Assign(test_enabled);
    pipeline_info.state.depth_stencil.depth_compare_op.Assign(compare_op);
    // SyncDepthWriteMask();
    const bool write_enable = (regs.framebuffer.framebuffer.allow_depth_stencil_write != 0 &&
                               regs.framebuffer.output_merger.depth_write_enable);
    pipeline_info.state.depth_stencil.depth_write_enable.Assign(write_enable);
}

void RasterizerVulkan::SetupVertexArray() {
    const auto [vs_input_index_min, vs_input_index_max, vs_input_size] = vertex_info;
    auto [array_ptr, array_offset, invalidate] = stream_buffer.Map(vs_input_size, 16);

    /**
     * The Nintendo 3DS has 12 attribute loaders which are used to tell the GPU
     * how to interpret vertex data. The program firsts sets GPUREG_ATTR_BUF_BASE to the base
     * address containing the vertex array data. The data for each attribute loader (i) can be found
     * by adding GPUREG_ATTR_BUFi_OFFSET to the base address. Attribute loaders can be thought
     * as something analogous to Vulkan bindings. The user can store attributes in separate loaders
     * or interleave them in the same loader.
     **/
    const auto& vertex_attributes = regs.pipeline.vertex_attributes;
    const PAddr base_address = vertex_attributes.GetPhysicalBaseAddress(); // GPUREG_ATTR_BUF_BASE
    const u32 stride_alignment = instance.GetMinVertexStrideAlignment();

    VertexLayout& layout = pipeline_info.state.vertex_layout;
    layout.binding_count = 0;
    layout.attribute_count = 16;
    enable_attributes.fill(false);
    bindings_in_guest_memory = 0;
    if (watch_data) {
        data_watch.NoteDraw();
    }

    u32 buffer_offset = 0;
    for (const auto& loader : vertex_attributes.attribute_loaders) {
        if (loader.component_count == 0 || loader.byte_count == 0) {
            continue;
        }

        // Analyze the attribute loader by checking which attributes it provides
        u32 offset = 0;
        for (u32 comp = 0; comp < loader.component_count && comp < 12; comp++) {
            const u32 attribute_index = loader.GetComponent(comp);
            if (attribute_index >= 12) {
                // Attribute ids 12, to 15 signify 4, 8, 12 and 16-byte paddings respectively.
                offset = Common::AlignUp(offset, 4);
                offset += (attribute_index - 11) * 4;
                continue;
            }

            const u32 size = vertex_attributes.GetNumElements(attribute_index);
            if (size == 0) {
                continue;
            }

            offset =
                Common::AlignUp(offset, vertex_attributes.GetElementSizeInBytes(attribute_index));

            const u32 input_reg = regs.vs.GetRegisterForAttribute(attribute_index);
            const auto format = vertex_attributes.GetFormat(attribute_index);

            VertexAttribute& attribute = layout.attributes[input_reg];
            attribute.binding.Assign(layout.binding_count);
            attribute.location.Assign(input_reg);
            attribute.offset.Assign(offset);
            attribute.type.Assign(format);
            attribute.size.Assign(size);

            enable_attributes[input_reg] = true;
            offset += vertex_attributes.GetStride(attribute_index);
        }

        const PAddr data_addr =
            base_address + loader.data_offset + (vs_input_index_min * loader.byte_count);
        const u32 vertex_num = vs_input_index_max - vs_input_index_min + 1;
        u32 data_size = loader.byte_count * vertex_num;
        memory.NoteGpuReference(data_addr, data_size, Memory::GpuReference::VertexData);
        res_cache.FlushRegion(data_addr, data_size);

        // A plain pointer: a reference would count the memory's users up and down, with
        // the bus locked, for every stream of every draw
        // (From the copy that came with the command, for a page the game keeps writing:
        // that is outside the emulated memory, and so not read in place below)
        const u8* src_ptr = memory.GpuRead(data_addr, data_size);
        u8* dst_ptr = array_ptr + buffer_offset;

        // Create the binding associated with this loader
        VertexBinding& binding = layout.bindings[layout.binding_count];
        binding.binding.Assign(layout.binding_count);
        binding.fixed.Assign(0);
        // Will be adjusted on pipeline build, to keep the info transferable.
        binding.byte_count.Assign(loader.byte_count);

        // Align stride up if required by Vulkan implementation.
        const u32 aligned_stride =
            Common::AlignUp(static_cast<u32>(loader.byte_count), stride_alignment);

        if (src_ptr == nullptr) {
            // Memory the game has not mapped (an array set up from stale state): zeros, not a
            // read through a null pointer
            std::memset(dst_ptr, 0, aligned_stride * vertex_num);
            binding_offsets[layout.binding_count++] = static_cast<u32>(array_offset + buffer_offset);
            buffer_offset += Common::AlignUp(aligned_stride * vertex_num, 4);
            continue;
        }

        // With the emulated memory a buffer of the host GPU, the data is used where the game
        // has it. Not if the device wants another stride than the game's, and not from an
        // address the copy below would not put it at either: one that is no multiple of four,
        // which a device may refuse for an attribute of that size.
        std::optional<u32> in_place;
        if (aligned_stride == loader.byte_count) {
            in_place = guest_memory.Offset(src_ptr, data_size);
            // And only what the game leaves alone: the GPU reads it later than now
            if (in_place && (*in_place % 4 != 0 || !MayReadInPlace(data_addr, data_size))) {
                in_place.reset();
            }
        }
        if (watch_data) {
            data_watch.NoteUse(src_ptr, data_size, false, in_place.has_value(),
                               scheduler.CurrentTick());
        }
        if (in_place) {
            bindings_in_guest_memory |= static_cast<u16>(1u << layout.binding_count);
            binding_offsets[layout.binding_count++] = *in_place;
            continue;
        }

        if (aligned_stride == loader.byte_count) {
            std::memcpy(dst_ptr, src_ptr, data_size);
        } else {
            for (std::size_t vertex = 0; vertex < vertex_num; vertex++) {
                std::memcpy(dst_ptr + vertex * aligned_stride, src_ptr + vertex * loader.byte_count,
                            loader.byte_count);
            }
        }

        // Keep track of the binding offsets so we can bind the vertex buffer later
        binding_offsets[layout.binding_count++] = static_cast<u32>(array_offset + buffer_offset);
        buffer_offset += Common::AlignUp(aligned_stride * vertex_num, 4);
    }

    stream_buffer.Commit(buffer_offset);

    // Assign the rest of the attributes to the last binding
    SetupFixedAttribs();
}

void RasterizerVulkan::SetupFixedAttribs() {
    const auto& vertex_attributes = regs.pipeline.vertex_attributes;
    VertexLayout& layout = pipeline_info.state.vertex_layout;

    auto [fixed_ptr, fixed_offset, _] = stream_buffer.Map(16 * sizeof(Common::Vec4f), 0);
    binding_offsets[layout.binding_count] = static_cast<u32>(fixed_offset);

    // Reserve the last binding for fixed and default attributes
    // Place the default attrib at offset zero for easy access
    static const Common::Vec4f default_attrib{0.f, 0.f, 0.f, 1.f};
    std::memcpy(fixed_ptr, default_attrib.AsArray(), sizeof(Common::Vec4f));

    // Find all fixed attributes and assign them to the last binding
    u32 offset = sizeof(Common::Vec4f);
    for (std::size_t i = 0; i < 16; i++) {
        if (vertex_attributes.IsDefaultAttribute(i)) {
            const u32 reg = regs.vs.GetRegisterForAttribute(i);
            if (!enable_attributes[reg]) {
                const auto& attr = pica.input_default_attributes[i];
                const std::array data = {attr.x.ToFloat32(), attr.y.ToFloat32(), attr.z.ToFloat32(),
                                         attr.w.ToFloat32()};

                const u32 data_size = sizeof(float) * static_cast<u32>(data.size());
                std::memcpy(fixed_ptr + offset, data.data(), data_size);

                VertexAttribute& attribute = layout.attributes[reg];
                attribute.binding.Assign(layout.binding_count);
                attribute.location.Assign(reg);
                attribute.offset.Assign(offset);
                attribute.type.Assign(Pica::PipelineRegs::VertexAttributeFormat::FLOAT);
                attribute.size.Assign(4);

                offset += data_size;
                enable_attributes[reg] = true;
            }
        }
    }

    // Loop one more time to find unused attributes and assign them to the default one
    // If the attribute is just disabled, shove the default attribute to avoid
    // errors if the shader ever decides to use it.
    for (u32 i = 0; i < 16; i++) {
        if (!enable_attributes[i]) {
            VertexAttribute& attribute = layout.attributes[i];
            attribute.binding.Assign(layout.binding_count);
            attribute.location.Assign(i);
            attribute.offset.Assign(0);
            attribute.type.Assign(Pica::PipelineRegs::VertexAttributeFormat::FLOAT);
            attribute.size.Assign(4);
        }
    }

    // Define the fixed+default binding
    VertexBinding& binding = layout.bindings[layout.binding_count];
    binding.binding.Assign(layout.binding_count++);
    binding.fixed.Assign(1);
    binding.byte_count.Assign(offset);

    stream_buffer.Commit(offset);
}

void RasterizerVulkan::LookUpDrawSite() {
    site = nullptr;
    site_matches = false;
    if ((Common::TraceMarkers::Experiments2() & Common::TraceMarkers::LegacyDrawResolve) != 0) {
        return;
    }
    if (draw_sites.empty()) {
        draw_sites.resize(std::size_t{1} << DRAW_SITE_BITS);
    }
    const u64 shaping = ShapingHash();
    const u64 code_hash = pica.vs_setup.GetProgramCodeHash();
    const u64 swizzle_hash = pica.vs_setup.GetSwizzleDataHash();
    const void* const shader_cache = pipeline_cache.DiskCacheIdentity();
    const bool wide = pica.DrawsWide();
    const u64 slot =
        (shaping ^ (code_hash * 0x9E3779B97F4A7C15ull) ^ (swizzle_hash * 0xC2B2AE3D27D4EB4Full)) *
        0xD6E8FEB86659FD93ull;
    DrawSite& entry = draw_sites[slot >> (64 - DRAW_SITE_BITS)];
    site = &entry;

    if (entry.filled && entry.shaping == shaping && entry.vs_code_hash == code_hash &&
        entry.vs_swizzle_hash == swizzle_hash && entry.shader_cache == shader_cache &&
        entry.wide == wide &&
        std::memcmp(&entry.user_config, &user_config, sizeof(user_config)) == 0) {
        site_matches = true;
        return;
    }
    entry = DrawSite{};
    entry.filled = true;
    entry.shaping = shaping;
    entry.vs_code_hash = code_hash;
    entry.vs_swizzle_hash = swizzle_hash;
    entry.shader_cache = shader_cache;
    entry.wide = wide;
    entry.user_config = user_config;
}

bool RasterizerVulkan::SetupVertexShader() {
    MICROPROFILE_SCOPE(Vulkan_VS);
    vs_pending = false;
    if (site_matches && site->has_vs) {
        pipeline_cache.RestoreShader(ProgramType::VS, site->vs);
        return true;
    }
    // With shaders compiled in the background the source of a new vertex shader is written
    // there too. Until it is, the draw goes on to be put together (its fragment shader is asked
    // for meanwhile) and is then treated as one whose pipeline is not built: see
    // AccelerateDrawBatchInternal.
    using Use = PipelineCache::VertexShaderUse;
    const Use use = pipeline_cache.UseProgrammableVertexShader(
        regs, pica.vs_setup, pipeline_info.state.vertex_layout, pica.DrawsWide(), async_shaders);
    vs_pending = use == Use::Pending;
    const bool usable = use == Use::Usable;
    if (usable && site) {
        site->vs = pipeline_cache.ChosenFor(ProgramType::VS);
        site->has_vs = true;
    }
    return usable || vs_pending;
}

bool RasterizerVulkan::SetupGeometryShader() {
    MICROPROFILE_SCOPE(Vulkan_GS);

    if (regs.pipeline.use_gs != Pica::PipelineRegs::UseGS::No) {
        LOG_ERROR(Render_Vulkan, "Accelerate draw doesn't support geometry shader");
        return false;
    }

    // Enable the quaternion fix-up geometry-shader only if we are actually doing per-fragment
    // lighting and care about proper quaternions. Otherwise just use standard vertex+fragment
    // shaders. We also don't need a geometry shader if the barycentric extension is supported,
    // but that will be decided later as the GS config needs to be cached anyways.
    if (regs.lighting.disable) {
        pipeline_cache.UseTrivialGeometryShader();
        return true;
    }

    if (site_matches && site->has_gs) {
        pipeline_cache.RestoreShader(ProgramType::GS, site->gs);
        return true;
    }
    const bool usable = pipeline_cache.UseFixedGeometryShader(regs);
    if (usable && site) {
        site->gs = pipeline_cache.ChosenFor(ProgramType::GS);
        site->has_gs = true;
    }
    return usable;
}

bool RasterizerVulkan::AccelerateDrawBatch(bool is_indexed) {
    if (regs.pipeline.use_gs != Pica::PipelineRegs::UseGS::No) {
        if (regs.pipeline.gs_config.mode != Pica::PipelineRegs::GSMode::Point) {
            return false;
        }
        if (regs.pipeline.triangle_topology != Pica::PipelineRegs::TriangleTopology::Shader) {
            return false;
        }
    }

    pipeline_info.state.rasterization.topology.Assign(regs.pipeline.triangle_topology);
    if (regs.pipeline.triangle_topology == TriangleTopology::Fan &&
        !instance.IsTriangleFanSupported()) {
        LOG_DEBUG(Render_Vulkan,
                  "Skipping accelerated draw with unsupported triangle fan topology");
        return false;
    }

    // Vertex data setup might involve scheduler flushes so perform it
    // early to avoid invalidating our state in the middle of the draw.
    LookUpDrawSite();

    // The range of the indices is worked out by reading them all. A draw in a state seen
    // before, whose indices were read in place then and have not been written since (the
    // cache's own writing back included: that ends their being read in place), has the range
    // it had.
    bool scan = true;
    if (is_indexed && site_matches && site->has_index_range) {
        const PAddr index_addr = regs.pipeline.vertex_attributes.GetPhysicalBaseAddress() +
                                 regs.pipeline.index_array.offset;
        const u32 index_size =
            regs.pipeline.num_vertices * (regs.pipeline.index_array.format != 0 ? 2 : 1);
        res_cache.FlushRegion(index_addr, index_size);
        if (site->index_generation == in_place_data.Generation()) {
            vertex_info = MakeVertexArrayInfo(site->index_min, site->index_max,
                                              instance.GetMinVertexStrideAlignment());
            scan = false;
        }
    }
    if (scan) {
        reading_draw_data = true;
        vertex_info = AnalyzeVertexArray(is_indexed, instance.GetMinVertexStrideAlignment());
        reading_draw_data = false;
        if (site) {
            site->has_index_range = false;
            site->index_min = vertex_info.vs_input_index_min;
            site->index_max = vertex_info.vs_input_index_max;
        }
    }
    if (vertex_info.Invalid()) {
        // Do not draw anything if the vertex array is invalid.
        site = nullptr;
        site_matches = false;
        return true;
    }
    SetupVertexArray();

    if (!SetupVertexShader() || !SetupGeometryShader()) {
        site = nullptr;
        site_matches = false;
        return false;
    }

    const bool drawn = Draw(true, is_indexed);
    site = nullptr;
    site_matches = false;
    return drawn;
}

bool RasterizerVulkan::AccelerateDrawBatchInternal(bool is_indexed) {
    if (is_indexed) {
        SetupIndexArray();
    }

    // With shaders compiled in the background a draw whose pipeline is not built yet is left
    // out, to turn up a frame or two later. Small draws used to wait instead, all of them,
    // since among them are the passes over the whole screen; now only those wait that would
    // be missed.
    const u32 vertices = regs.pipeline.num_vertices;
    if (vs_pending) {
        // A worker is still writing the source of the draw's vertex shader, so there is no
        // pipeline to ask for yet: left out for now like a draw whose pipeline is not built,
        // or, if it would be missed, shown with its vertices shaded on the CPU (the caller does
        // that when this fails)
        if (vertices > 6 || !SmallDrawMustShow(is_indexed)) {
            if (StandInOnCpu(vertices)) {
                return false;
            }
            left_out_draw = LeftOutDraw{2, pipeline_info.Hash(), frame_count};
            return true;
        }
        LOG_SHADER_TIMING("Small draw shown with its vertices shaded on the CPU");
        return false;
    }
    GraphicsPipeline* pipeline = pipeline_cache.FindPipeline(pipeline_info, !async_shaders);
    // Not built yet: drawn with the stand-in for its fragment shader, where that is asked for
    // and can be had at once
    PipelineInfo stand_in_info{};
    PipelineCache::Bindings stand_in_bindings{};
    PipelineCache::ChosenShader own_shader{};
    bool stood_in = false;
    if (stand_in) {
        RefreshStandIn();
        const bool for_all =
            (Common::TraceMarkers::Experiments5() & Common::TraceMarkers::StandInForAll) != 0;
        if (!pipeline || for_all) {
            if (GraphicsPipeline* const other =
                    FindStandIn(stand_in_info, stand_in_bindings, own_shader)) {
                pipeline = other;
                stood_in = true;
            }
        }
    }
    if (!pipeline) {
        if (vertices > 6 || !SmallDrawMustShow(is_indexed)) {
            // (The stand-in's pipeline was not there either: its vertex stage is not built. The
            // draw was counted as left out for that, and is counted again where it is drawn.)
            if (StandInOnCpu(vertices)) {
                stand_in_not_ready--;
                return false;
            }
            left_out_draw = LeftOutDraw{1, pipeline_info.Hash(), frame_count};
            return true;
        }
        if ((Common::TraceMarkers::Experiments2() & Common::TraceMarkers::LegacySmallDrawWait) ==
            0) {
            // It has to be drawn now, but not with this pipeline: its vertex shader can take
            // the driver tens of milliseconds, and the render thread would stand still for
            // them. The caller shades the few vertices on the CPU when this fails and draws
            // them with the pass-through vertex shader, which is always there. What is left to
            // wait for is the fragment shader, a few milliseconds, if that is new as well. The
            // pipeline asked for here is built in the background for the frames to come.
            LOG_SHADER_TIMING("Small draw shown with its vertices shaded on the CPU");
            return false;
        }
        pipeline = pipeline_cache.FindPipeline(pipeline_info, true);
        if (!pipeline) {
            return true;
        }
    }

    HeldDraw draw{};
    draw.info = stood_in ? stand_in_info : pipeline_info;
    draw.pipeline = pipeline;
    draw.bindings = stood_in ? stand_in_bindings : pipeline_cache.CurrentBindings();
    draw.accelerated = true;
    draw.params = {
        .vertex_count = regs.pipeline.num_vertices,
        .vertex_offset = -static_cast<s32>(vertex_info.vs_input_index_min),
        .binding_count = pipeline_info.state.vertex_layout.binding_count,
        .bindings = binding_offsets,
        .in_guest_memory = bindings_in_guest_memory,
        .is_indexed = is_indexed,
    };
    draw.index = index_binding;
    draw.reads_target = own_pixel != 0;
    KeepPassOpen();
    HoldOrRecord(draw);
    if (stood_in) {
        pipeline_cache.RestoreShader(ProgramType::FS, own_shader);
    }
    return true;
}

bool RasterizerVulkan::StandInOnCpu(u32 vertices) {
    if (!stand_in ||
        (Common::TraceMarkers::Experiments5() & Common::TraceMarkers::StandInNoCpuVertices) != 0 ||
        stand_in_cpu_vertices + vertices > STAND_IN_CPU_VERTICES_A_FRAME ||
        StandInEntryOfDraw(StandInRateOfDraw()) == nullptr) {
        return false;
    }
    if (stand_in_cpu_draw) {
        // (One of the same batch came before)
        EndStandInCpuShading();
    }
    stand_in_cpu_vertices += vertices;
    stand_in_cpu_logged_vertices += vertices;
    stand_in_cpu_taken++;
    stand_in_cpu_draw = true;
    stand_in_cpu_started = std::chrono::steady_clock::now();
    return true;
}

void RasterizerVulkan::EndStandInCpuShading() {
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                stand_in_cpu_started)
                          .count();
    stand_in_cpu_shading_ms += ms;
    stand_in_cpu_frame_ms += ms;
    stand_in_cpu_longest_ms = std::max(stand_in_cpu_longest_ms, ms);
}

RasterizerVulkan::StandInEntry* RasterizerVulkan::StandInEntryOfDraw(u32 rate) {
    if (user_config.use_custom_normal) {
        return nullptr;
    }
    if (stand_in_configs.size() >= 4096) {
        stand_in_configs.clear();
    }
    // (By the shader, by what unit 0 holds and by how coarsely the draw is shaded: draws whose
    // colour nobody reads share a shader whatever kind of texture is bound there, and the
    // stand-in has to declare that kind; and the configuration says the rate)
    const PipelineCache::ChosenShader own = pipeline_cache.ChosenFor(ProgramType::FS);
    const auto bound_to_unit_0 = regs.texturing.texture0.type.Value();
    const auto [it, is_new] = stand_in_configs.try_emplace(
        Common::HashCombine(own.hash, u64{static_cast<u32>(bound_to_unit_0)}, u64{rate}));
    StandInEntry& entry = it->second;
    if (is_new) {
        // The configuration the draw's own shader is made of (ShaderDiskCache::UseFragmentShader)
        Pica::Shader::FSConfig fs{regs};
        fs.lighting.FoldFlatTables(static_cast<u32>(stand_in_draw.flat_tables),
                                   static_cast<u32>(stand_in_draw.flat_tables >> 32));
        fs.framebuffer.depth_from_viewport.Assign(stand_in_draw.depth_from_viewport);
        fs.texture.rows_from_top.Assign(stand_in_draw.rows_from_top);
        fs.texture.own_pixel.Assign(stand_in_draw.own_pixel);
        if (stand_in_draw.host_scissor &&
            fs.framebuffer.scissor_test_mode == Pica::RasterizerRegs::ScissorMode::Include) {
            fs.framebuffer.scissor_test_mode.Assign(Pica::RasterizerRegs::ScissorMode::Disabled);
        }
        if (stand_in_draw.color_unused) {
            fs.KeepDepthOnly();
        }
        fs.ApplyProfile(stand_in_profile);
        entry.known =
            StandIn::Configure(fs, user_config, bound_to_unit_0, rate, entry.config, entry.variant);
        if (!entry.known) {
            const char* const why = StandIn::WhyNotKnown(fs, user_config, bound_to_unit_0);
            LOG_INFO(Render_Vulkan, "Stand-in fragment shader: a draw it does not know ({})",
                     why ? why : "the procedural texture");
        }
    }
    return entry.known ? &entry : nullptr;
}

GraphicsPipeline* RasterizerVulkan::FindStandIn(PipelineInfo& info,
                                                PipelineCache::Bindings& bindings,
                                                PipelineCache::ChosenShader& own) {
    own = pipeline_cache.ChosenFor(ProgramType::FS);
    const u32 rate = StandInRateOfDraw();
    StandInEntry* const found = StandInEntryOfDraw(rate);
    if (!found) {
        stand_in_not_known++;
        return nullptr;
    }
    StandInEntry& entry = *found;

    pipeline_cache.RestoreShader(
        ProgramType::FS, {stand_in->ShaderOf(entry.variant), StandIn::IdOf(entry.variant, rate)});
    info = pipeline_info;
    // Put together from the draw's vertex stage and the stand-in's fragment stage if both are
    // built. If not, the vertex stage is new as well: the pipeline is built from here on, ahead
    // of those that draws can be left out for (it needs the vertex stage only, which the
    // draw's own pipeline waits for too), and the draw is left out this time.
    GraphicsPipeline* const pipeline = pipeline_cache.FindPipeline(info, true, false);
    if (!pipeline || !pipeline->IsDone()) {
        pipeline_cache.RestoreShader(ProgramType::FS, own);
        stand_in_not_ready++;
        return nullptr;
    }

    // The fragment stage's block with the stand-in's configuration after it, where the set of
    // such draws has it
    auto [data, offset, invalidate] =
        uniform_buffer.Map(uniform_size_aligned_stand_in, uniform_buffer_alignment);
    std::memcpy(data, &fs_data, sizeof(fs_data));
    std::memcpy(data + sizeof(fs_data), &entry.config, sizeof(entry.config));
    uniform_buffer.Commit(uniform_size_aligned_stand_in);
    if (invalidate) {
        // The buffer began anew with this: the draw's other blocks are written again
        vs_data_dirty = true;
        fs_data_dirty = true;
        pica.vs_setup.uniforms_dirty = true;
        UploadUniforms(true);
    }
    bindings = pipeline_cache.CurrentBindings();
    bindings.sets[0] = stand_in_buffer_set;
    bindings.offsets[2] = static_cast<u32>(offset);
    stand_in_draws++;
    return pipeline;
}

u32 RasterizerVulkan::StandInRateOfDraw() const {
    // Shaded coarsely where the GPU can, in squares no larger than a pixel of the console at the
    // scale the draw's own target has. Not every target has the scale games are rendered at: a
    // shadow map keeps the console's size (RasterizerCache::GetFramebufferSurfaces), and is
    // drawn to between the draws of the scene.
    const u32 whole_scale = draw_framebuffer->Scale().Steps() / Common::ResolutionScale::STEPS;
    u32 rate = std::min(instance.MaxShadingRateLog2(), whole_scale >= 4   ? 2u
                                                       : whole_scale >= 2 ? 1u
                                                                          : 0u);
    if ((Common::TraceMarkers::Experiments5() & Common::TraceMarkers::StandInAtFullRate) != 0) {
        rate = 0;
    }
    return StandInShadingRateFor(rate, pipeline_info.state.attachments.sample_count);
}

void RasterizerVulkan::RefreshStandIn() {
    // (Its parts are asked for anew in the shader cache of another title)
    if (stand_in_warmed_for != pipeline_cache.DiskCacheIdentity()) {
        stand_in_warmed_for = pipeline_cache.DiskCacheIdentity();
        stand_in_warmed_rates = 0;
    }
    const u32 rate = StandInRateOfDraw();
    if (((stand_in_warmed_rates >> rate) & 1) != 0) {
        return;
    }
    const bool first = stand_in_warmed_rates == 0;
    stand_in_warmed_rates |= 1u << rate;
    LOG_INFO(Render_Vulkan,
             "Stand-in fragment shader: one fragment for {0}x{0} pixels in targets at {1}x (the "
             "GPU does up to {2}x{2})",
             1u << rate, draw_framebuffer->Scale().Steps() / Common::ResolutionScale::STEPS,
             1u << instance.MaxShadingRateLog2());
    WarmStandIn(rate, first);
}

void RasterizerVulkan::WarmStandIn(u32 rate, bool shadow_map_variants) {
    // A pipeline of each variant with the pass-through vertex shader, for the kind of target
    // games draw their scenes into: built in the background, it leaves the stand-in's fragment
    // stage built, which is the part a draw could not wait for (the driver takes some tenths of
    // a second over it). For targets of another kind the driver has the shader by then.
    const PipelineCache::ChosenShader vs = pipeline_cache.ChosenFor(ProgramType::VS);
    const PipelineCache::ChosenShader gs = pipeline_cache.ChosenFor(ProgramType::GS);
    const PipelineCache::ChosenShader fs = pipeline_cache.ChosenFor(ProgramType::FS);
    PipelineInfo info = pipeline_info;
    info.state.vertex_layout = software_layout;
    info.state.rasterization.topology.Assign(Pica::PipelineRegs::TriangleTopology::List);
    info.state.attachments.color = VideoCore::PixelFormat::RGBA8;
    info.state.attachments.depth = VideoCore::PixelFormat::D24S8;
    info.state.attachments.color_input = 0;
    pipeline_cache.UseTrivialVertexShader(false);
    pipeline_cache.UseTrivialGeometryShader();
    const u32 variants = shadow_map_variants ? StandIn::NUM_VARIANTS : STAND_IN_PLAIN_VARIANTS;
    for (u32 variant = 0; variant < variants; variant++) {
        pipeline_cache.RestoreShader(ProgramType::FS,
                                     {stand_in->ShaderOf(variant), StandIn::IdOf(variant, rate)});
        pipeline_cache.FindPipeline(info, false, false);
    }
    pipeline_cache.RestoreShader(ProgramType::VS, vs);
    pipeline_cache.RestoreShader(ProgramType::GS, gs);
    pipeline_cache.RestoreShader(ProgramType::FS, fs);
}

void RasterizerVulkan::TellDrawReads() {
    if (draw_reads_known) {
        renderpass_cache.NoteDrawReads(
            std::span<const vk::Image>{draw_reads.data(), draw_reads.size()});
    }
}

void RasterizerVulkan::KeepPassOpen() {
    if (renderpass_cache.OpenFramebuffer() != 0 || !draw_framebuffer) {
        return;
    }
    TellDrawReads();
    // (With what is there: whatever the draw was going to overwrite at the pass's beginning,
    // the draws before it in the pass that has ended have drawn there since)
    renderpass_cache.BeginRendering(draw_framebuffer, draw_area, false, false);
    renderpass_cache.SetClearDeferral(false);
}

void RasterizerVulkan::HoldOrRecord(HeldDraw& draw) {
    DepthFirst& state = *depth_first;
    const u32 experiments = Common::TraceMarkers::Experiments4();
    const u32 variants = Common::TraceMarkers::Experiments5();
    const bool log_order = (variants & Common::TraceMarkers::DepthFirstOrderLog) != 0;
    // With the driver that does not hang with it, or where it is asked for: see the note on
    // the driver's hang in the header
    const bool asked_for = depth_first_by_default ||
                           (experiments & Common::TraceMarkers::AlwaysDepthFirst) != 0 ||
                           (variants & Common::TraceMarkers::DepthFirstByTurns) != 0;
    if (state.ends_run || !asked_for || (experiments & Common::TraceMarkers::NoDepthFirst) != 0) {
        // (What was held is before it in the game's order)
        FlushHeldDraws();
        RecordHeld(draw, false);
        if (log_order) {
            state.order += state.veils ? 'V' : state.ends_run ? 'X' : state.eligible ? 'e' : '.';
        }
        return;
    }
    const bool always = (experiments & Common::TraceMarkers::AlwaysDepthFirst) != 0;
    // (The viewport, as four whole numbers in one)
    const auto& viewport = draw.info.dynamic_info.viewport;
    const u64 area = (static_cast<u64>(static_cast<u16>(viewport.left)) << 48) |
                     (static_cast<u64>(static_cast<u16>(viewport.top)) << 32) |
                     (static_cast<u64>(static_cast<u16>(viewport.right)) << 16) |
                     static_cast<u64>(static_cast<u16>(viewport.bottom));
    if (state.eligible) {
        DepthFirst::Target& target =
            state.TargetFor(renderpass_cache.OpenFramebuffer(), area, frame_count);
        target.eligible++;
        const bool worth_it = always || target.eligible_before >= DepthFirst::MIN_ELIGIBLE;
        const bool wanted = worth_it && (always || target.on_now);
        bool made = false;
        if (wanted) {
            state.holding = true;
            made = MakeDepthFirst(draw);
        }
        if (worth_it) {
            // (For the times of passes with and without, see NotePassTime. A pass in which a
            // draw's pipelines were not there yet is neither: both marks, and it is not counted)
            renderpass_cache.NoteDepthFirst(made ? 1 : 2);
        }
    } else if (!state.holding && (variants & Common::TraceMarkers::DepthFirstFromFirstSuch) == 0) {
        // Held from the pass's first draw on, where depth will be drawn first: the draws for
        // depth alone then come before every draw that writes colour, which is what lets the
        // driver keep its coarse depth test for the pass (a draw for depth alone after one that
        // tests depth and writes colour turns its writing off for the rest of the pass: Turnip,
        // "Depth write + no color writes")
        DepthFirst::Target* const target =
            state.Known(renderpass_cache.OpenFramebuffer(), area, frame_count);
        if (target && target->eligible_before >= DepthFirst::MIN_ELIGIBLE &&
            (always || target->on_now)) {
            state.holding = true;
        }
    }
    if (log_order) {
        state.order += draw.first_pipeline ? 'D' : (state.eligible ? 'e' : '.');
        if (state.holding && !draw.first_pipeline && !state.eligible) {
            state.order.back() = 'h';
        }
    }
    if (!state.holding) {
        RecordHeld(draw, false);
        return;
    }
    state.held.push_back(draw);
}

void RasterizerVulkan::PassEnds() {
    FlushHeldDraws();
    DepthFirst& state = *depth_first;
    if (state.order.empty()) {
        return;
    }
    // (Now and then, and of passes with something to draw first)
    const auto such = std::count_if(state.order.begin(), state.order.end(),
                                    [](char letter) { return letter == 'D' || letter == 'e'; });
    if (frame_count % 512 == 0 && such >= DepthFirst::MIN_ELIGIBLE) {
        LOG_INFO(Render_Vulkan,
                 "Depth first, the draws of a pass into {:X} (D depth first, e could be, h held, "
                 ". as it comes, X ends a run, V as X: writes depth and lets colour through, | "
                 "held ones recorded): {}",
                 renderpass_cache.OpenFramebuffer(), state.order);
    }
    state.order.clear();
}

bool RasterizerVulkan::MakeDepthFirst(HeldDraw& draw) {
    using Pica::Shader::Generator::ProgramType;
    // For its depth alone: no colour written, and the fragment shader that goes with that
    const u32 variants = Common::TraceMarkers::Experiments5();
    const PipelineCache::ChosenShader shader = pipeline_cache.ChosenFor(ProgramType::FS);
    if ((variants & Common::TraceMarkers::DepthFirstOwnShader) == 0) {
        pipeline_cache.UseFragmentShader(regs, user_config, true, depth_first->host_scissor, true,
                                         0);
    }
    PipelineInfo first = draw.info;
    first.state.blending.color_write_mask = 0;
    GraphicsPipeline* const first_pipeline = pipeline_cache.FindPipeline(first, false, false);
    pipeline_cache.RestoreShader(ProgramType::FS, shader);
    // In its place in the order: shaded where it is what the depth drawn first left. Its own
    // test, "less or equal" with the depth written again, lets through the same pixels (its
    // depth is there already) and needs no pipeline of its own, but writing the depth a second
    // time costs: Monster Hunter's scene pass 5.83 ms at "equal" against 5.99 (Adreno 650, 7x).
    PipelineInfo then = draw.info;
    GraphicsPipeline* then_pipeline = draw.pipeline;
    if ((variants & Common::TraceMarkers::DepthFirstKeepsTest) == 0) {
        then.state.depth_stencil.depth_compare_op.Assign(Pica::FramebufferRegs::CompareFunc::Equal);
        then.state.depth_stencil.depth_write_enable.Assign(0);
        then_pipeline = pipeline_cache.FindPipeline(then, false, false);
    }
    if (!first_pipeline || !then_pipeline) {
        // (Not built yet: drawn as it is this time, which is as right)
        return false;
    }
    draw.first_info = first;
    draw.first_pipeline = first_pipeline;
    draw.info = then;
    draw.pipeline = then_pipeline;
    return true;
}

void RasterizerVulkan::RecordHeld(const HeldDraw& draw, bool first) {
    if (draw.reads_target && !first) {
        // What the draws before it wrote to the colour attachment has to be there for it
        renderpass_cache.RecordColorInputBarrier();
    }
    pipeline_cache.BindFound(first ? draw.first_pipeline : draw.pipeline,
                             first ? draw.first_info : draw.info, draw.bindings,
                             draw.accelerated ? draw.params.vertex_count : draw.stream_count);
    if (!draw.accelerated) {
        scheduler.Record([this, offset = draw.stream_offset,
                          vertex_count = draw.stream_count](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers(0, stream_buffer.Handle(), offset);
            cmdbuf.draw(vertex_count, 1, 0, 0);
        });
        return;
    }
    scheduler.Record([this, params = draw.params, index = draw.index](vk::CommandBuffer cmdbuf) {
        std::array<vk::DeviceSize, 16> offsets;
        std::transform(params.bindings.begin(), params.bindings.end(), offsets.begin(),
                       [](u32 offset) { return static_cast<vk::DeviceSize>(offset); });
        if (params.in_guest_memory != 0) {
            std::array<vk::Buffer, 16> buffers = vertex_buffers;
            for (u32 i = 0; i < params.binding_count; i++) {
                if ((params.in_guest_memory >> i) & 1) {
                    buffers[i] = guest_memory.Handle();
                }
            }
            cmdbuf.bindVertexBuffers(0, params.binding_count, buffers.data(), offsets.data());
        } else {
            cmdbuf.bindVertexBuffers(0, params.binding_count, vertex_buffers.data(),
                                     offsets.data());
        }
        if (params.is_indexed) {
            cmdbuf.bindIndexBuffer(index.buffer, index.offset, index.type);
            cmdbuf.drawIndexed(params.vertex_count, 1, 0, params.vertex_offset, 0);
        } else {
            cmdbuf.draw(params.vertex_count, 1, 0, 0);
        }
    });
}

void RasterizerVulkan::FlushHeldDraws() {
    DepthFirst& state = *depth_first;
    if (!state.holding) {
        return;
    }
    state.holding = false;
    // (Taken out first: recording must find nothing held)
    std::vector<HeldDraw> draws;
    draws.swap(state.held);
    const u32 variants = Common::TraceMarkers::Experiments5();
    u32 firsts = 0;
    // For depth alone the order is free, the nearest depth is left whichever way: the last draw
    // first. A game that draws what is near last (Monster Hunter 4: its solid draws shade a
    // pixel 2.6 times for the 0.9 times that are seen) then has the near depth down before the
    // far draws come, and they are turned away by the depth test where they would have been
    // drawn and drawn over.
    const bool in_game_order = (variants & Common::TraceMarkers::DepthFirstInGameOrder) != 0;
    for (u32 turn = 0; turn < ((variants & Common::TraceMarkers::DepthFirstTwice) ? 2u : 1u);
         turn++) {
        for (std::size_t i = 0; i < draws.size(); i++) {
            const HeldDraw& draw = draws[in_game_order ? i : draws.size() - 1 - i];
            if (draw.first_pipeline) {
                RecordHeld(draw, true);
                firsts++;
            }
        }
    }
    const bool twice = (variants & Common::TraceMarkers::DepthFirstPlaceTwice) != 0;
    for (const HeldDraw& draw : draws) {
        RecordHeld(draw, false);
        if (twice && draw.first_pipeline) [[unlikely]] {
            RecordHeld(draw, false);
        }
    }
    if ((variants & Common::TraceMarkers::DepthFirstOrderLog) != 0) {
        state.order += '|';
    }
    CITRA_FRAME_DUMP("  vk {} draws that were held recorded, depth first for {} of them",
                     draws.size(), firsts);
    draws.clear();
    state.held.swap(draws);
}

void RasterizerVulkan::NotePassTime(const GpuPassMeter::Sum& sum) {
    const u32 mode = sum.target.depth_first;
    if (mode != 1 && mode != 2) {
        return;
    }
    for (DepthFirst::Target& target : depth_first->targets) {
        if (target.framebuffer == sum.target.framebuffer &&
            target.state == DepthFirst::Target::State::Trying) {
            const std::size_t with = mode == 1 ? 1 : 0;
            target.time_ns[with] += static_cast<u64>(sum.time.count());
            target.passes[with] += sum.passes;
        }
    }
}

bool RasterizerVulkan::SmallDrawMustShow(bool is_indexed) {
    if (Common::TraceMarkers::Experiments2() & Common::TraceMarkers::LegacySmallDrawWait) {
        return true;
    }
    // What is drawn once has to be drawn: nothing would bring it back
    if (!target_redrawn) {
        LOG_SHADER_TIMING("Small draw waits for its pipeline: its target is not drawn anew");
        return true;
    }
    // A quarter of the viewport and more is a pass over the screen, which what is drawn
    // after it builds on; less is a sprite, a glyph or a particle
    constexpr float PASS_SHARE = 0.25f;
    const float share = pica.SmallDrawViewportShare(is_indexed);
    if (share >= PASS_SHARE) {
        // Unless all it does is lay something over what is there: blended with the picture
        // below and leaving depth and stencil as they are, a fade, a tint or a glow comes a
        // frame late as unnoticed as a sprite does. What replaces the picture cannot.
        const auto& blending = pipeline_info.state.blending;
        const bool overlay =
            blending.blend_enable != 0 &&
            blending.dst_color_blend_factor != Pica::FramebufferRegs::BlendFactor::Zero &&
            !pipeline_info.IsDepthWriteEnabled();
        LOG_SHADER_TIMING("Small draw {} its pipeline: {:.0f}% of the viewport{}",
                          overlay ? "left out without" : "waits for", share * 100.f,
                          overlay ? ", laid over what is there" : "");
        return !overlay;
    }
    LOG_SHADER_TIMING("Small draw left out without its pipeline: {:.0f}% of the viewport",
                      share * 100.f);
    return false;
}

Common::Rectangle<u32> RasterizerVulkan::WrittenBy(bool accelerate, bool is_indexed,
                                                   const Common::Rectangle<u32>& draw_rect,
                                                   const VideoCore::ViewportInfo& viewport,
                                                   Common::ResolutionScale res_scale) {
    // A game that scales an image down step by step inside one target (the levels of a glow,
    // side by side) draws a small quad at each step that samples what the step before drew.
    // For each of them the target's second image is brought up to date where the target was
    // written since the last time: with every draw counted as writing all of the rectangle it
    // is confined to that was the whole screen each time, 25 times a frame in Metal Gear
    // Solid: Snake Eater 3D, more pixels copied than drawn.
    if (Common::TraceMarkers::Experiments3() & Common::TraceMarkers::WholeAreaWritten) {
        return draw_rect;
    }
    // The box around the triangles, in the coordinates of the viewport
    Pica::PicaCore::DrawBox box{1.f, -1.f, 1.f, -1.f};
    if (accelerate) {
        if (!pica.SmallDrawBox(is_indexed, box)) {
            return draw_rect;
        }
    } else {
        // Shaded on the CPU, the vertices are here, of one draw or of several drawn together
        constexpr std::size_t MOST_VERTICES = 384;
        if (vertex_batch.empty() || vertex_batch.size() > MOST_VERTICES) {
            return draw_rect;
        }
        for (const HardwareVertex& vertex : vertex_batch) {
            const f32 w = vertex.position.w;
            const f32 x = vertex.position.x / w;
            const f32 y = vertex.position.y / w;
            if (!(w > 0.f) || !std::isfinite(x) || !std::isfinite(y)) {
                return draw_rect;
            }
            box.left = std::min(box.left, std::clamp(x, -1.f, 1.f));
            box.right = std::max(box.right, std::clamp(x, -1.f, 1.f));
            box.bottom = std::min(box.bottom, std::clamp(y, -1.f, 1.f));
            box.top = std::max(box.top, std::clamp(y, -1.f, 1.f));
        }
    }
    if (!(box.right >= box.left && box.top >= box.bottom)) {
        return draw_rect;
    }
    // The viewport of the host puts -1 at its x and y and 1 at the far side, as the console's
    // does. The host shades the vertices itself and may end up a fraction of a pixel away from
    // where they were found here: a pixel of the console on every side covers that.
    const auto along = [](f32 at, f32 start, f32 length) {
        return start + (at + 1.f) * 0.5f * length;
    };
    const s32 spare = static_cast<s32>(res_scale.RoundedUp()) + 1;
    const s32 x0 =
        static_cast<s32>(std::floor(along(box.left, viewport.x, viewport.width))) - spare;
    const s32 x1 =
        static_cast<s32>(std::ceil(along(box.right, viewport.x, viewport.width))) + spare;
    const s32 y0 =
        static_cast<s32>(std::floor(along(box.bottom, viewport.y, viewport.height))) - spare;
    const s32 y1 = static_cast<s32>(std::ceil(along(box.top, viewport.y, viewport.height))) + spare;

    const s32 rect_x0 = static_cast<s32>(std::min(draw_rect.left, draw_rect.right));
    const s32 rect_x1 = static_cast<s32>(std::max(draw_rect.left, draw_rect.right));
    const s32 rect_y0 = static_cast<s32>(std::min(draw_rect.bottom, draw_rect.top));
    const s32 rect_y1 = static_cast<s32>(std::max(draw_rect.bottom, draw_rect.top));
    const u32 left = static_cast<u32>(std::clamp(x0, rect_x0, rect_x1));
    const u32 right = static_cast<u32>(std::clamp(x1, rect_x0, rect_x1));
    const u32 bottom = static_cast<u32>(std::clamp(y0, rect_y0, rect_y1));
    const u32 top = static_cast<u32>(std::clamp(y1, rect_y0, rect_y1));
    if (right - left < draw_rect.GetWidth() || top - bottom < draw_rect.GetHeight()) {
        CITRA_FRAME_DUMP("  vk draw writes only {}x{} at {},{} of its rectangle", right - left,
                         top - bottom, left, bottom);
    }
    return Common::Rectangle<u32>{left, top, right, bottom};
}

void RasterizerVulkan::SetupIndexArray() {
    const bool index_u8 = regs.pipeline.index_array.format == 0;
    const bool native_u8 = index_u8 && instance.IsIndexTypeUint8Supported();
    const u32 index_buffer_size = regs.pipeline.num_vertices * (native_u8 ? 1 : 2);
    const vk::IndexType index_type = native_u8 ? vk::IndexType::eUint8EXT : vk::IndexType::eUint16;

    const PAddr index_addr =
        regs.pipeline.vertex_attributes.GetPhysicalBaseAddress() + regs.pipeline.index_array.offset;
    const u8* index_data =
        memory.GpuRead(index_addr, regs.pipeline.num_vertices * (index_u8 ? 1 : 2));
    memory.NoteGpuReference(index_addr, regs.pipeline.num_vertices * (index_u8 ? 1 : 2),
                            Memory::GpuReference::IndexData);

    // The indices as the game has them, if the device can read them there
    std::optional<u32> in_place;
    if (!index_u8 || native_u8) {
        in_place = guest_memory.Offset(index_data, index_buffer_size);
        if (in_place &&
            ((!index_u8 && *in_place % 2 != 0) || !MayReadInPlace(index_addr, index_buffer_size))) {
            in_place.reset();
        }
    }
    if (watch_data) {
        data_watch.NoteUse(index_data, regs.pipeline.num_vertices * (index_u8 ? 1 : 2), true,
                           in_place.has_value(), scheduler.CurrentTick());
    }
    // Read where they are, the indices cannot change without the watch hearing of it: from
    // here on the range that was worked out for this draw holds until it does
    if (site && !site->has_index_range) {
        site->has_index_range = in_place.has_value();
        site->index_generation = in_place_data.Generation();
    }
    if (in_place) {
        index_binding = {guest_memory.Handle(), *in_place, index_type};
        return;
    }

    auto [index_ptr, index_offset, _] = stream_buffer.Map(index_buffer_size, 2);

    if (index_u8 && !native_u8) {
        u16* index_ptr_u16 = reinterpret_cast<u16*>(index_ptr);
        for (u32 i = 0; i < regs.pipeline.num_vertices; i++) {
            index_ptr_u16[i] = index_data[i];
        }
    } else {
        std::memcpy(index_ptr, index_data, index_buffer_size);
    }

    stream_buffer.Commit(index_buffer_size);
    index_binding = {stream_buffer.Handle(), static_cast<u32>(index_offset), index_type};
}

void RasterizerVulkan::DrawTriangles() {
    if (vertex_batch.empty()) {
        if (stand_in_cpu_draw) {
            // (Nothing of it was left to draw)
            EndStandInCpuShading();
            stand_in_cpu_draw = false;
        }
        return;
    }

    pipeline_info.state.rasterization.topology.Assign(Pica::PipelineRegs::TriangleTopology::List);
    pipeline_info.state.vertex_layout = software_layout;

    pipeline_cache.UseTrivialVertexShader(pica.DrawsWide());
    pipeline_cache.UseTrivialGeometryShader();

    Draw(false, false);
    stand_in_cpu_draw = false;
}

void RasterizerVulkan::NoteDrawOverwrites(bool color, bool depth) {
    next_draw_overwrites_color = color;
    next_draw_overwrites_depth = depth;
}

bool RasterizerVulkan::KeepsListResults() const {
    return (Common::TraceMarkers::Experiments4() & Common::TraceMarkers::LegacyListRepeat) == 0;
}

void RasterizerVulkan::RetireListImage(std::unique_ptr<Surface>& image) {
    if (!retired_list_images.empty()) {
        const u64 free_tick = runtime.GetResourceFreeTick();
        std::erase_if(retired_list_images,
                      [free_tick](const auto& entry) { return free_tick > entry.second; });
    }
    if (image) {
        if (runtime.HasPendingBlits()) {
            // (what waits to be read from it, TextureRuntime::CopyWhenUsed, is read first)
            runtime.CarryOutBlitsFrom(image->SerialIfAny());
        }
        retired_list_images.emplace_back(std::move(image), runtime.GetResourceTick());
    }
}

u64 RasterizerVulkan::KeptListBytes(u32 slot, const Common::Rectangle<u32>& rect,
                                    bool depth) const {
    u64 held = u64{rect.GetWidth()} * rect.GetHeight() * 4 * (depth ? 2 : 1);
    for (u32 other = 0; other < kept_list_results.size(); other++) {
        for (const auto* image :
             {kept_list_results[other].color.get(), kept_list_results[other].depth.get()}) {
            if (other != slot && image != nullptr) {
                held += u64{image->width} * image->height * 4;
            }
        }
    }
    return held;
}

bool RasterizerVulkan::ListResultFits(u32 slot, const Common::Rectangle<s32>& area, bool depth) {
    auto fb_helper = res_cache.GetFramebufferSurfaces(true, depth);
    fb_helper.SetWrittenAttachments(false, false);
    return KeptListBytes(slot, fb_helper.RectOf(area), depth) <= KEPT_LIST_BUDGET;
}

void RasterizerVulkan::ReleaseListResult(u32 slot) {
    if (slot < kept_list_results.size()) {
        RetireListImage(kept_list_results[slot].color);
        RetireListImage(kept_list_results[slot].depth);
    }
}

u32 RasterizerVulkan::VerifyListResult(u32 slot, const Common::Rectangle<s32>& area) {
    if (slot >= kept_list_results.size() || !kept_list_results[slot].color) {
        return ~0u;
    }
    auto fb_helper = res_cache.GetFramebufferSurfaces(true, false);
    fb_helper.SetWrittenAttachments(false, false);
    const Framebuffer* framebuffer = fb_helper.Framebuffer();
    if (!framebuffer->color_id || framebuffer->Samples() > 1) {
        return ~0u;
    }
    const Common::Rectangle<u32> rect = fb_helper.RectOf(area);
    Surface& kept = *kept_list_results[slot].color;
    Surface& target = res_cache.GetSurface(framebuffer->color_id);
    if (kept.pixel_format != target.pixel_format || kept.width != rect.GetWidth() ||
        kept.height != rect.GetHeight()) {
        return ~0u;
    }
    // What the draws left, as an image of the kept one's size
    if (!verify_image || verify_image->pixel_format != kept.pixel_format ||
        verify_image->width != kept.width || verify_image->height != kept.height) {
        VideoCore::SurfaceParams params;
        params.width = kept.width;
        params.height = kept.height;
        params.stride = params.width;
        params.levels = 1;
        params.pixel_format = kept.pixel_format;
        params.type = kept.type;
        params.UpdateParams();
        RetireListImage(verify_image);
        verify_image = std::make_unique<Surface>(runtime, params);
    }
    const VideoCore::TextureCopy copy = {
        .src_level = framebuffer->color_level,
        .dst_level = 0,
        .src_layer = 0,
        .dst_layer = 0,
        .src_offset = {rect.left, rect.bottom},
        .dst_offset = {0, 0},
        .extent = {rect.GetWidth(), rect.GetHeight()},
    };
    if (!runtime.CopyTextures(target, *verify_image, copy)) {
        return ~0u;
    }
    // Both read back in stripes of rows the download buffer holds, and compared
    const u32 bytes_per_pixel = kept.GetInternalBytesPerPixel();
    const u32 row_bytes = kept.width * bytes_per_pixel;
    const u32 rows_at_once = std::max<u32>(1, (4u << 20) / row_bytes);
    std::vector<u8> kept_bytes;
    u32 differing = 0;
    for (u32 row = 0; row < kept.height; row += rows_at_once) {
        const u32 rows = std::min(rows_at_once, kept.height - row);
        const u32 bytes = rows * row_bytes;
        const Common::Rectangle<u32> stripe{0, row + rows, kept.width, row};
        const auto read = [&](Surface& image, std::vector<u8>& out) {
            const VideoCore::StagingData staging = runtime.FindStaging(bytes, false);
            image.Download({staging.offset, bytes, stripe, 0}, staging, true);
            runtime.InvalidateStaging(staging);
            out.assign(staging.mapped.begin(), staging.mapped.begin() + bytes);
        };
        std::vector<u8> drawn_bytes;
        read(kept, kept_bytes);
        read(*verify_image, drawn_bytes);
        for (u32 at = 0; at < bytes; at += bytes_per_pixel) {
            if (std::memcmp(&kept_bytes[at], &drawn_bytes[at], bytes_per_pixel) != 0) {
                differing++;
            }
        }
    }
    return differing;
}

bool RasterizerVulkan::CaptureListResult(u32 slot, const Common::Rectangle<s32>& area, bool depth) {
    if (slot >= kept_list_results.size()) {
        return false;
    }
    // Why an image could not be kept, told once for each reason
    const auto cannot = [this](u32 why, std::string_view text) {
        if ((capture_failures_told & (1u << why)) == 0) {
            capture_failures_told |= 1u << why;
            LOG_INFO(Render_Vulkan, "A list's result could not be kept: {}", text);
        }
        return false;
    };
    auto fb_helper = res_cache.GetFramebufferSurfaces(true, depth);
    // Nothing is drawn here: the target stays as the draws left it
    fb_helper.SetWrittenAttachments(false, false);
    const Framebuffer* framebuffer = fb_helper.Framebuffer();
    if (!framebuffer->color_id) {
        return cannot(0, "no colour target");
    }
    if (depth && !framebuffer->depth_id) {
        return cannot(1, "no depth target where depth is kept");
    }
    if (framebuffer->Samples() > 1) {
        return cannot(2, "multisampled");
    }
    const Common::Rectangle<u32> rect = fb_helper.RectOf(area);
    if (rect.GetWidth() == 0 || rect.GetHeight() == 0) {
        return cannot(3, "an empty area");
    }
    const u64 held = KeptListBytes(slot, rect, depth);
    if (held > KEPT_LIST_BUDGET) {
        return cannot(4, fmt::format("over the budget ({} MiB with this one)", held >> 20));
    }
    KeptListResult& kept = kept_list_results[slot];
    const auto keep = [&](VideoCore::SurfaceId id, u32 level, std::unique_ptr<Surface>& image) {
        Surface& surface = res_cache.GetSurface(id);
        if (!image || image->pixel_format != surface.pixel_format ||
            image->width != rect.GetWidth() || image->height != rect.GetHeight()) {
            // An image of the area's size in the host's pixels, of no guest memory
            VideoCore::SurfaceParams params;
            params.width = rect.GetWidth();
            params.height = rect.GetHeight();
            params.stride = params.width;
            params.levels = 1;
            params.pixel_format = surface.pixel_format;
            params.type = surface.type;
            params.UpdateParams();
            RetireListImage(image);
            image = std::make_unique<Surface>(runtime, params);
        }
        const VideoCore::TextureCopy copy = {
            .src_level = level,
            .dst_level = 0,
            .src_layer = 0,
            .dst_layer = 0,
            .src_offset = {rect.left, rect.bottom},
            .dst_offset = {0, 0},
            .extent = {rect.GetWidth(), rect.GetHeight()},
        };
        return runtime.CopyTextures(surface, *image, copy);
    };
    if (depth) {
        // The depth is copied below, after the copy of the colour has ended the pass that drew
        // it: said now, while that pass is open, so that it stores what is copied
        // (RenderManager::DepthUse)
        Surface& depth_surface = res_cache.GetSurface(framebuffer->depth_id);
        // What a pass that has ended did not store of it is not there to keep: the list is
        // drawn again this time, and its depth is stored from here on (the read is noted)
        const vk::Rect2D kept_area = {
            .offset{.x = static_cast<s32>(rect.left), .y = static_cast<s32>(rect.bottom)},
            .extent{.width = rect.GetWidth(), .height = rect.GetHeight()},
        };
        if (renderpass_cache.DepthLeftUnstored(
                depth_surface.RawImage(), framebuffer->depth_level == 0 ? &kept_area : nullptr)) {
            renderpass_cache.AlwaysStoreDepth(depth_surface.RawImage());
            ReleaseListResult(slot);
            return cannot(7, "its depth was not stored by the pass that drew it");
        }
        runtime.NoteRead(depth_surface, framebuffer->depth_level == 0 ? &rect : nullptr,
                         "a list's result that is kept");
    }
    if (!keep(framebuffer->color_id, framebuffer->color_level, kept.color)) {
        ReleaseListResult(slot);
        return cannot(5, "the colour could not be copied");
    }
    if (depth) {
        if (!keep(framebuffer->depth_id, framebuffer->depth_level, kept.depth)) {
            ReleaseListResult(slot);
            return cannot(6, "the depth could not be copied");
        }
    } else {
        RetireListImage(kept.depth);
    }
    CITRA_FRAME_DUMP("  vk list result kept: {}x{} at {},{}", rect.GetWidth(), rect.GetHeight(),
                     rect.left, rect.bottom);
    return true;
}

bool RasterizerVulkan::RestoreListResult(u32 slot, const Common::Rectangle<s32>& area, bool depth) {
    if (slot >= kept_list_results.size()) {
        return false;
    }
    KeptListResult& kept = kept_list_results[slot];
    if (!kept.color || (depth && !kept.depth)) {
        return false;
    }
    auto fb_helper = res_cache.GetFramebufferSurfaces(true, depth);
    fb_helper.SetWrittenAttachments(false, false);
    const Framebuffer* framebuffer = fb_helper.Framebuffer();
    if (!framebuffer->color_id || (depth && !framebuffer->depth_id) || framebuffer->Samples() > 1) {
        return false;
    }
    const Common::Rectangle<u32> rect = fb_helper.RectOf(area);
    const auto fits = [&](const std::unique_ptr<Surface>& image, VideoCore::SurfaceId id) {
        const Surface& surface = res_cache.GetSurface(id);
        return image->pixel_format == surface.pixel_format && image->width == rect.GetWidth() &&
               image->height == rect.GetHeight();
    };
    if (!fits(kept.color, framebuffer->color_id) ||
        (depth && !fits(kept.depth, framebuffer->depth_id))) {
        return false;
    }
    const auto put_back = [&](VideoCore::SurfaceId id, u32 level, Surface& image) {
        const VideoCore::TextureCopy copy = {
            .src_level = 0,
            .dst_level = level,
            .src_layer = 0,
            .dst_layer = 0,
            .src_offset = {0, 0},
            .dst_offset = {rect.left, rect.bottom},
            .extent = {rect.GetWidth(), rect.GetHeight()},
        };
        return runtime.CopyTextures(image, res_cache.GetSurface(id), copy);
    };
    if (framebuffer->color_level == 0) {
        // All of the colour there is replaced: a target whose picture waits to be copied out
        // leaves its image to that copy (Surface::HandOver). Only the surfaces' numbers are
        // used of the framebuffer from here on.
        runtime.NoteAreaOverwritten(res_cache.GetSurface(framebuffer->color_id), rect);
    }
    if (!put_back(framebuffer->color_id, framebuffer->color_level, *kept.color)) {
        return false;
    }
    if (depth) {
        // The depth and stencil wait until something reads them: where the next list begins
        // by clearing them, nothing does (TextureRuntime::CopyWhenUsed)
        if (framebuffer->depth_level == 0) {
            runtime.CopyWhenUsed(*kept.depth, res_cache.GetSurface(framebuffer->depth_id),
                                 VideoCore::TextureCopy{
                                     .src_level = 0,
                                     .dst_level = 0,
                                     .src_layer = 0,
                                     .dst_layer = 0,
                                     .src_offset = {0, 0},
                                     .dst_offset = {rect.left, rect.bottom},
                                     .extent = {rect.GetWidth(), rect.GetHeight()},
                                 });
        } else if (!put_back(framebuffer->depth_id, framebuffer->depth_level, *kept.depth)) {
            return false;
        }
    }
    // The area counts as drawn to, as it would after the draws
    fb_helper.SetDrawRect(rect);
    fb_helper.SetWrittenAttachments(true, depth);
    CITRA_FRAME_DUMP("  vk list result put back: {}x{} at {},{}", rect.GetWidth(), rect.GetHeight(),
                     rect.left, rect.bottom);
    return true;
}

bool RasterizerVulkan::Draw(bool accelerate, bool is_indexed) {
    MICROPROFILE_SCOPE(Vulkan_Drawing);
    SyncDrawState();

    const bool shadow_rendering = regs.framebuffer.IsShadowRendering();
    const bool has_stencil = regs.framebuffer.HasStencil();

    const bool write_color_fb = shadow_rendering || pipeline_info.GetFinalColorWriteMask(instance);
    const bool write_depth_fb = pipeline_info.IsDepthWriteEnabled();
    const bool needs_color_fb =
        regs.framebuffer.framebuffer.GetColorBufferPhysicalAddress() != 0 && write_color_fb;
    const bool needs_depth_fb =
        !shadow_rendering && regs.framebuffer.framebuffer.GetDepthBufferPhysicalAddress() != 0 &&
        (write_depth_fb || regs.framebuffer.output_merger.depth_test_enable != 0 ||
         (has_stencil && pipeline_info.state.depth_stencil.stencil_test_enable));

    // Games alternate between draws that only touch depth and draws that touch colour (depth
    // pre-passes, occluders for glows, 2D layers). Selecting a different attachment set for each
    // would end the render pass every time, which on tile-based GPUs means storing and reloading
    // the whole target. So an attachment stays bound for as long as consecutive draws render to
    // the same guest target; the write masks and depth state already keep it untouched.
    const auto& fb_regs = regs.framebuffer.framebuffer;
    const BoundTarget target{
        .color_addr = fb_regs.GetColorBufferPhysicalAddress(),
        .depth_addr = fb_regs.GetDepthBufferPhysicalAddress(),
        .width = fb_regs.GetWidth(),
        .height = fb_regs.GetHeight(),
        .color_format = static_cast<u32>(fb_regs.color_format.Value()),
        .depth_format = static_cast<u32>(fb_regs.depth_format.Value()),
    };
    const bool same_target =
        bound_target.valid && !shadow_rendering && bound_target.color_addr == target.color_addr &&
        bound_target.depth_addr == target.depth_addr && bound_target.width == target.width &&
        bound_target.height == target.height && bound_target.color_format == target.color_format &&
        bound_target.depth_format == target.depth_format &&
        !(Common::TraceMarkers::Experiments() & Common::TraceMarkers::LegacyAttachments);
    const bool using_color_fb = needs_color_fb || (same_target && bound_target.color);
    const bool using_depth_fb = needs_depth_fb || (same_target && bound_target.depth);
    if (!same_target || target_use_frame != frame_count) {
        TargetUse& use = target_use[target.color_addr != 0 ? target.color_addr : target.depth_addr];
        if (use.last != frame_count) {
            use.before = use.last;
            use.last = frame_count;
        }
        // Drawn to a few frames ago too: a game at 20 frames a second draws every third
        target_redrawn = use.before != 0 && frame_count - use.before <= 4;
        target_use_frame = frame_count;
    }
    bound_target = target;
    bound_target.color = using_color_fb;
    bound_target.depth = using_depth_fb;
    bound_target.valid = !shadow_rendering;

    // Getting the target ready brings to it what the game filled its memory with. That is
    // held back until the render pass begins, which can then clear instead of load.
    renderpass_cache.SetClearDeferral(true);
    // A draw that replaces depth and stencil in all of its viewport needs nothing of what the
    // depth buffer held there, which can be costly to bring (RasterizerCache::ValidateSurface)
    const bool depth_overwritten =
        next_draw_overwrites_depth && write_depth_fb && !shadow_rendering &&
        (Common::TraceMarkers::Experiments3() & Common::TraceMarkers::LoadOverwrittenDepth) == 0;
    // (Whatever of that ends the pass that is open: this draw goes on where that pass was.
    // And whatever it ends that had this draw's depth buffer leaves it for this draw.)
    renderpass_cache.NoteDrawGetsReady(same_target, shadow_rendering ? 0 : target.depth_addr,
                                       depth_overwritten);
    auto fb_helper =
        res_cache.GetFramebufferSurfaces(using_color_fb, using_depth_fb, depth_overwritten);
    // A draw that only tests depth leaves the depth buffer as it was: it is not written, and
    // other surfaces of the same memory keep what they hold. (Dragon Quest VIII tests its
    // scene's depth, a buffer of 512x400, through a target of 512x512 at the same address
    // and then goes on with the scene: counted as written, the depth went back into the
    // scene's own image by a copy of all of it, every frame.)
    fb_helper.SetWrittenAttachments(needs_color_fb, needs_depth_fb && write_depth_fb);
    const Framebuffer* framebuffer = fb_helper.Framebuffer();
    if (!framebuffer->Handle()) {
        renderpass_cache.SetClearDeferral(false);
        return true;
    }

    const auto draw_rect = fb_helper.DrawRect();
    draw_framebuffer = framebuffer;
    draw_area = draw_rect;
    if (draw_rect.GetArea() == 0) {
        renderpass_cache.SetClearDeferral(false);
        return true;
    }

    // A draw that begins a render pass by filling all it covers with one depth and stencil, and
    // one colour or none: the quad a game clears its scene's target with before the scene
    // (Monster Hunter 4 Ultimate). Done as the clears the pass begins with (DrawAsDepthClear):
    // a GPU that renders in tiles then has the depth from the start, to cull hidden geometry
    // with, and does not draw the quad.
    if (next_draw_overwrites_depth && draw_vertex_depth && write_depth_fb && needs_depth_fb &&
        !shadow_rendering && framebuffer->Samples() == 1 && framebuffer->color_level == 0 &&
        framebuffer->depth_level == 0 && framebuffer->depth_id &&
        framebuffer->Format(SurfaceType::Depth) != VideoCore::PixelFormat::Invalid &&
        renderpass_cache.OpenFramebuffer() !=
            reinterpret_cast<uintptr_t>(static_cast<VkFramebuffer>(framebuffer->Handle())) &&
        (Common::TraceMarkers::Experiments5() & Common::TraceMarkers::LegacyDepthQuadClears) == 0) {
        using CompareFunc = Pica::FramebufferRegs::CompareFunc;
        const auto& merger = regs.framebuffer.output_merger;
        const auto& stencil = merger.stencil_test;
        // Every fragment of the draw is written: no test or scissor leaves any out
        const bool writes_all =
            merger.fragment_operation_mode ==
                Pica::FramebufferRegs::FragmentOperationMode::Default &&
            (!merger.alpha_test.enable || merger.alpha_test.func == CompareFunc::Always) &&
            (!merger.depth_test_enable || merger.depth_test_func == CompareFunc::Always) &&
            regs.rasterizer.scissor_test.mode != Pica::RasterizerRegs::ScissorMode::Exclude;
        // The stencil it leaves: the reference, where every fragment replaces all of its bits
        std::optional<u8> stencil_value;
        if (!has_stencil) {
            stencil_value = u8{0};
        } else if (stencil.enable && stencil.func == CompareFunc::Always &&
                   stencil.action_depth_pass == Pica::FramebufferRegs::StencilAction::Replace &&
                   stencil.write_mask == 0xFF) {
            stencil_value = static_cast<u8>(stencil.reference_value.Value());
        }
        // The colour it leaves: one colour, or none written
        std::optional<std::array<u8, 4>> colour;
        bool colour_known = !needs_color_fb;
        if (needs_color_fb && next_draw_overwrites_color &&
            framebuffer->Format(SurfaceType::Color) != VideoCore::PixelFormat::Invalid) {
            colour = ConstantDrawColour(regs, draw_vertex_colour, nullptr, true);
            colour_known = colour.has_value();
        }
        if (writes_all && stencil_value && colour_known) {
            Common::Rectangle<s32> area{static_cast<s32>(draw_rect.left),
                                        static_cast<s32>(draw_rect.top),
                                        static_cast<s32>(draw_rect.right),
                                        static_cast<s32>(draw_rect.bottom)};
            if (regs.rasterizer.scissor_test.mode == Pica::RasterizerRegs::ScissorMode::Include) {
                const auto scissor = fb_helper.Scissor();
                area.left = std::max(area.left, scissor.left);
                area.bottom = std::max(area.bottom, scissor.bottom);
                area.right = std::min(area.right, scissor.right);
                area.top = std::min(area.top, scissor.top);
            }
            if (area.right > area.left && area.top > area.bottom) {
                if (colour && framebuffer->color_id) {
                    // All of the colour there is replaced: a target whose picture waits to be
                    // copied out leaves its image to that copy and goes on in another
                    // (Surface::HandOver), before anything of the clear is recorded
                    runtime.NoteAreaOverwritten(
                        res_cache.GetSurface(framebuffer->color_id),
                        Common::Rectangle<u32>{
                            static_cast<u32>(area.left), static_cast<u32>(area.top),
                            static_cast<u32>(area.right), static_cast<u32>(area.bottom)});
                    framebuffer = fb_helper.Refresh();
                    draw_framebuffer = framebuffer;
                }
                if (DrawAsDepthClear(framebuffer, area, *draw_vertex_depth, *stencil_value,
                                     colour)) {
                    renderpass_cache.SetClearDeferral(false);
                    return true;
                }
            }
        }
    }

    // A draw that fills all it covers with one colour that the registers tell is a clear: a
    // quad most games clear a target with. The clear writes the same bytes without the draw's
    // shader, pipeline and textures (ConstantDrawColour says when that holds).
    if (next_draw_overwrites_color && needs_color_fb && !shadow_rendering &&
        framebuffer->Samples() == 1 && framebuffer->color_level == 0 &&
        framebuffer->Format(SurfaceType::Color) != VideoCore::PixelFormat::Invalid &&
        (Common::TraceMarkers::Experiments4() & Common::TraceMarkers::LegacyQuadClears) == 0) {
        u32 why = 0;
        const auto colour = ConstantDrawColour(regs, draw_vertex_colour, &why);
        Common::Hitches::NoteFullAreaDraw(why);
        if (colour) {
            Common::Rectangle<s32> area{static_cast<s32>(draw_rect.left),
                                        static_cast<s32>(draw_rect.top),
                                        static_cast<s32>(draw_rect.right),
                                        static_cast<s32>(draw_rect.bottom)};
            if (regs.rasterizer.scissor_test.mode == Pica::RasterizerRegs::ScissorMode::Include) {
                const auto scissor = fb_helper.Scissor();
                area.left = std::max(area.left, scissor.left);
                area.bottom = std::max(area.bottom, scissor.bottom);
                area.right = std::min(area.right, scissor.right);
                area.top = std::min(area.top, scissor.top);
            }
            if (area.right > area.left && area.top > area.bottom) {
                if (framebuffer->color_id) {
                    Surface& color_target = res_cache.GetSurface(framebuffer->color_id);
                    const Common::Rectangle<u32> cleared{
                        static_cast<u32>(area.left), static_cast<u32>(area.top),
                        static_cast<u32>(area.right), static_cast<u32>(area.bottom)};
                    // (As above; and what still waits to be read from the target is read before
                    // the clear, which nothing said of this way of clearing)
                    runtime.NoteAreaOverwritten(color_target, cleared);
                    color_target.NoteWritten(cleared);
                    framebuffer = fb_helper.Refresh();
                    draw_framebuffer = framebuffer;
                }
                DrawAsClear(framebuffer, draw_rect, area, *colour);
                renderpass_cache.SetClearDeferral(false);
                return true;
            }
        }
    }

    // A draw tests and writes its depth target without asking the surface for its image: what
    // waits to be put there (a list's depth put back, TextureRuntime::CopyWhenUsed) goes there
    // first
    if (framebuffer->depth_id && runtime.HasPendingBlits()) [[unlikely]] {
        runtime.CarryOutBlitsInto(res_cache.GetSurface(framebuffer->depth_id).SerialIfAny());
    }

    // A draw that takes its colour target as a texture, at the pixel each fragment is written
    // to: a filter over the picture done in place (Monster Hunter 4 Ultimate runs three of them
    // a frame over the target both its screens are drawn into). Its shader reads the pixel
    // from the framebuffer, which a GPU that renders in tiles has at hand, and the draw stays
    // in the pass with what was drawn before it and what comes after. Otherwise the target
    // has to be in a second image for the draw to sample the first: the pass ends and is
    // stored, what the draw does not cover is copied across, and the next pass loads again.
    // The target is drawn as one that is read like this from here on (its passes have the
    // colour attachment as an input, and the pipelines of all draws into it are made for such
    // passes), until no draw has done so for a while. Off with `debug.azahar.experiment5`
    // 262144.
    // Not where the second image costs nothing: a draw that overwrites all of its area in a
    // target of which nothing else has changed since the draw before it of this kind (Kid
    // Icarus: Uprising runs one such filter a frame, as the first draw of its pass). The
    // target then changes places with its second image, nothing is copied, and no pass has
    // to read what it writes, which is not free everywhere: a GPU without coherent caches for
    // its framebuffer compression (an Adreno 6xx) draws the primitives of a reading draw one
    // at a time when it renders direct, and Mesa's driver for it renders every pass of such
    // a target in tiles instead (that game at 7x on an Adreno 650: 12.7 ms of GPU a VBlank
    // read in place against 11.3 with the second image; Monster Hunter 4 Ultimate, whose
    // filters leave parts of the target to copy, 14.3 against 15.2). So a target is read in
    // place once changing places has had to copy at three of its last eight times
    // (Surface::SwapsCost).
    // And never where the driver draws such a pass one primitive at a time whatever is drawn in
    // it, which the app's own driver says of itself where it renders every pass direct on such
    // a GPU (Instance::OwnPixelReadsByPrimitive; Monster Hunter 4 Ultimate at 7x on an Adreno
    // 650 with that driver: 28 to 36 ms of GPU a VBlank read in place, 13 to 14 with the
    // second image).
    u32 own_pixel_units = 0;
    if (framebuffer->color_id && !shadow_rendering) {
        Surface& color_target = res_cache.GetSurface(framebuffer->color_id);
        const u32 frame = static_cast<u32>(frame_count);
        const bool reads_own =
            draw_own_pixel_units != 0 && write_color_fb && framebuffer->Samples() == 1 &&
            framebuffer->color_level == 0 && !instance.OwnPixelReadsByPrimitive() &&
            (Common::TraceMarkers::Experiments5() & Common::TraceMarkers::LegacyOwnPixelSwaps) == 0;
        // (As SyncTextureUnits takes the second image)
        const bool second_image_does =
            reads_own && !color_target.read_in_place && next_draw_overwrites_color &&
            !pipeline_info.state.blending.rgb_blend_emulation &&
            !pipeline_info.state.blending.alpha_blend_emulation &&
            (Common::TraceMarkers::Experiments() & Common::TraceMarkers::LegacyAttachments) == 0 &&
            color_target.CanSwapForOverwrite() && !color_target.SwapsCost();
        if (reads_own && !second_image_does && color_target.MakeReadInPlace()) {
            if (!color_target.read_in_place) {
                LOG_INFO(Render_Vulkan,
                         "Target {:08X} is read by draws into it at their own pixels: from the "
                         "framebuffer from here on",
                         color_target.addr);
            }
            color_target.read_in_place = true;
            color_target.read_in_place_frame = frame;
            own_pixel_units = draw_own_pixel_units;
        } else if (color_target.read_in_place &&
                   frame - color_target.read_in_place_frame > READ_IN_PLACE_FRAMES) {
            color_target.read_in_place = false;
        }
        // (For the target as it is now: other images, or passes of the other kind)
        framebuffer = fb_helper.Refresh();
        draw_framebuffer = framebuffer;
    }

    pipeline_info.state.attachments.color = framebuffer->Format(SurfaceType::Color);
    pipeline_info.state.attachments.depth = framebuffer->Format(SurfaceType::Depth);
    pipeline_info.state.attachments.sample_count = framebuffer->Samples();
    pipeline_info.state.attachments.color_input =
        framebuffer->color_input && framebuffer->Samples() == 1 &&
                framebuffer->Format(SurfaceType::Color) != VideoCore::PixelFormat::Invalid
            ? 1
            : 0;

    // Update scissor uniforms
    const auto [scissor_x1, scissor_y2, scissor_x2, scissor_y1] = fb_helper.Scissor();
    if (fs_data.scissor_x1 != scissor_x1 || fs_data.scissor_x2 != scissor_x2 ||
        fs_data.scissor_y1 != scissor_y1 || fs_data.scissor_y2 != scissor_y2) {

        fs_data.scissor_x1 = scissor_x1;
        fs_data.scissor_x2 = scissor_x2;
        fs_data.scissor_y1 = scissor_y1;
        fs_data.scissor_y2 = scissor_y2;
        fs_data_dirty = true;
    }

    // Sync and bind the texture surfaces
    bool overwrites_color = next_draw_overwrites_color && write_color_fb && !shadow_rendering;
    const bool overwrites_depth = next_draw_overwrites_depth && write_depth_fb && !shadow_rendering;
    SyncTextureUnits(framebuffer, draw_rect, overwrites_color, own_pixel_units);
    framebuffer = fb_helper.Refresh();
    draw_framebuffer = framebuffer;
    if (own_pixel != 0) {
        // (What it overwrites it reads first: a pass that begins with it loads the colour)
        overwrites_color = false;
    }
    SyncUtilityTextures(framebuffer);
    if (Common::Hitches::IsEnabled() && !regs.lighting.disable) [[unlikely]] {
        // Lights that add no colour, to see what leaving their lookups out would come to
        const u32 lights = regs.lighting.max_light_index + 1;
        u32 colourless = 0;
        for (u32 n = 0; n < lights; n++) {
            const auto& light = regs.lighting.light[regs.lighting.light_enable.GetNum(n)];
            const auto none = [](const Pica::LightingRegs::LightColor& colour) {
                return colour.r == 0 && colour.g == 0 && colour.b == 0;
            };
            if (none(light.ambient) && none(light.diffuse) && none(light.specular_0) &&
                none(light.specular_1)) {
                colourless++;
            }
        }
        Common::Hitches::NoteLitDraw(lights, colourless);
    }

    // Sync and bind the shader. With Z-buffering the viewport applies the PICA depth range, so
    // the shader does not write depth and the host GPU can reject hidden fragments early.
    const auto depth_range =
        (Common::TraceMarkers::Experiments() & Common::TraceMarkers::LegacyDepthWrite)
            ? std::nullopt
            : Pica::Shader::GetViewportDepthRange(regs.rasterizer);
    // A scissor that keeps the inside of a rectangle is done with the scissor of the draw
    const bool host_scissor =
        regs.rasterizer.scissor_test.mode == Pica::RasterizerRegs::ScissorMode::Include &&
        (Common::TraceMarkers::Experiments() & Common::TraceMarkers::LegacyScissor) == 0;
    // A draw that writes no colour (a stencil mask, depth-only geometry) still has the scene's
    // lighting and combiner state set. Unless the alpha test can drop fragments by it, or the
    // shader writes a shadow map itself, what that state computes goes nowhere: such a draw
    // gets a shader without it. A GPU that cannot leave an unused fragment shader out runs it
    // for every pixel otherwise (an Adreno 6xx does: 1.9 ms for one mask of 1.2 million pixels
    // in Luigi's Mansion: Dark Moon at 5x).
    const auto& alpha_test = regs.framebuffer.output_merger.alpha_test;
    const bool color_unused =
        !write_color_fb && !shadow_rendering &&
        (alpha_test.enable == 0 || alpha_test.func == Pica::FramebufferRegs::CompareFunc::Always) &&
        (Common::TraceMarkers::Experiments() & Common::TraceMarkers::LegacyColourlessShader) == 0;
    // The lighting tables first: those that hold 0 or 1 throughout are put in the shader
    SyncAndUploadLUTsLF();
    const bool fold_tables =
        !regs.lighting.disable &&
        (Common::TraceMarkers::Experiments4() & Common::TraceMarkers::LegacyFlatTables) == 0;
    const u64 flat_tables =
        fold_tables ? u64{lut_flat_zero} | (u64{lut_flat_one} << 32) : u64{0};
    stand_in_draw = StandInDraw{
        .depth_from_viewport = depth_range.has_value(),
        .host_scissor = host_scissor,
        .color_unused = color_unused,
        .rows_from_top = rows_from_top,
        .own_pixel = own_pixel,
        .flat_tables = flat_tables,
    };
    if (site_matches && site->has_fs && site->fs_depth_from_viewport == depth_range.has_value() &&
        site->fs_host_scissor == host_scissor && site->fs_color_unused == color_unused &&
        site->fs_rows_from_top == rows_from_top && site->fs_own_pixel == own_pixel &&
        site->fs_flat_tables == flat_tables) {
        pipeline_cache.RestoreShader(ProgramType::FS, site->fs);
    } else {
        pipeline_cache.UseFragmentShader(regs, user_config, depth_range.has_value(), host_scissor,
                                         color_unused, rows_from_top,
                                         static_cast<u32>(flat_tables),
                                         static_cast<u32>(flat_tables >> 32), own_pixel);
        if (site) {
            site->fs = pipeline_cache.ChosenFor(ProgramType::FS);
            site->has_fs = true;
            site->fs_depth_from_viewport = depth_range.has_value();
            site->fs_host_scissor = host_scissor;
            site->fs_color_unused = color_unused;
            site->fs_rows_from_top = static_cast<u8>(rows_from_top);
            site->fs_own_pixel = static_cast<u8>(own_pixel);
            site->fs_flat_tables = flat_tables;
        }
    }
    pipeline_info.dynamic_info.depth_min = depth_range ? depth_range->min_depth : 0.f;
    pipeline_info.dynamic_info.depth_max = depth_range ? depth_range->max_depth : 1.f;
    if (Common::Hitches::IsEnabled()) [[unlikely]] {
        // Measuring: what differs in the key of the fragment shader where it changes
        const u64 fs_hash = pipeline_cache.ChosenFor(ProgramType::FS).hash;
        if (fs_hash != census_fs_hash) {
            census_fs_hash = fs_hash;
            Pica::Shader::FSConfig fs{regs};
            fs.lighting.FoldFlatTables(static_cast<u32>(flat_tables),
                                       static_cast<u32>(flat_tables >> 32));
            fs.framebuffer.depth_from_viewport.Assign(depth_range.has_value());
            fs.texture.rows_from_top.Assign(rows_from_top);
            fs.texture.own_pixel.Assign(own_pixel);
            if (host_scissor && fs.framebuffer.scissor_test_mode ==
                                    Pica::RasterizerRegs::ScissorMode::Include) {
                fs.framebuffer.scissor_test_mode.Assign(
                    Pica::RasterizerRegs::ScissorMode::Disabled);
            }
            if (color_unused) {
                fs.KeepDepthOnly();
            }
            NoteFragmentShaderChange(fs);
        }
    }

    // Sync the LUTs within the texture buffer
    SyncAndUploadLUTs();
    UploadUniforms(accelerate);
    if (!regs.lighting.disable) {
        CountLightingLookups(static_cast<u64>(draw_rect.GetWidth()) * draw_rect.GetHeight());
    }

    // Begin rendering
    CITRA_FRAME_DUMP("  vk draw rect {},{} {}x{}", draw_rect.left, draw_rect.bottom,
                     draw_rect.GetWidth(), draw_rect.GetHeight());
#ifdef CITRA_ENABLE_TRACE_MARKERS
    if (VideoCore::FrameStateDump::IsActive() && !regs.lighting.disable) {
        // What the lighting tables of this draw hold: the range of their values, and whether
        // they are flat (one value, no slope), in which case a lookup tells nothing
        const auto describe = [&](std::string_view name, u32 index) {
            const auto& lut = pica.lighting.luts[index];
            f32 low = 1.f, high = 0.f;
            bool flat = true;
            for (const auto& entry : lut) {
                low = std::min(low, entry.ToFloat());
                high = std::max(high, entry.ToFloat());
                flat = flat && entry.DiffToFloat() == 0.f;
            }
            flat = flat && low == high;
            return fmt::format(" {}={:.3f}..{:.3f}{}", name, low, high, flat ? " flat" : "");
        };
        std::string text = "  luts:";
        text += describe("D0", 0) + describe("D1", 1) + describe("FR", 3) + describe("RB", 4) +
                describe("RG", 5) + describe("RR", 6);
        for (u32 i = 0; i <= regs.lighting.max_light_index; i++) {
            const u32 num = regs.lighting.light_enable.GetNum(i);
            text += describe(fmt::format("SP{}", num), 8 + num);
            text += describe(fmt::format("DA{}", num), 16 + num);
        }
        CITRA_FRAME_DUMP("{}", text);
    }
#endif
    if (framebuffer->color_id) {
        // Where the colour target is written: its second image is kept up with it only there
        Surface& color_target = res_cache.GetSurface(framebuffer->color_id);
        if (shadow_rendering) {
            color_target.NoteAllWritten();
        } else if (color_target.TracksWritten()) {
            color_target.NoteWritten(WrittenBy(accelerate, is_indexed, draw_rect,
                                               fb_helper.Viewport(), color_target.GetResScale()));
        } else {
            color_target.NoteWritten(draw_rect);
        }
    }
    // The draw is confined to that rectangle. If it overwrites all of it and a render pass
    // begins with it, there is nothing in the rectangle for the pass to load.
    TellDrawReads();
    {
        // Whether the draw's outcome depends on what its depth and stencil buffer holds: a
        // depth test that can fail, or a stencil test. (One that always passes only writes.)
        using CompareFunc = Pica::FramebufferRegs::CompareFunc;
        const auto& merger = regs.framebuffer.output_merger;
        const bool tests_depth =
            framebuffer->depth_id && !shadow_rendering &&
            ((merger.depth_test_enable != 0 &&
              merger.depth_test_func.Value() != CompareFunc::Always &&
              merger.depth_test_func.Value() != CompareFunc::Never) ||
             (has_stencil && pipeline_info.state.depth_stencil.stencil_test_enable));
        renderpass_cache.NoteDrawTestsDepth(tests_depth);
    }
    renderpass_cache.BeginRendering(framebuffer, draw_rect, overwrites_color, overwrites_depth);
    renderpass_cache.SetClearDeferral(false);

    // Configure viewport and scissor
    const auto viewport = fb_helper.Viewport();
    pipeline_info.dynamic_info.viewport = Common::Rectangle<f32>{
        viewport.x,
        viewport.y,
        viewport.x + viewport.width,
        viewport.y + viewport.height,
    };
    pipeline_info.dynamic_info.scissor = draw_rect;
    if (host_scissor) {
        // The same pixels the shader's test would keep: those from x1, y1 up to x2, y2
        const s32 left = std::max(static_cast<s32>(draw_rect.left), scissor_x1);
        const s32 right = std::max(left, std::min(static_cast<s32>(draw_rect.right), scissor_x2));
        const s32 bottom = std::max(static_cast<s32>(draw_rect.bottom), scissor_y1);
        const s32 top = std::max(bottom, std::min(static_cast<s32>(draw_rect.top), scissor_y2));
        pipeline_info.dynamic_info.scissor =
            Common::Rectangle<u32>{static_cast<u32>(left), static_cast<u32>(top),
                                   static_cast<u32>(right), static_cast<u32>(bottom)};
    }

    // Whether the draw's depth can be drawn first, and whether it ends a run of draws held back
    // for that: see DepthFirst for why these and no others
    {
        using Func = Pica::FramebufferRegs::CompareFunc;
        using Factor = Pica::FramebufferRegs::BlendFactor;
        using Equation = Pica::FramebufferRegs::BlendEquation;
        const auto& depth_stencil = pipeline_info.state.depth_stencil;
        const auto& blending = pipeline_info.state.blending;
        const Func func = depth_stencil.depth_compare_op;
        const bool writes_depth =
            depth_stencil.depth_test_enable && depth_stencil.depth_write_enable;
        const bool usual =
            !shadow_rendering && regs.framebuffer.output_merger.fragment_operation_mode ==
                                     Pica::FramebufferRegs::FragmentOperationMode::Default;
        const bool replaces = blending.blend_enable
                                  ? blending.src_color_blend_factor == Factor::One &&
                                        blending.dst_color_blend_factor == Factor::Zero &&
                                        blending.src_alpha_blend_factor == Factor::One &&
                                        blending.dst_alpha_blend_factor == Factor::Zero &&
                                        blending.color_blend_eq == Equation::Add &&
                                        blending.alpha_blend_eq == Equation::Add
                                  : blending.logic_op == Pica::FramebufferRegs::LogicOp::Copy;
        // Covers what is below it wherever it passes: all four channels, nothing mixed in
        const bool covers = replaces && !blending.rgb_blend_emulation &&
                            !blending.alpha_blend_emulation && blending.color_write_mask == 0xF &&
                            !color_unused;
        // A draw that writes depth where it lets what is below show (blended, or without all
        // the channels): a solid draw behind it that comes after it is not seen, and yet its
        // depth, drawn first, would turn away what was drawn before both and shows through
        depth_first->veils =
            writes_depth && !covers &&
            (Common::TraceMarkers::Experiments5() & Common::TraceMarkers::DepthFirstPastVeils) == 0;
        depth_first->ends_run = !usual || depth_stencil.stencil_test_enable || depth_first->veils ||
                                (writes_depth && func != Func::LessThan &&
                                 func != Func::LessThanOrEqual && func != Func::Never);
        const auto scissor_mode = regs.rasterizer.scissor_test.mode.Value();
        const bool scissor_outside_shader =
            scissor_mode == Pica::RasterizerRegs::ScissorMode::Disabled ||
            (scissor_mode == Pica::RasterizerRegs::ScissorMode::Include && host_scissor);
        depth_first->eligible = accelerate && !depth_first->ends_run && writes_depth &&
                                func == Func::LessThanOrEqual && needs_color_fb && needs_depth_fb &&
                                framebuffer->color_id && framebuffer->depth_id && covers &&
                                depth_range.has_value() &&
                                (alpha_test.enable == 0 || alpha_test.func == Func::Always) &&
                                scissor_outside_shader && !regs.rasterizer.clip_enable;
        depth_first->host_scissor = host_scissor;
    }

    // Draw the vertex batch
    bool succeeded = true;
    if (accelerate) {
        succeeded = AccelerateDrawBatchInternal(is_indexed);
    } else {
        const u32 vertex_count = static_cast<u32>(vertex_batch.size());
        const u32 vertex_size = vertex_count * sizeof(HardwareVertex);
        const auto [buffer, offset, _] = stream_buffer.Map(vertex_size, sizeof(HardwareVertex));

        std::memcpy(buffer, vertex_batch.data(), vertex_size);
        stream_buffer.Commit(vertex_size);

        // (For the log: what shading a draw here for the stand-in took, and what drawing it takes)
        if (stand_in_cpu_draw) {
            EndStandInCpuShading();
        }
        const auto cpu_draw_start = std::chrono::steady_clock::now();

        HeldDraw draw{};
        // Such a draw waits for its pipeline. Where the stand-in is asked for it does not, if
        // the pipeline with that is there: its own is built behind it.
        PipelineCache::ChosenShader own_shader{};
        bool stood_in = false;
        if (stand_in) {
            RefreshStandIn();
            draw.pipeline = pipeline_cache.FindPipeline(pipeline_info, false, false);
            if (!draw.pipeline) {
                draw.pipeline = FindStandIn(draw.info, draw.bindings, own_shader);
                stood_in = draw.pipeline != nullptr;
            }
        }
        // (A draw shaded here only so as not to be left out is not waited for: StandInOnCpu)
        if (!draw.pipeline && !stand_in_cpu_draw) {
            draw.pipeline = pipeline_cache.FindPipeline(pipeline_info, true);
        }
        if (stand_in_cpu_draw && stood_in) {
            stand_in_cpu_draws++;
        } else if (stand_in_cpu_draw && !draw.pipeline) {
            // (Neither its own pipeline, built meanwhile, nor the stand-in's is there)
            stand_in_cpu_not_drawn++;
        }
        if (!stood_in) {
            draw.info = pipeline_info;
            draw.bindings = pipeline_cache.CurrentBindings();
        }
        draw.stream_offset = static_cast<u32>(offset);
        draw.stream_count = vertex_count;
        draw.reads_target = own_pixel != 0;
        if (draw.pipeline) {
            KeepPassOpen();
            HoldOrRecord(draw);
        }
        if (stood_in) {
            pipeline_cache.RestoreShader(ProgramType::FS, own_shader);
        }
        if (stand_in_cpu_draw) {
            stand_in_cpu_drawing_ms += std::chrono::duration<double, std::milli>(
                                           std::chrono::steady_clock::now() - cpu_draw_start)
                                           .count();
        }
    }

    vertex_batch.clear();
    CITRA_FRAME_DUMP_GPU_TIME_OF_DRAW(scheduler);
    return succeeded;
}

void RasterizerVulkan::DrawAsClear(const Framebuffer* framebuffer,
                                   const Common::Rectangle<u32>& draw_rect,
                                   const Common::Rectangle<s32>& area,
                                   const std::array<u8, 4>& colour) {
    // (Draws of the pass that are held back come before it)
    FlushHeldDraws();
    // (As a draw would: a pass that begins here does not load the colour it overwrites. It
    // samples nothing.)
    renderpass_cache.NoteDrawReads({});
    renderpass_cache.BeginRendering(framebuffer, draw_rect, true, false);
    const vk::ClearAttachment attachment = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .colorAttachment = 0,
        .clearValue = vk::ClearValue{.color = vk::ClearColorValue{std::array<float, 4>{
                                         colour[0] / 255.f, colour[1] / 255.f, colour[2] / 255.f,
                                         colour[3] / 255.f}}},
    };
    const vk::ClearRect rect = {
        .rect = vk::Rect2D{.offset = {area.left, area.bottom},
                           .extent = {static_cast<u32>(area.right - area.left),
                                      static_cast<u32>(area.top - area.bottom)}},
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    scheduler.Record([attachment, rect](vk::CommandBuffer cmdbuf) {
        cmdbuf.clearAttachments(attachment, rect);
    });
    CITRA_FRAME_DUMP("  vk draw done as a clear of {}x{} to {:02X}{:02X}{:02X}{:02X}",
                     rect.rect.extent.width, rect.rect.extent.height, colour[0], colour[1],
                     colour[2], colour[3]);
    Common::Hitches::NoteDrawAsClear(u64{rect.rect.extent.width} * rect.rect.extent.height);
}

bool RasterizerVulkan::DrawAsDepthClear(const Framebuffer* framebuffer,
                                        const Common::Rectangle<s32>& area, float depth,
                                        u8 stencil,
                                        const std::optional<std::array<u8, 4>>& colour) {
    if (colour && !framebuffer->color_id) {
        return false;
    }
    // (Draws of the pass that are held back come before it)
    FlushHeldDraws();
    if (render_area_granularity.width == 0) {
        render_area_granularity =
            instance.GetDevice().getRenderAreaGranularity(framebuffer->RenderPass());
        render_area_granularity.width = std::max(render_area_granularity.width, 1u);
        render_area_granularity.height = std::max(render_area_granularity.height, 1u);
    }
    // The pass's own area: `area` in whole granules, where a tiled GPU stores what it rendered
    // the fast way. An edge on the framebuffer's needs none (what is past it is padding).
    const s32 unit_x = static_cast<s32>(render_area_granularity.width);
    const s32 unit_y = static_cast<s32>(render_area_granularity.height);
    const vk::Extent2D extent = framebuffer->Extent();
    const auto down = [](s32 v, s32 unit) { return v / unit * unit; };
    const auto up = [](s32 v, s32 unit) { return (v + unit - 1) / unit * unit; };
    Common::Rectangle<s32> core{
        up(area.left, unit_x),
        area.top == static_cast<s32>(extent.height) ? area.top : down(area.top, unit_y),
        area.right == static_cast<s32>(extent.width) ? area.right : down(area.right, unit_x),
        up(area.bottom, unit_y)};
    if (core.right <= core.left || core.top <= core.bottom) {
        core = area;
    }
    // What `area` has beyond it, in up to four strips
    std::array<Common::Rectangle<s32>, 4> strips{};
    u32 num_strips = 0;
    if (core.left > area.left) {
        strips[num_strips++] = {area.left, area.top, core.left, area.bottom};
    }
    if (area.right > core.right) {
        strips[num_strips++] = {core.right, area.top, area.right, area.bottom};
    }
    if (core.bottom > area.bottom) {
        strips[num_strips++] = {core.left, core.bottom, core.right, area.bottom};
    }
    if (area.top > core.top) {
        strips[num_strips++] = {core.left, area.top, core.right, core.top};
    }

    Surface& depth_surface = res_cache.GetSurface(framebuffer->depth_id);
    Surface* const colour_surface = colour ? &res_cache.GetSurface(framebuffer->color_id) : nullptr;
    // All of `area` is cleared below, in pieces: a copy that waits to be put within it (a
    // list's depth put back, TextureRuntime::CopyWhenUsed) is given up before the first piece
    // would carry it out
    runtime.NoteAreaOverwritten(depth_surface, Common::Rectangle<u32>{
                                                   static_cast<u32>(area.left),
                                                   static_cast<u32>(area.top),
                                                   static_cast<u32>(area.right),
                                                   static_cast<u32>(area.bottom)});
    const auto clear = [&](const Common::Rectangle<s32>& rect) {
        const Common::Rectangle<u32> texture_rect{
            static_cast<u32>(rect.left), static_cast<u32>(rect.top), static_cast<u32>(rect.right),
            static_cast<u32>(rect.bottom)};
        VideoCore::TextureClear depth_clear{.texture_level = 0, .texture_rect = texture_rect};
        depth_clear.value.depth = depth;
        depth_clear.value.stencil = stencil;
        runtime.ClearTexture(depth_surface, depth_clear);
        if (colour_surface) {
            VideoCore::TextureClear colour_clear{.texture_level = 0, .texture_rect = texture_rect};
            colour_clear.value.color =
                Common::Vec4f{(*colour)[0] / 255.f, (*colour)[1] / 255.f, (*colour)[2] / 255.f,
                              (*colour)[3] / 255.f};
            runtime.ClearTexture(*colour_surface, colour_clear);
        }
    };
    // The strips at once, on their own; then the pass's area, held back for the pass to begin
    // with (RenderManager::BeginRendering). Where it cannot, the clears are carried out before
    // it and it loads what they left: the draws after see the same either way.
    if (num_strips > 0) {
        renderpass_cache.SetClearDeferral(false);
        for (u32 i = 0; i < num_strips; i++) {
            clear(strips[i]);
        }
        renderpass_cache.SetClearDeferral(true);
    }
    clear(core);
    const Common::Rectangle<u32> pass_rect{static_cast<u32>(core.left), static_cast<u32>(core.top),
                                           static_cast<u32>(core.right),
                                           static_cast<u32>(core.bottom)};
    renderpass_cache.NoteDrawReads({});
    renderpass_cache.BeginRendering(framebuffer, pass_rect, false, false);
    CITRA_FRAME_DUMP("  vk draw done as the clears its pass begins with: depth {} stencil {:02X} "
                     "colour {} over {}x{} at {},{}, {} strips beyond it cleared first",
                     depth, stencil,
                     colour ? fmt::format("{:02X}{:02X}{:02X}{:02X}", (*colour)[0], (*colour)[1],
                                          (*colour)[2], (*colour)[3])
                            : std::string{"kept"},
                     core.right - core.left, core.top - core.bottom, core.left, core.bottom,
                     num_strips);
    Common::Hitches::NoteDrawAsClear(u64(area.right - area.left) * u64(area.top - area.bottom));
    return true;
}

void RasterizerVulkan::SyncTextureUnits(const Framebuffer* framebuffer,
                                        const Common::Rectangle<u32>& draw_rect,
                                        bool overwrites_color, u32 own_pixel_units) {
    using TextureType = Pica::TexturingRegs::TextureConfig::TextureType;
    // The view the colour surface is drawn to through, before and after it changed images
    const vk::ImageView color_view = framebuffer->ImageView(SurfaceType::Color);
    vk::ImageView swapped_color_view{};
    vk::ImageView swapped_sample_view{};
    const bool may_swap =
        overwrites_color && framebuffer->Samples() == 1 && framebuffer->color_level == 0 &&
        !pipeline_info.state.blending.rgb_blend_emulation &&
        !pipeline_info.state.blending.alpha_blend_emulation &&
        (Common::TraceMarkers::Experiments() & Common::TraceMarkers::LegacyAttachments) == 0;

    const auto pica_textures = regs.texturing.GetTextures();
    rows_from_top = 0;
    own_pixel = 0;
    draw_reads.clear();
    // (The image a surface is in when the draw samples it; a cube's faces are not gathered)
    const auto reads = [this](const Surface& surface) {
        if (draw_reads.size() == draw_reads.capacity()) {
            draw_reads_known = false;
        } else {
            draw_reads.push_back(surface.RawImage());
        }
    };

    // What each binding of the set is to hold is gathered first. Most draws ask for what the
    // draw before them had, and then that draw's set is used again instead of a new one being
    // taken and written; the writing alone was 2% of the emulation thread in one game. Not
    // with a cube in unit 0, which fills its bindings itself and needs the set for that.
    const bool cube =
        pica_textures[0].enabled && (pica_textures[0].config.type == TextureType::ShadowCube ||
                                     pica_textures[0].config.type == TextureType::TextureCube);
    std::array<TextureBinding, 4> wanted{};
    bool reusable = !cube;
    draw_reads_known = !cube;
    vk::DescriptorSet texture_set{};
    if (cube) {
        texture_set = pipeline_cache.Acquire(DescriptorHeapType::Texture);
    }
    const auto bind = [&](u32 binding, vk::ImageView view, vk::Sampler sampler) {
        if (cube) {
            update_queue.AddImageSampler(texture_set, binding, 0, view, sampler);
        } else {
            wanted[binding] = TextureBinding{view, sampler};
        }
    };

    for (u32 texture_index = 0; texture_index < pica_textures.size(); ++texture_index) {
        const auto& texture = pica_textures[texture_index];

        // If the texture unit is disabled bind a null surface to it. (With the null sampler: a
        // surface id is no sampler id, though both are slot ids. The cube's, 1, named a sampler
        // a fresh cache has not made yet, and what its slot held went to the driver as one,
        // right after a save state was loaded: Fire Emblem Awakening, which leaves a cube in
        // a unit it switches off.)
        if (!texture.enabled) {
            const Sampler& null_sampler = res_cache.GetSampler(VideoCore::NULL_SAMPLER_ID);
            switch (texture.config.type.Value()) {
            case TextureType::TextureCube:
            case TextureType::ShadowCube: {
                if (instance.IsNullDescriptorSupported()) {
                    bind(texture_index, vk::ImageView{}, null_sampler.Handle());
                } else {
                    Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_CUBE_ID);
                    bind(texture_index, null_surface.ImageView(), null_sampler.Handle());
                }
                break;
            }
            default: {
                if (instance.IsNullDescriptorSupported()) {
                    bind(texture_index, vk::ImageView{}, null_sampler.Handle());
                } else {
                    Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
                    bind(texture_index, null_surface.ImageView(), null_sampler.Handle());
                }
                break;
            }
            }
            continue;
        }

        // Handle special tex0 configurations
        if (texture_index == 0) {
            switch (texture.config.type.Value()) {
            case TextureType::Shadow2D: {
                Surface& surface = res_cache.GetTextureSurface(texture);
                // The shader looks the shadow map up by texel, and is told its size
                const auto shadow_extent = surface.RealExtent();
                const Common::Vec4f shadow_size{static_cast<f32>(shadow_extent.width),
                                                static_cast<f32>(shadow_extent.height),
                                                1.f / static_cast<f32>(shadow_extent.width),
                                                1.f / static_cast<f32>(shadow_extent.height)};
                if (fs_data.tex_size[texture_index] != shadow_size) {
                    fs_data.tex_size[texture_index] = shadow_size;
                    fs_data_dirty = true;
                }
                // The shader gathers the texels, which hold depths as integers: a sampler
                // that filters has no business with those
                Sampler& sampler = res_cache.GetSampler(texture.config, true);
                surface.flags |= VideoCore::SurfaceFlagBits::ShadowSource;
                bind(texture_index, surface.StorageView(), sampler.Handle());
                reads(surface);
                continue;
            }
            case TextureType::ShadowCube: {
                BindShadowCube(texture, texture_set);
                continue;
            }
            case TextureType::TextureCube: {
                BindTextureCube(texture, texture_set);
                continue;
            }
            default:
                break;
            }
        }

        // Bind the texture provided by the rasterizer cache
        Surface& surface = res_cache.GetTextureSurface(texture);
        Sampler& sampler = res_cache.GetSampler(texture.config);
        if (Common::Hitches::IsEnabled()) [[unlikely]] {
            const u32 summary = Common::Hitches::SummaryNumber();
            const bool first = surface.sampled_in_summary != summary;
            surface.sampled_in_summary = summary;
            const u64 pixels = u64{surface.width} * surface.height;
            Common::Hitches::NoteTextureSampled(
                static_cast<u32>(surface.pixel_format),
                VideoCore::PixelFormatAsString(surface.pixel_format),
                surface.keeps_etc_blocks ? pixels / 2
                                         : u64{surface.GetScaledWidth()} *
                                               surface.GetScaledHeight() *
                                               surface.GetInternalBytesPerPixel(),
                pixels * VideoCore::GetFormatBpp(surface.pixel_format) / 8, first);
        }
        // The fragment shader works the level of detail out from the size of the host texture,
        // which it is told instead of asking the texture for it at every fragment
        const auto extent = surface.RealExtent();
        const Common::Vec4f tex_size{static_cast<f32>(extent.width),
                                     static_cast<f32>(extent.height), 0.f, 0.f};
        if (fs_data.tex_size[texture_index] != tex_size) {
            fs_data.tex_size[texture_index] = tex_size;
            fs_data_dirty = true;
        }
        const vk::ImageView surface_view = surface.FramebufferView();
        vk::ImageView texture_view;
        if ((Common::TraceMarkers::Experiments4() & Common::TraceMarkers::SkipEtcTextures) &&
            (surface.pixel_format == VideoCore::PixelFormat::ETC1 ||
             surface.pixel_format == VideoCore::PixelFormat::ETC1A4)) [[unlikely]] {
            Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
            bind(texture_index, null_surface.ImageView(), sampler.Handle());
            continue;
        }
        if ((Common::TraceMarkers::Experiments4() & Common::TraceMarkers::SkipNarrowTextures) &&
            (surface.pixel_format == VideoCore::PixelFormat::IA8 ||
             surface.pixel_format == VideoCore::PixelFormat::RG8 ||
             surface.pixel_format == VideoCore::PixelFormat::I8 ||
             surface.pixel_format == VideoCore::PixelFormat::A8 ||
             surface.pixel_format == VideoCore::PixelFormat::IA4 ||
             surface.pixel_format == VideoCore::PixelFormat::I4 ||
             surface.pixel_format == VideoCore::PixelFormat::A4)) [[unlikely]] {
            Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
            bind(texture_index, null_surface.ImageView(), sampler.Handle());
            continue;
        }
        if (surface.keeps_etc_blocks) {
            // Its rows go from the top: the fragment shader chosen for the draw turns t over
            // for this unit (FSConfig's rows_from_top)
            rows_from_top |= 1u << texture_index;
        }
        if (swapped_color_view && surface_view == swapped_color_view) {
            // Another unit samples the colour target as well
            texture_view = swapped_sample_view;
        } else if (surface_view != color_view) {
            if (surface.HasPartsLeftBehind() && draw_texel_bounds &&
                draw_texel_bounds->known[texture_index] &&
                surface.addr == texture.config.GetPhysicalAddress() &&
                surface.width == texture.config.width && surface.height == texture.config.height)
                [[unlikely]] {
                // A target that left its image to whoever shows the picture (Surface::HandOver)
                // and has not fetched what was beside the picture: the draw has said where its
                // texels lie, and only the parts they can be in are fetched (Monster Hunter 4
                // Ultimate copies the scene out of its target with such a draw, which reads
                // the picture and none of the rows and columns beside it: 1.56 million pixels
                // a frame at 7x). A filtered sample takes in the texel next to it as well.
                using Filter = Pica::TexturingRegs::TextureConfig::TextureFilter;
                const VideoCore::DrawTexelBounds& bounds = *draw_texel_bounds;
                const f32 scale_x =
                    static_cast<f32>(surface.GetScaledWidth()) / static_cast<f32>(surface.width);
                const f32 scale_y =
                    static_cast<f32>(surface.GetScaledHeight()) / static_cast<f32>(surface.height);
                const f32 margin = texture.config.mag_filter != Filter::Nearest ||
                                           texture.config.min_filter != Filter::Nearest
                                       ? 1.f
                                       : 0.f;
                const auto low = [margin](f32 texel, f32 scale) {
                    return static_cast<u32>(std::max(std::floor(texel * scale) - margin, 0.f));
                };
                const auto high = [margin](f32 texel, f32 scale) {
                    return static_cast<u32>(std::max(std::ceil(texel * scale) + margin, 0.f));
                };
                const Common::Rectangle<u32> within{low(bounds.x0[texture_index], scale_x),
                                                    high(bounds.y1[texture_index], scale_y),
                                                    high(bounds.x1[texture_index], scale_x),
                                                    low(bounds.y0[texture_index], scale_y)};
                texture_view = surface.ImageView(ViewType::Sample, Type::Current, &within);
            } else {
                texture_view = surface.ImageView();
            }
        } else if (((own_pixel_units >> texture_index) & 1) != 0) {
            // The draw takes what it draws to, at the pixel each fragment is written to: its
            // shader reads the framebuffer for this unit (FSConfig's own_pixel) and samples
            // nothing, so nothing of the target is bound
            CITRA_FRAME_DUMP("  vk tex{} is the colour target at the fragment's own pixel: read "
                             "from the framebuffer",
                             texture_index);
            own_pixel |= 1u << texture_index;
            if (instance.IsNullDescriptorSupported()) {
                bind(texture_index, vk::ImageView{}, sampler.Handle());
            } else {
                Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
                bind(texture_index, null_surface.ImageView(), sampler.Handle());
            }
            continue;
        } else if (may_swap && surface.CanSwapForOverwrite()) {
            // The draw samples what it draws to and leaves nothing of it in the rectangle it
            // is confined to: a full-screen effect done in place. Instead of copying all of
            // the target for it to sample, it draws to the target's second image.
            CITRA_FRAME_DUMP("  vk tex{} is the colour target, all overwritten: the target moves "
                             "to its other image",
                             texture_index);
            reusable = false;
            swapped_sample_view = surface.SwapForOverwrite(draw_rect);
            swapped_color_view = surface.FramebufferView();
            texture_view = swapped_sample_view;
        } else {
            CITRA_FRAME_DUMP("  vk tex{} is the colour target: sampling a copy", texture_index);
            reusable = false;
            texture_view = surface.CopyImageView();
        }
        bind(texture_index, texture_view, sampler.Handle());
        reads(surface);
    }

    if ((pipeline_info.state.blending.rgb_blend_emulation ||
         pipeline_info.state.blending.alpha_blend_emulation) &&
        framebuffer->color_id) {
        const Sampler& null_sampler = res_cache.GetSampler(VideoCore::NULL_SAMPLER_ID);
        Surface& color_surface = res_cache.GetSurface(framebuffer->color_id);
        reusable = false;
        CITRA_FRAME_DUMP("  vk blend emulation: shader reads a copy of the colour target");
        bind(3, color_surface.CopyImageView(), null_sampler.Handle());
    }
    if (cube) {
        last_texture_set.valid = false;
    } else {
        const u64 tick = scheduler.CurrentTick();
        const bool same =
            reusable && last_texture_set.valid && last_texture_set.tick == tick &&
            last_texture_set.bindings == wanted &&
            (Common::TraceMarkers::Experiments2() & Common::TraceMarkers::LegacyTextureSets) == 0;
        if (!same) {
            texture_set = pipeline_cache.Acquire(DescriptorHeapType::Texture);
            for (u32 binding = 0; binding < 3; binding++) {
                update_queue.AddImageSampler(texture_set, binding, 0, wanted[binding].view,
                                             wanted[binding].sampler);
            }
            if (wanted[3].sampler) {
                update_queue.AddImageSampler(texture_set, 3, 0, wanted[3].view, wanted[3].sampler);
            }
            last_texture_set = LastTextureSet{wanted, tick, reusable};
        }
    }
}

void RasterizerVulkan::SyncUtilityTextures(const Framebuffer* framebuffer) {
    const bool shadow_writing = regs.framebuffer.IsShadowRendering();
    const auto utility_set = pipeline_cache.Acquire(DescriptorHeapType::Utility);

    // Only a shader that renders a shadow map declares this image. Lighting that reads a shadow
    // samples the texture unit the selector names, which is bound with the others: asking that
    // texture for a storage view here, as was done, gave its images storage usage for nothing
    // (an Adreno compresses none with it), and an ETC1 texture kept in its blocks has none to
    // give (Luigi's Mansion: Dark Moon's lighting reads its shadow from one).
    if (shadow_writing) {
        update_queue.AddStorageImage(utility_set, 0, framebuffer->ImageView(SurfaceType::Color));
    } else {
        if (instance.IsNullDescriptorSupported()) {
            update_queue.AddStorageImage(utility_set, 0, vk::ImageView{});
        } else {
            Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
            update_queue.AddStorageImage(utility_set, 0, null_surface.StorageView());
        }
    }
    if (own_pixel != 0) {
        // The colour attachment, for a shader that reads the pixel it writes to
        update_queue.AddInputAttachment(utility_set, 2, framebuffer->ImageView(SurfaceType::Color));
    }
}

void RasterizerVulkan::BindShadowCube(const Pica::TexturingRegs::FullTextureConfig& texture,
                                      vk::DescriptorSet texture_set) {
    using CubeFace = Pica::TexturingRegs::CubeFace;
    auto info = Pica::Texture::TextureInfo::FromPicaRegister(texture.config, texture.format);
    constexpr std::array faces = {
        CubeFace::PositiveX, CubeFace::NegativeX, CubeFace::PositiveY,
        CubeFace::NegativeY, CubeFace::PositiveZ, CubeFace::NegativeZ,
    };

    Sampler& sampler = res_cache.GetSampler(texture.config);

    for (CubeFace face : faces) {
        const u32 binding = static_cast<u32>(face);
        info.physical_address = regs.texturing.GetCubePhysicalAddress(face);

        const VideoCore::SurfaceId surface_id = res_cache.GetTextureSurface(info);
        Surface& surface = res_cache.GetSurface(surface_id);
        surface.flags |= VideoCore::SurfaceFlagBits::ShadowSource;
        update_queue.AddImageSampler(texture_set, 0, binding, surface.StorageView(),
                                     sampler.Handle());
    }
}

void RasterizerVulkan::BindTextureCube(const Pica::TexturingRegs::FullTextureConfig& texture,
                                       vk::DescriptorSet texture_set) {
    using CubeFace = Pica::TexturingRegs::CubeFace;
    const VideoCore::TextureCubeConfig config = {
        .px = regs.texturing.GetCubePhysicalAddress(CubeFace::PositiveX),
        .nx = regs.texturing.GetCubePhysicalAddress(CubeFace::NegativeX),
        .py = regs.texturing.GetCubePhysicalAddress(CubeFace::PositiveY),
        .ny = regs.texturing.GetCubePhysicalAddress(CubeFace::NegativeY),
        .pz = regs.texturing.GetCubePhysicalAddress(CubeFace::PositiveZ),
        .nz = regs.texturing.GetCubePhysicalAddress(CubeFace::NegativeZ),
        .width = texture.config.width,
        .levels = texture.config.lod.max_level + 1,
        .format = texture.format,
    };

    Surface& surface = res_cache.GetTextureCube(config);
    Sampler& sampler = res_cache.GetSampler(texture.config);
    update_queue.AddImageSampler(texture_set, 0, 0, surface.ImageView(), sampler.Handle());
}

// Anything that can modify surfaces from outside a draw ends the run of consecutive draws that
// bound_target tracks, so the next draw selects exactly the attachments it needs. Flushes only
// read surfaces back (and run for every indexed draw's index buffer), so they do not.

void RasterizerVulkan::FlushAll() {
    res_cache.FlushAll();
}

void RasterizerVulkan::SubmitPendingWork() {
    // For the GPU to have something to do early, and something more when that is done. While it
    // has both, what is recorded by now is kept, and what comes next for the same target goes on
    // in the render pass that is open. A submission ends the pass, and the one after it has to
    // load all that was stored. A game that draws its scene with a dozen command lists and more,
    // one after the other, paid that for each of them.
    if ((Common::TraceMarkers::Experiments4() & Common::TraceMarkers::LegacyListSubmits) == 0 &&
        (!scheduler.HasUnsentWork() || !scheduler.IsGpuRunningOut())) {
        return;
    }
    scheduler.Flush();
}

void RasterizerVulkan::FlushRegion(PAddr addr, u32 size) {
    if (!reading_draw_data) {
        in_place_data.OnRead(addr, size);
        if ((Common::TraceMarkers::Experiments2() & Common::TraceMarkers::MeasureCommandLists) !=
                0 &&
            res_cache.HoldsNewer(addr, size)) [[unlikely]] {
            Common::Hitches::NoteGpuCall(Common::Hitches::GpuCall::MemoryReadNewer);
        }
        if ((Common::TraceMarkers::Experiments2() & Common::TraceMarkers::LegacyCachedPageReads) ==
            0) {
            res_cache.NoteCpuRead(addr, size);
        }
        res_cache.NoteReadbackForGame(addr, size);
        CITRA_FRAME_DUMP(
            "game reads {:08X}+{}: the GPU holds newer there {}, on its page {}", addr, size,
            res_cache.HoldsNewer(addr, size),
            res_cache.HoldsNewer(addr & ~Memory::CITRA_PAGE_MASK, Memory::CITRA_PAGE_SIZE));
    }
    res_cache.FlushRegion(addr, size);
}

bool RasterizerVulkan::MayReadInPlace(PAddr addr, u32 size) {
    if (Common::TraceMarkers::Experiments3() & Common::TraceMarkers::CopiedVertexData)
        [[unlikely]] {
        return false;
    }
    return in_place_data.Use(addr, size, scheduler.CurrentTick());
}

void RasterizerVulkan::WaitForDataInPlace(PAddr addr, u32 size) {
    const u64 tick =
        in_place_data.OnWrite(addr, size, scheduler.GetMasterSemaphore()->KnownGpuTick());
    if (tick == 0) {
        return;
    }
    // A draw the GPU is not through with reads what is about to be written, where it is
    const auto start = std::chrono::steady_clock::now();
    scheduler.Wait(tick);
    in_place_data.NoteWait(std::chrono::steady_clock::now() - start);
}

void RasterizerVulkan::InvalidateRegion(PAddr addr, u32 size) {
    bound_target.valid = false;
    if ((Common::TraceMarkers::Experiments2() & Common::TraceMarkers::MeasureCommandLists) != 0 &&
        res_cache.TouchesSurface(addr, size)) [[unlikely]] {
        Common::Hitches::NoteGpuCall(Common::Hitches::GpuCall::MemoryWriteSurface);
    }
    WaitForDataInPlace(addr, size);
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerVulkan::FlushAndInvalidateRegion(PAddr addr, u32 size) {
    bound_target.valid = false;
    WaitForDataInPlace(addr, size);
    res_cache.FlushRegion(addr, size);
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerVulkan::ClearAll(bool flush) {
    bound_target.valid = false;
    res_cache.ClearAll(flush);
    in_place_data.Reset();
}

bool RasterizerVulkan::AccelerateDisplayTransfer(const Pica::DisplayTransferConfig& config) {
    bound_target.valid = false;
    CITRA_FRAME_DUMP_GPU_TIME(scheduler, "what came before this transfer");
    const bool done = res_cache.AccelerateDisplayTransfer(config);
    CITRA_FRAME_DUMP_GPU_TIME(scheduler, "transfer");
    return done;
}

bool RasterizerVulkan::AccelerateTextureCopy(const Pica::DisplayTransferConfig& config) {
    bound_target.valid = false;
    CITRA_FRAME_DUMP_GPU_TIME(scheduler, "what came before this texture copy");
    const bool done = res_cache.AccelerateTextureCopy(config);
    CITRA_FRAME_DUMP_GPU_TIME(scheduler, "texture copy");
    return done;
}

bool RasterizerVulkan::AccelerateFill(const Pica::MemoryFillConfig& config) {
    bound_target.valid = false;
    CITRA_FRAME_DUMP_GPU_TIME(scheduler, "what came before this fill");
    const bool done = res_cache.AccelerateFill(config);
    CITRA_FRAME_DUMP_GPU_TIME(scheduler, "fill");
    return done;
}

bool RasterizerVulkan::AccelerateDisplay(const Pica::FramebufferConfig& config,
                                         PAddr framebuffer_addr, u32 pixel_stride,
                                         ScreenInfo& screen_info) {
    if (framebuffer_addr == 0) [[unlikely]] {
        return false;
    }

    VideoCore::SurfaceParams src_params;
    src_params.addr = framebuffer_addr;
    src_params.width = std::min(config.width.Value(), pixel_stride);
    src_params.height = config.height;
    src_params.stride = pixel_stride;
    src_params.is_tiled = false;
    src_params.pixel_format = VideoCore::PixelFormatFromGPUPixelFormat(config.color_format);
    src_params.UpdateParams();

    const auto [src_surface_id, src_rect] =
        res_cache.GetSurfaceSubRect(src_params, VideoCore::ScaleMatch::Ignore, true);

    if (!src_surface_id) {
        return false;
    }

    Surface& src_surface = res_cache.GetSurface(src_surface_id);
    if (const auto shown = runtime.ShownThroughBlit(src_surface, src_rect)) {
        // The picture is still where it was rendered, and the copy of it into this buffer
        // still waits: shown from there (TextureRuntime::ShownThroughBlit)
        const auto& rect = shown->rect;
        const f32 width = static_cast<f32>(shown->width);
        const f32 height = static_cast<f32>(shown->height);
        screen_info.texcoords = Common::Rectangle<f32>(
            static_cast<f32>(rect.bottom) / height, static_cast<f32>(rect.left) / width,
            static_cast<f32>(rect.top) / height, static_cast<f32>(rect.right) / width);
        screen_info.image_view = shown->view;
        screen_info.image_width = shown->width;
        screen_info.image_height = shown->height;
        screen_info.image = shown->image;
        screen_info.format = shown->format;
        return true;
    }
    const u32 scaled_width = src_surface.GetScaledWidth();
    const u32 scaled_height = src_surface.GetScaledHeight();

    screen_info.texcoords = Common::Rectangle<f32>(
        (float)src_rect.bottom / (float)scaled_height, (float)src_rect.left / (float)scaled_width,
        (float)src_rect.top / (float)scaled_height, (float)src_rect.right / (float)scaled_width);

    screen_info.image_view = src_surface.ImageView();
    screen_info.image_width = scaled_width;
    screen_info.image_height = scaled_height;
    screen_info.image = src_surface.Image();
    screen_info.format = src_surface.traits.native;

    return true;
}

void RasterizerVulkan::MakeSoftwareVertexLayout() {
    constexpr std::array sizes = {4, 4, 2, 2, 2, 1, 4, 3};

    software_layout = VertexLayout{
        .binding_count = 1,
        .attribute_count = 8,
    };

    for (u32 i = 0; i < software_layout.binding_count; i++) {
        VertexBinding& binding = software_layout.bindings[i];
        binding.binding.Assign(i);
        binding.fixed.Assign(0);
        binding.byte_count.Assign(sizeof(HardwareVertex));
    }

    u32 offset = 0;
    for (u32 i = 0; i < 8; i++) {
        VertexAttribute& attribute = software_layout.attributes[i];
        attribute.binding.Assign(0);
        attribute.location.Assign(i);
        attribute.offset.Assign(offset);
        attribute.type.Assign(Pica::PipelineRegs::VertexAttributeFormat::FLOAT);
        attribute.size.Assign(sizes[i]);
        offset += sizes[i] * sizeof(float);
    }
}

void RasterizerVulkan::NoteFragmentShaderChange(const Pica::Shader::FSConfig& fs) {
    if (!census_fs_previous) {
        census_fs_previous.emplace(fs);
        return;
    }
    const Pica::Shader::FSConfig& before = *census_fs_previous;
    const auto same = [](const auto& a, const auto& b) {
        return std::memcmp(&a, &b, sizeof(a)) == 0;
    };
    // The parts of the key, as counted (FragmentShaderChanges)
    constexpr u32 SINGLE_LEVEL = 0x7u << 17;
    constexpr u32 ROWS_FROM_TOP = 0x7u << 21;
    constexpr u32 HARDWARE_LOD = 1u << 20;
    constexpr u16 ZERO_BITS = 0x7C00; // specular 0, specular 1, diffuse, ambient zero; spot one
    std::array<bool, FragmentShaderChanges::PARTS> differs{};
    differs[0] = !same(fs.framebuffer, before.framebuffer);
    differs[1] = ((fs.texture.raw ^ before.texture.raw) &
                  ~(SINGLE_LEVEL | ROWS_FROM_TOP | HARDWARE_LOD)) != 0;
    differs[2] = ((fs.texture.raw ^ before.texture.raw) & SINGLE_LEVEL) != 0;
    differs[3] = ((fs.texture.raw ^ before.texture.raw) & ROWS_FROM_TOP) != 0;
    differs[4] = !same(fs.texture.texture_border_color, before.texture.texture_border_color) ||
                 !same(fs.texture.requested_wrap, before.texture.requested_wrap);
    differs[5] = !same(fs.texture.tev_stages, before.texture.tev_stages);
    const auto& l = fs.lighting;
    const auto& lb = before.lighting;
    differs[6] = l.raw != lb.raw || !same(l.lut_d0, lb.lut_d0) || !same(l.lut_d1, lb.lut_d1) ||
                 !same(l.lut_sp, lb.lut_sp) || !same(l.lut_fr, lb.lut_fr) ||
                 !same(l.lut_rr, lb.lut_rr) || !same(l.lut_rg, lb.lut_rg) ||
                 !same(l.lut_rb, lb.lut_rb);
    for (u32 i = 0; i < l.lights.size(); i++) {
        differs[7] = differs[7] || ((l.lights[i].raw ^ lb.lights[i].raw) & ~ZERO_BITS) != 0;
        differs[8] = differs[8] || ((l.lights[i].raw ^ lb.lights[i].raw) & ZERO_BITS) != 0;
    }
    differs[9] = !same(fs.proctex, before.proctex);
    differs[10] = ((fs.texture.raw ^ before.texture.raw) & HARDWARE_LOD) != 0;
    const u32 count = static_cast<u32>(std::ranges::count(differs, true));
    fs_changes.changes++;
    for (u32 part = 0; part < differs.size(); part++) {
        if (differs[part]) {
            fs_changes.differs[part]++;
            if (count == 1) {
                fs_changes.only[part]++;
            }
        }
    }
    census_fs_previous.emplace(fs);
}

void RasterizerVulkan::CountLightingLookups(u64 pixels) {
    using Sampler = Pica::LightingRegs::LightingSampler;
    const auto& regs = pica.regs.internal.lighting;
    // The lookups the shader makes: what flat tables leave of them too
    Pica::Shader::LightConfig lighting{regs};
    if ((Common::TraceMarkers::Experiments4() & Common::TraceMarkers::LegacyFlatTables) == 0) {
        lighting.FoldFlatTables(lut_flat_zero, lut_flat_one);
    }
    using LutConfig = Pica::Shader::LutConfig;
    const auto supported = [&](Sampler sampler) {
        return Pica::LightingRegs::IsLightingSamplerSupported(lighting.config, sampler);
    };
    // The tables as counted: D0, D1, SP, FR, RB, RG, RR, DA
    enum Table : u32 { D0, D1, SP, FR, RB, RG, RR, DA };
    auto& counts = lighting_lookups;
    counts.lit_draws++;
    counts.lit_pixels += pixels;
    std::array<u32, 64> light_free;
    light_free.fill(~0u);
    u32 light_free_count = 0;
    for (u32 light_index = 0; light_index < lighting.src_num; ++light_index) {
        const auto& light = lighting.lights[light_index];
        const u32 num = light.num;
        const bool spec0 = !light.specular_0_zero;
        const bool spec1 = !light.specular_1_zero;
        const bool used = spec0 || spec1 || !light.diffuse_zero || !light.ambient_zero;
        struct Lookup {
            Table table;
            u32 lut;
            const LutConfig* config{};
        };
        std::array<Lookup, 8> lookups;
        u32 count = 0;
        const auto looked_up = [&](const LutConfig& lut, Sampler sampler) {
            return lut.enable && supported(sampler) && lut.flat == LutConfig::FlatNone;
        };
        const bool fresnel = light_index == lighting.src_num - 1 &&
                             looked_up(lighting.lut_fr, Sampler::Fresnel) &&
                             (lighting.enable_primary_alpha || lighting.enable_secondary_alpha);
        if (fresnel) {
            lookups[count++] = {FR, static_cast<u32>(Sampler::Fresnel), &lighting.lut_fr};
        }
        const u32 light_first = count;
        if (used && light.dist_atten_enable) {
            lookups[count++] = {
                DA, static_cast<u32>(Pica::LightingRegs::DistanceAttenuationSampler(num))};
        }
        if (used && light.spot_atten_enable && !light.spot_one &&
            supported(Sampler::SpotlightAttenuation)) {
            lookups[count++] = {
                SP, static_cast<u32>(Pica::LightingRegs::SpotlightAttenuationSampler(num)),
                &lighting.lut_sp};
        }
        const u32 spec0_first = count;
        if (spec0 && looked_up(lighting.lut_d0, Sampler::Distribution0)) {
            lookups[count++] = {D0, static_cast<u32>(Sampler::Distribution0), &lighting.lut_d0};
        }
        const u32 spec1_first = count;
        if (spec1 && looked_up(lighting.lut_rr, Sampler::ReflectRed)) {
            lookups[count++] = {RR, static_cast<u32>(Sampler::ReflectRed), &lighting.lut_rr};
        }
        if (spec1 && looked_up(lighting.lut_rg, Sampler::ReflectGreen)) {
            lookups[count++] = {RG, static_cast<u32>(Sampler::ReflectGreen), &lighting.lut_rg};
        }
        if (spec1 && looked_up(lighting.lut_rb, Sampler::ReflectBlue)) {
            lookups[count++] = {RB, static_cast<u32>(Sampler::ReflectBlue), &lighting.lut_rb};
        }
        if (spec1 && looked_up(lighting.lut_d1, Sampler::Distribution1)) {
            lookups[count++] = {D1, static_cast<u32>(Sampler::Distribution1), &lighting.lut_d1};
        }
        const auto zero = [&](u32 i) { return lut_flat_value[lookups[i].lut] == 0; };
        // A flat zero in an attenuation zeroes the whole light, in D0 the first specular
        // term, in D1 (or in the red reflection where green and blue take it) the second
        bool light_zero = false;
        for (u32 i = light_first; i < spec0_first; i++) {
            light_zero = light_zero || zero(i);
        }
        bool spec1_zero = false;
        for (u32 i = spec1_first; i < count; i++) {
            const Table table = lookups[i].table;
            spec1_zero = spec1_zero || (zero(i) && (table == D1 || (table == RR &&
                                                    !lighting.lut_rg.enable &&
                                                    !lighting.lut_rb.enable)));
        }
        for (u32 i = 0; i < count; i++) {
            const Lookup& lookup = lookups[i];
            counts.lookups += pixels;
            counts.by_table[lookup.table] += pixels;
            if (lut_flat_value[lookup.lut] >= 0) {
                counts.flat += pixels;
                counts.flat_by_table[lookup.table] += pixels;
            }
            counts.by_pieces[lut_pieces[lookup.lut] & 3] += pixels;
            const bool needless = (i >= light_first && light_zero) ||
                                  (i >= spec0_first && i < spec1_first && zero(i)) ||
                                  (i >= spec1_first && spec1_zero);
            if (needless) {
                counts.needless += pixels;
            }
            // By what the table is looked up; normal and view alone give every light the
            // same value of a shared table: a lookup made again for a later light is a repeat
            const u32 input =
                lookup.config ? static_cast<u32>(lookup.config->type.Value()) : 7;
            counts.by_input[std::min<u32>(input, 7)] += pixels;
            if (input == static_cast<u32>(Pica::LightingRegs::LightingLutInput::NV)) {
                const bool abs = lookup.config->abs_input != 0;
                const u32 key = lookup.lut | (abs ? 0x100 : 0) |
                                (abs && light.two_sided_diffuse ? 0x200 : 0);
                if (std::ranges::find(light_free, key) != light_free.end()) {
                    counts.repeated += pixels;
                } else if (light_free_count < light_free.size()) {
                    light_free[light_free_count++] = key;
                }
            }
        }
    }
}

void RasterizerVulkan::SyncAndUploadLUTsLF() {
    constexpr std::size_t max_size =
        sizeof(Common::Vec2f) * 256 * Pica::LightingRegs::NumLightingSampler +
        sizeof(Common::Vec2f) * 128; // fog

    if (!pica.lighting.lut_dirty && !pica.fog.lut_dirty) {
        return;
    }

    std::size_t bytes_used = 0;
    auto [buffer, offset, invalidate] = texture_lf_buffer.Map(max_size, sizeof(Common::Vec4f));

    if (invalidate) {
        pica.lighting.lut_dirty = pica.lighting.LutAllDirty;
        pica.fog.lut_dirty = true;
    }

    // Sync the lighting luts
    while (pica.lighting.lut_dirty) {
        u32 index = std::countr_zero(pica.lighting.lut_dirty);
        pica.lighting.lut_dirty &= ~(1 << index);

        Common::Vec2f* new_data = reinterpret_cast<Common::Vec2f*>(buffer + bytes_used);
        const auto& source_lut = pica.lighting.luts[index];
        bool flat = true;
        for (u32 i = 0; i < source_lut.size(); i++) {
            new_data[i] = {source_lut[i].ToFloat(), source_lut[i].DiffToFloat()};
            flat = flat && source_lut[i].difference == 0 &&
                   source_lut[i].value == source_lut[0].value;
        }
        lut_flat_value[index] = flat ? static_cast<s32>(source_lut[0].value.Value()) : -1;
        // (Census: an entry goes on the piece of the one before it where it has its slope and
        // begins where that one ends, to half a step of the table's values)
        // (From the table itself: what was written to the upload buffer is not read back)
        u32 pieces = 1;
        for (u32 i = 1; i < source_lut.size() && pieces <= 3; i++) {
            const float reached = source_lut[i - 1].ToFloat() + source_lut[i - 1].DiffToFloat();
            if (source_lut[i].DiffToFloat() != source_lut[i - 1].DiffToFloat() ||
                std::abs(source_lut[i].ToFloat() - reached) > 0.5f / 4095.f) {
                pieces++;
            }
        }
        lut_pieces[index] = static_cast<u8>(pieces <= 3 ? pieces : 0);
        const u32 bit = 1u << index;
        lut_flat_zero = flat && source_lut[0].value == 0 ? lut_flat_zero | bit
                                                         : lut_flat_zero & ~bit;
        lut_flat_one = flat && source_lut[0].value == 4095 ? lut_flat_one | bit
                                                           : lut_flat_one & ~bit;
        fs_data.lighting_lut_offset[index / 4][index % 4] =
            static_cast<int>((offset + bytes_used) / sizeof(Common::Vec2f));
        fs_data_dirty = true;
        bytes_used += source_lut.size() * sizeof(Common::Vec2f);
    }

    // Sync the fog lut
    if (pica.fog.lut_dirty) {
        Common::Vec2f* new_data = reinterpret_cast<Common::Vec2f*>(buffer + bytes_used);
        for (u32 i = 0; i < pica.fog.lut.size(); i++) {
            new_data[i] = {pica.fog.lut[i].ToFloat(), pica.fog.lut[i].DiffToFloat()};
        }
        fs_data.fog_lut_offset = static_cast<int>((offset + bytes_used) / sizeof(Common::Vec2f));
        fs_data_dirty = true;
        bytes_used += pica.fog.lut.size() * sizeof(Common::Vec2f);
        pica.fog.lut_dirty = false;
    }

    texture_lf_buffer.Commit(static_cast<u32>(bytes_used));
}

void RasterizerVulkan::SyncAndUploadLUTs() {
    const auto& proctex = pica.proctex;
    constexpr std::size_t max_size =
        sizeof(Common::Vec2f) * 128 * 3 + // proctex: noise + color + alpha
        sizeof(Common::Vec4f) * 256 +     // proctex
        sizeof(Common::Vec4f) * 256;      // proctex diff

    if (!pica.proctex.table_dirty) {
        return;
    }

    std::size_t bytes_used = 0;
    auto [buffer, offset, invalidate] = texture_buffer.Map(max_size, sizeof(Common::Vec4f));

    if (invalidate) {
        pica.proctex.table_dirty = pica.proctex.TableAllDirty;
    }

    // helper function for SyncProcTexNoiseLUT/ColorMap/AlphaMap
    const auto sync_proctex_value_lut =
        [&](const std::array<Pica::PicaCore::ProcTex::ValueEntry, 128>& lut, int& lut_offset) {
            Common::Vec2f* new_data = reinterpret_cast<Common::Vec2f*>(buffer + bytes_used);
            for (u32 i = 0; i < lut.size(); i++) {
                new_data[i] = {lut[i].ToFloat(), lut[i].DiffToFloat()};
            }
            lut_offset = static_cast<int>((offset + bytes_used) / sizeof(Common::Vec2f));
            fs_data_dirty = true;
            bytes_used += lut.size() * sizeof(Common::Vec2f);
        };

    // Sync the proctex noise lut
    if (pica.proctex.noise_lut_dirty) {
        sync_proctex_value_lut(proctex.noise_table, fs_data.proctex_noise_lut_offset);
    }

    // Sync the proctex color map
    if (pica.proctex.color_map_dirty) {
        sync_proctex_value_lut(proctex.color_map_table, fs_data.proctex_color_map_offset);
    }

    // Sync the proctex alpha map
    if (pica.proctex.alpha_map_dirty) {
        sync_proctex_value_lut(proctex.alpha_map_table, fs_data.proctex_alpha_map_offset);
    }

    // Sync the proctex lut
    if (pica.proctex.color_lut_dirty) {
        Common::Vec4f* new_data = reinterpret_cast<Common::Vec4f*>(buffer + bytes_used);
        for (u32 i = 0; i < proctex.color_table.size(); i++) {
            new_data[i] = proctex.color_table[i].ToVector() / 255.0f;
        }
        fs_data.proctex_lut_offset =
            static_cast<int>((offset + bytes_used) / sizeof(Common::Vec4f));
        fs_data_dirty = true;
        bytes_used += proctex.color_table.size() * sizeof(Common::Vec4f);
    }

    // Sync the proctex difference lut
    if (pica.proctex.color_diff_lut_dirty) {
        Common::Vec4f* new_data = reinterpret_cast<Common::Vec4f*>(buffer + bytes_used);
        for (u32 i = 0; i < proctex.color_diff_table.size(); i++) {
            new_data[i] = proctex.color_diff_table[i].ToVector() / 255.0f;
        }
        fs_data.proctex_diff_lut_offset =
            static_cast<int>((offset + bytes_used) / sizeof(Common::Vec4f));
        fs_data_dirty = true;
        bytes_used += proctex.color_diff_table.size() * sizeof(Common::Vec4f);
    }

    pica.proctex.table_dirty = 0;

    texture_buffer.Commit(static_cast<u32>(bytes_used));
}

void RasterizerVulkan::UploadUniforms(bool accelerate_draw) {
    const bool sync_vs_pica = accelerate_draw && pica.vs_setup.uniforms_dirty;
    if (!sync_vs_pica && !vs_data_dirty && !fs_data_dirty) {
        return;
    }

    const u32 uniform_size =
        uniform_size_aligned_vs_pica + uniform_size_aligned_vs + uniform_size_aligned_fs;
    auto [uniforms, offset, invalidate] =
        uniform_buffer.Map(uniform_size, uniform_buffer_alignment);

    u32 used_bytes = 0;

    if (vs_data_dirty || invalidate) {
        std::memcpy(uniforms + used_bytes, &vs_data, sizeof(vs_data));
        pipeline_cache.UpdateRange(1, offset + used_bytes);
        vs_data_dirty = false;
        used_bytes += uniform_size_aligned_vs;
    }

    if (fs_data_dirty || invalidate) {
        std::memcpy(uniforms + used_bytes, &fs_data, sizeof(fs_data));
        pipeline_cache.UpdateRange(2, offset + used_bytes);
        fs_data_dirty = false;
        used_bytes += uniform_size_aligned_fs;
    }

    if (sync_vs_pica || invalidate) {
        VSPicaUniformData vs_uniforms;
        vs_uniforms.SetFromRegs(pica.vs_setup);
        std::memcpy(uniforms + used_bytes, &vs_uniforms, sizeof(vs_uniforms));
        pipeline_cache.UpdateRange(0, offset + used_bytes);
        pica.vs_setup.uniforms_dirty = false;
        used_bytes += uniform_size_aligned_vs_pica;
    }

    uniform_buffer.Commit(used_bytes);
}

bool RasterizerVulkan::DiskResourcesLoadCrashed(u64 title_id) {
    return pipeline_cache.LoadCacheCrashed(title_id);
}

void RasterizerVulkan::SwitchDiskResources(u64 title_id) {
    std::atomic_bool stop_loading = false;

    if (switch_disk_resources_callback) {
        switch_disk_resources_callback(VideoCore::LoadCallbackStage::Prepare, 0, 0, "");
    }

    pipeline_cache.SetAccurateMul(accurate_mul);
    pipeline_cache.SwitchCache(title_id, stop_loading, switch_disk_resources_callback);

    if (switch_disk_resources_callback) {
        switch_disk_resources_callback(VideoCore::LoadCallbackStage::Complete, 0, 0, "");
    }
}

} // namespace Vulkan
