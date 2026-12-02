// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstring>
#include <string>
#include <vector>
#include <fmt/format.h>

#include "common/common_paths.h"
#include "common/file_util.h"
#include "common/hash.h"
#include "common/logging/log.h"
#include "video_core/host_shaders/vulkan_stand_in_frag.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_shader_timing.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_stand_in.h"
#include "video_core/shader/generator/shader_gen.h"

namespace Vulkan {

namespace {

using Pica::LightingRegs;
using Pica::Shader::FSConfig;
using Pica::Shader::LutConfig;
using TevStageConfig = Pica::TexturingRegs::TevStageConfig;
using Source = TevStageConfig::Source;
using ColorModifier = TevStageConfig::ColorModifier;
using AlphaModifier = TevStageConfig::AlphaModifier;
using Operation = TevStageConfig::Operation;
using TextureType = Pica::TexturingRegs::TextureConfig::TextureType;

// The stand-in declares the vertex stage's outputs by their numbers
static_assert(Pica::Shader::Generator::ATTRIBUTE_COLOR == 1 &&
              Pica::Shader::Generator::ATTRIBUTE_TEXCOORD0 == 2 &&
              Pica::Shader::Generator::ATTRIBUTE_TEXCOORD1 == 3 &&
              Pica::Shader::Generator::ATTRIBUTE_TEXCOORD2 == 4 &&
              Pica::Shader::Generator::ATTRIBUTE_TEXCOORD0_W == 5 &&
              Pica::Shader::Generator::ATTRIBUTE_NORMQUAT == 6 &&
              Pica::Shader::Generator::ATTRIBUTE_VIEW == 7 &&
              Pica::Shader::Generator::ATTRIBUTE_W_DEPTH == 8);

// Where each value a combiner stage can take is among the shader's `values`, four floats each
constexpr s32 VALUE_PRIMARY_COLOR = 0;
constexpr s32 VALUE_PRIMARY_FRAGMENT_COLOR = 4;
constexpr s32 VALUE_SECONDARY_FRAGMENT_COLOR = 8;
constexpr s32 VALUE_TEXTURE_0 = 12;
constexpr s32 VALUE_TEXTURE_3 = 24;
constexpr s32 VALUE_BUFFER = 28;
constexpr s32 VALUE_CONSTANT = 32;
constexpr s32 VALUE_PREVIOUS = 36;
/// The procedural texture, which the stand-in does not do: zero, as it is where it is off
constexpr s32 VALUE_ZERO = VALUE_TEXTURE_3;

// The bits of si_lighting.w and of si_lights[].y
constexpr s32 LIGHTING_RENORM = 1;
constexpr s32 LIGHTING_CLAMP_HIGHLIGHTS = 2;
constexpr s32 LIGHTING_SHADOW = 4;
constexpr s32 LIGHTING_SHADOW_INVERT = 8;
constexpr s32 LIGHTING_SHADOW_ALPHA = 16;
constexpr s32 LIGHTING_PRIMARY_ALPHA = 32;
constexpr s32 LIGHTING_SECONDARY_ALPHA = 64;
constexpr s32 LIGHTING_HALF_VECTOR = 128;
constexpr s32 LIGHTING_TANGENT = 256;

constexpr s32 LIGHT_DIRECTIONAL = 1;
constexpr s32 LIGHT_TWO_SIDED = 2;
constexpr s32 LIGHT_DISTANCE = 4;
constexpr s32 LIGHT_SPOT = 8;
constexpr s32 LIGHT_SPOT_FLAT = 16;
constexpr s32 LIGHT_FRESNEL = 32;
constexpr s32 LIGHT_SKIPS = 64;
constexpr s32 LIGHT_SKIPS_FACING_AWAY = 128;
constexpr s32 LIGHT_GEOMETRIC = 256;
constexpr s32 LIGHT_GEOMETRIC_0 = 512;
constexpr s32 LIGHT_GEOMETRIC_1 = 1024;
constexpr s32 LIGHT_SPECULAR_0 = 2048;
constexpr s32 LIGHT_SPECULAR_1 = 4096;
constexpr s32 LIGHT_SHADOW_PRIMARY = 8192;
constexpr s32 LIGHT_SHADOW_SECONDARY = 16384;

// The tables the lights share, as si_luts has them
enum : u32 { LUT_D0, LUT_D1, LUT_SP, LUT_FR, LUT_RR, LUT_RG, LUT_RB };
// How a table comes to its value (si_luts[].x)
constexpr s32 LUT_CONSTANT = 0;
constexpr s32 LUT_LOOKED_UP = 1;
constexpr s32 LUT_AS_RED = 3;

s32 ValueOf(Source source) {
    switch (source) {
    case Source::PrimaryColor:
        return VALUE_PRIMARY_COLOR;
    case Source::PrimaryFragmentColor:
        return VALUE_PRIMARY_FRAGMENT_COLOR;
    case Source::SecondaryFragmentColor:
        return VALUE_SECONDARY_FRAGMENT_COLOR;
    case Source::Texture0:
    case Source::Texture1:
    case Source::Texture2:
    case Source::Texture3:
        return VALUE_TEXTURE_0 +
               4 * (static_cast<s32>(source) - static_cast<s32>(Source::Texture0));
    case Source::PreviousBuffer:
        return VALUE_BUFFER;
    case Source::Constant:
        return VALUE_CONSTANT;
    case Source::Previous:
        return VALUE_PREVIOUS;
    default:
        return VALUE_ZERO;
    }
}

/// How many of its three operands an operation takes
u32 OperandsOf(Operation operation) {
    switch (operation) {
    case Operation::Replace:
        return 1;
    case Operation::Modulate:
    case Operation::Add:
    case Operation::AddSigned:
    case Operation::Subtract:
    case Operation::Dot3_RGB:
    case Operation::Dot3_RGBA:
        return 2;
    case Operation::Lerp:
    case Operation::MultiplyThenAdd:
    case Operation::AddThenMultiply:
        return 3;
    default:
        return 0;
    }
}

/// An operand of a stage: where its components are among the values, and what makes of a value
/// the operand (value * sign + add)
struct Operand {
    s32 red;
    s32 green;
    s32 blue;
    f32 sign;
    f32 add;
};

Operand ColorOperand(ColorModifier modifier, Source source) {
    const s32 at = ValueOf(source);
    const auto all = [at](s32 component, bool one_minus) {
        return Operand{at + component, at + component, at + component, one_minus ? -1.f : 1.f,
                       one_minus ? 1.f : 0.f};
    };
    switch (modifier) {
    case ColorModifier::SourceColor:
        return {at, at + 1, at + 2, 1.f, 0.f};
    case ColorModifier::OneMinusSourceColor:
        return {at, at + 1, at + 2, -1.f, 1.f};
    case ColorModifier::SourceRed:
        return all(0, false);
    case ColorModifier::OneMinusSourceRed:
        return all(0, true);
    case ColorModifier::SourceGreen:
        return all(1, false);
    case ColorModifier::OneMinusSourceGreen:
        return all(1, true);
    case ColorModifier::SourceBlue:
        return all(2, false);
    case ColorModifier::OneMinusSourceBlue:
        return all(2, true);
    case ColorModifier::SourceAlpha:
        return all(3, false);
    case ColorModifier::OneMinusSourceAlpha:
        return all(3, true);
    default:
        // (One, as the generated shader has it for a modifier there is none of)
        return {VALUE_ZERO, VALUE_ZERO, VALUE_ZERO, 1.f, 1.f};
    }
}

Operand AlphaOperand(AlphaModifier modifier, Source source) {
    const s32 at = ValueOf(source);
    const auto one = [at](s32 component, bool one_minus) {
        return Operand{at + component, 0, 0, one_minus ? -1.f : 1.f, one_minus ? 1.f : 0.f};
    };
    switch (modifier) {
    case AlphaModifier::SourceAlpha:
        return one(3, false);
    case AlphaModifier::OneMinusSourceAlpha:
        return one(3, true);
    case AlphaModifier::SourceRed:
        return one(0, false);
    case AlphaModifier::OneMinusSourceRed:
        return one(0, true);
    case AlphaModifier::SourceGreen:
        return one(1, false);
    case AlphaModifier::OneMinusSourceGreen:
        return one(1, true);
    case AlphaModifier::SourceBlue:
        return one(2, false);
    case AlphaModifier::OneMinusSourceBlue:
        return one(2, true);
    default:
        return {VALUE_ZERO, 0, 0, 1.f, 1.f};
    }
}

/// The comparisons of the alpha with its reference that pass: 1 less, 2 equal, 4 greater
s32 AlphaTestMask(Pica::FramebufferRegs::CompareFunc func) {
    using Func = Pica::FramebufferRegs::CompareFunc;
    switch (func) {
    case Func::Never:
        return 0;
    case Func::Equal:
        return 2;
    case Func::NotEqual:
        return 5;
    case Func::LessThan:
        return 1;
    case Func::LessThanOrEqual:
        return 3;
    case Func::GreaterThan:
        return 4;
    case Func::GreaterThanOrEqual:
        return 6;
    case Func::Always:
    default:
        return 7;
    }
}

} // Anonymous namespace

StandIn::StandIn(const Instance& instance_) : instance{instance_}, worker{1, "Stand-in shaders"} {
    const bool barycentric = instance.IsFragmentShaderBarycentricSupported();

    // The file of what this driver made of this shader text
    {
        const auto uuid = instance.GetPipelineCacheUUID();
        const u64 key =
            Common::HashCombine(Common::ComputeHash64(uuid.data(), uuid.size()),
                                u64{instance.GetVendorID()}, u64{instance.GetDeviceID()},
                                u64{instance.GetPhysicalDevice().getProperties().driverVersion},
                                u64{instance.OwnDriverVersion()},
                                Common::ComputeHash64(HostShaders::VULKAN_STAND_IN_FRAG.data(),
                                                      HostShaders::VULKAN_STAND_IN_FRAG.size()),
                                u64{barycentric});
        driver_cache_path = FileUtil::GetUserPath(FileUtil::UserPath::ShaderDir) + "vulkan" +
                            DIR_SEP + "pipeline" + DIR_SEP +
                            fmt::format("stand_in-{:016X}.bin", key);
        std::vector<u8> data;
        if (FileUtil::IOFile file{driver_cache_path, "rb"}; file.IsOpen()) {
            data.resize(file.GetSize());
            if (file.ReadBytes(data.data(), data.size()) != data.size()) {
                data.clear();
            }
        }
        // (Only the driver's own: by the header every such data begins with)
        vk::PipelineCacheHeaderVersionOne header{};
        if (data.size() >= sizeof(header)) {
            std::memcpy(&header, data.data(), sizeof(header));
        }
        if (data.size() < sizeof(header) || header.vendorID != instance.GetVendorID() ||
            header.deviceID != instance.GetDeviceID() || header.pipelineCacheUUID != uuid) {
            data.clear();
        }
        const vk::PipelineCacheCreateInfo cache_info = {
            .initialDataSize = data.size(),
            .pInitialData = data.data(),
        };
        driver_cache = instance.GetDevice().createPipelineCacheUnique(cache_info);
        driver_cache_stored = instance.GetDevice().getPipelineCacheData(*driver_cache).size();
        SetStandInDriverCache(*driver_cache);
        LOG_INFO(Render_Vulkan, "Stand-in fragment shader: {} bytes of the driver's from {}",
                 data.size(), driver_cache_path);
    }
    for (u32 variant = 0; variant < NUM_VARIANTS; variant++) {
        shaders[variant] = std::make_unique<Shader>(instance);
        Shader* const shader = shaders[variant].get();
        // Compiled by the worker, or by the build of a pipeline that comes to need it before
        shader->compile = [this, shader, variant, barycentric] {
            [[maybe_unused]] const auto start = ShaderTiming::Clock::now();
            const bool plain = variant < STAND_IN_PLAIN_VARIANTS;
            const std::string code =
                fmt::format("#version 450 core\n#define TEX0_KIND {}\n#define WRITES_DEPTH {}\n"
                            "#define BARYCENTRIC {}\n#define REAL_BRANCHES 1\n"
                            "#define SHADOW_TARGET {}\n",
                            plain ? variant / 2 : variant - STAND_IN_PLAIN_VARIANTS,
                            plain ? variant % 2 : 0u, barycentric ? 1 : 0, plain ? 0 : 1) +
                std::string{HostShaders::VULKAN_STAND_IN_FRAG};
            const std::vector<u32> spirv = CompileGLSL(code, vk::ShaderStageFlagBits::eFragment);
            if (spirv.empty()) {
                LOG_ERROR(Render_Vulkan, "The stand-in fragment shader {} did not compile",
                          variant);
            }
            shader->module = CompileSPV(spirv, instance.GetDevice());
            LOG_SHADER_TIMING("Stand-in fragment shader {} compiled: {:.1f} ms, {} words", variant,
                              ShaderTiming::MsSince(start), spirv.size());
            shader->MarkDone();
        };
        worker.QueueWork([shader] {
            PlaceBuildWorker(true);
            shader->CompileIfUnclaimed();
        });
    }
}

StandIn::~StandIn() {
    worker.WaitForRequests();
    SetStandInDriverCache(nullptr);
}

void StandIn::StoreDriverCacheWhenGrown() {
    worker.QueueWork([this] {
        const std::vector<u8> data = instance.GetDevice().getPipelineCacheData(*driver_cache);
        if (data.size() <= driver_cache_stored) {
            return;
        }
        // Written next to the file and moved into place: being killed while writing leaves the
        // file as it was
        const std::string temp_path = driver_cache_path + ".tmp";
        FileUtil::CreateFullPath(driver_cache_path);
        {
            FileUtil::IOFile file{temp_path, "wb"};
            if (!file.IsOpen() || file.WriteBytes(data.data(), data.size()) != data.size()) {
                LOG_ERROR(Render_Vulkan, "The stand-in's pipeline cache could not be written");
                return;
            }
        }
        FileUtil::Delete(driver_cache_path);
        if (!FileUtil::Rename(temp_path, driver_cache_path)) {
            LOG_ERROR(Render_Vulkan, "The stand-in's pipeline cache could not be put in place");
            return;
        }
        LOG_INFO(Render_Vulkan,
                 "Stand-in fragment shader: {} bytes of the driver's stored (were {})", data.size(),
                 driver_cache_stored);
        driver_cache_stored = data.size();
    });
}

const char* StandIn::WhyNotKnown(const FSConfig& fs, const Pica::Shader::UserConfig& user,
                                 TextureType bound_to_unit_0) {
    const auto& framebuffer = fs.framebuffer;
    const auto& texture = fs.texture;
    if (user.use_custom_normal) {
        return "a normal map of a texture pack";
    }
    if (texture.own_pixel != 0) {
        return "its target read at the pixel it writes";
    }
    if (framebuffer.requested_rgb_blend.RequiresMinMaxEmulation() ||
        framebuffer.requested_alpha_blend.RequiresMinMaxEmulation()) {
        return "blending by the lesser or the greater, done in the shader";
    }
    if (framebuffer.logic_op != Pica::FramebufferRegs::LogicOp::Copy) {
        return "a logic operation done in the shader";
    }
    if (texture.fog_mode == Pica::TexturingRegs::FogMode::Gas) {
        return "gas";
    }
    if (bound_to_unit_0 == TextureType::ShadowCube) {
        return "a cube of shadow maps";
    }
    return nullptr;
}

bool StandIn::Configure(const FSConfig& fs, const Pica::Shader::UserConfig& user,
                        TextureType bound_to_unit_0, u32 rate_log2, StandInConfig& config,
                        u32& variant) {
    const auto& framebuffer = fs.framebuffer;
    const auto& texture = fs.texture;
    const auto& lighting = fs.lighting;

    // (The procedural texture is another thing it does not do: below, where it is taken)
    const TextureType texture0_type = texture.texture0_type.Value();
    if (WhyNotKnown(fs, user, bound_to_unit_0) != nullptr) {
        return false;
    }

    config = {};
    const u32 kind = bound_to_unit_0 == TextureType::Shadow2D      ? 1u
                     : bound_to_unit_0 == TextureType::TextureCube ? 2u
                                                                   : 0u;
    if (framebuffer.shadow_rendering) {
        variant = STAND_IN_PLAIN_VARIANTS + kind;
    } else {
        variant = kind * 2 + (framebuffer.depth_from_viewport ? 0u : 1u);
        config.stage_count.y = static_cast<s32>(rate_log2);
    }

    using Scissor = Pica::RasterizerRegs::ScissorMode;
    const Scissor scissor = framebuffer.scissor_test_mode.Value();
    config.frame.y =
        framebuffer.depth_from_viewport                                                   ? 0
        : framebuffer.depthmap_enable == Pica::RasterizerRegs::DepthBuffering::WBuffering ? 1
                                                                                          : 2;
    config.frame.z = scissor == Scissor::Disabled ? 0 : scissor == Scissor::Include ? 2 : 1;
    if (framebuffer.color_unused) {
        // Nobody reads the colour (FSConfig::KeepDepthOnly): the fragment is placed and given
        // its depth, no more
        config.frame.x = AlphaTestMask(Pica::FramebufferRegs::CompareFunc::Always);
        return true;
    }
    config.frame.x = AlphaTestMask(framebuffer.alpha_test_func.Value());
    if (texture.fog_mode == Pica::TexturingRegs::FogMode::Fog) {
        config.frame.w = texture.fog_flip ? 2 : 1;
    }

    // A bit for each unit something takes
    u32 units_taken = 0;
    const auto take = [&units_taken](Source source) {
        if (source >= Source::Texture0 && source <= Source::Texture3) {
            units_taken |= 1u << (static_cast<u32>(source) - static_cast<u32>(Source::Texture0));
        }
    };

    // The combiner stages, up to the last that does anything
    for (u32 index = 0; index < texture.tev_stages.size(); index++) {
        const TevStageConfig stage = texture.tev_stages[index];
        StandInStage& out = config.stages[index];
        s32 does = 0;
        if (fs.TevStageUpdatesCombinerBufferColor(index)) {
            does |= 1;
        }
        if (fs.TevStageUpdatesCombinerBufferAlpha(index)) {
            does |= 2;
        }
        out.blue.w = static_cast<s32>(index);
        // (Passed over where the generated shader passes over it)
        const bool passes_on =
            stage.color_op == Operation::Replace && stage.alpha_op == Operation::Replace &&
            stage.color_source1 == Source::Previous && stage.alpha_source1 == Source::Previous &&
            stage.color_modifier1 == ColorModifier::SourceColor &&
            stage.alpha_modifier1 == AlphaModifier::SourceAlpha &&
            stage.GetColorMultiplier() == 1 && stage.GetAlphaMultiplier() == 1;
        if (passes_on) {
            out.alpha.w = does | 4;
            continue;
        }
        out.alpha.w = does;
        config.stage_count.x = static_cast<s32>(index + 1);

        // The first stage has nothing before it: "previous" is its third source there
        const auto color_source = [&](Source source) {
            return index == 0 && source == Source::Previous ? stage.color_source3.Value() : source;
        };
        const auto alpha_source = [&](Source source) {
            return index == 0 && source == Source::Previous ? stage.alpha_source3.Value() : source;
        };
        const std::array color_sources{color_source(stage.color_source1),
                                       color_source(stage.color_source2),
                                       color_source(stage.color_source3)};
        const std::array color_modifiers{stage.color_modifier1.Value(),
                                         stage.color_modifier2.Value(),
                                         stage.color_modifier3.Value()};
        const std::array alpha_sources{alpha_source(stage.alpha_source1),
                                       alpha_source(stage.alpha_source2),
                                       alpha_source(stage.alpha_source3)};
        const std::array alpha_modifiers{stage.alpha_modifier1.Value(),
                                         stage.alpha_modifier2.Value(),
                                         stage.alpha_modifier3.Value()};
        const Operation color_op = stage.color_op.Value();
        const Operation alpha_op = stage.alpha_op.Value();
        const bool alpha_of_color = color_op == Operation::Dot3_RGBA;
        for (u32 n = 0; n < 3; n++) {
            const Operand color = ColorOperand(color_modifiers[n], color_sources[n]);
            out.red[n] = color.red;
            out.green[n] = color.green;
            out.blue[n] = color.blue;
            out.color_sign[n] = color.sign;
            out.color_add[n] = color.add;
            if (n < OperandsOf(color_op)) {
                take(color_sources[n]);
            }
            const Operand alpha = AlphaOperand(alpha_modifiers[n], alpha_sources[n]);
            out.alpha[n] = alpha.red;
            out.alpha_sign[n] = alpha.sign;
            out.alpha_add[n] = alpha.add;
            if (!alpha_of_color && n < OperandsOf(alpha_op)) {
                take(alpha_sources[n]);
            }
        }
        out.red.w = static_cast<s32>(color_op);
        out.green.w = static_cast<s32>(alpha_op);
        out.color_sign.w = static_cast<f32>(stage.GetColorMultiplier());
        out.color_add.w = static_cast<f32>(stage.GetAlphaMultiplier());
    }

    if (lighting.enable) {
        using Sampler = LightingRegs::LightingSampler;
        using Input = LightingRegs::LightingLutInput;
        const auto supported = [&lighting](Sampler sampler) {
            return LightingRegs::IsLightingSamplerSupported(lighting.config, sampler);
        };
        s32 flags = 0;
        // (Whether a table that is looked up is looked up by the half vector)
        bool by_half_vector = false;
        const auto note_input = [&by_half_vector](const LutConfig& lut) {
            const Input input = lut.type.Value();
            by_half_vector |= input == Input::NH || input == Input::VH || input == Input::CP;
        };
        // A shared table: looked up, a constant (flat, or 1 where there is none), or for the
        // green and blue reflection the red one's value
        const auto set_lut = [&](u32 which, const LutConfig& lut, Sampler sampler, bool as_red) {
            const bool there = lut.enable && supported(sampler);
            config.lut_values[which].x = lut.GetScale();
            if (!there) {
                config.luts[which].x = as_red ? LUT_AS_RED : LUT_CONSTANT;
                config.lut_values[which].y = 1.f;
            } else if (lut.flat == LutConfig::FlatZero) {
                config.luts[which].x = LUT_CONSTANT;
                config.lut_values[which].y = 0.f;
            } else if (lut.flat == LutConfig::FlatOne) {
                config.luts[which].x = LUT_CONSTANT;
                config.lut_values[which].y = lut.GetScale();
            } else {
                config.luts[which].x = LUT_LOOKED_UP;
                config.luts[which].y = static_cast<s32>(lut.type.Value());
                config.luts[which].z = lut.abs_input ? 1 : 0;
                note_input(lut);
            }
            return config.luts[which].x == LUT_LOOKED_UP;
        };
        const bool d0_looked_up = set_lut(LUT_D0, lighting.lut_d0, Sampler::Distribution0, false);
        const bool d1_looked_up = set_lut(LUT_D1, lighting.lut_d1, Sampler::Distribution1, false);
        const bool fresnel = lighting.lut_fr.enable && supported(Sampler::Fresnel);
        set_lut(LUT_FR, lighting.lut_fr, Sampler::Fresnel, false);
        const bool rr_looked_up = set_lut(LUT_RR, lighting.lut_rr, Sampler::ReflectRed, false);
        const bool rg_looked_up = set_lut(LUT_RG, lighting.lut_rg, Sampler::ReflectGreen, true);
        const bool rb_looked_up = set_lut(LUT_RB, lighting.lut_rb, Sampler::ReflectBlue, true);
        // The spot table is each light's own: only how it is looked up is shared
        config.luts[LUT_SP].y = static_cast<s32>(lighting.lut_sp.type.Value());
        config.luts[LUT_SP].z = lighting.lut_sp.abs_input ? 1 : 0;
        config.lut_values[LUT_SP].x = lighting.lut_sp.GetScale();

        s32 count = 0;
        const u32 src_num = lighting.src_num;
        for (u32 index = 0; index < src_num; index++) {
            const Pica::Shader::Light light = lighting.lights[index];
            const bool last = index == src_num - 1;
            const bool spec0_used = !light.specular_0_zero;
            const bool spec1_used = !light.specular_1_zero;
            const bool primary_used = !light.diffuse_zero || !light.ambient_zero;
            const bool secondary_used = spec0_used || spec1_used;
            const bool light_used = primary_used || secondary_used;
            // A light without a colour adds nothing; only the last one is gone through all the
            // same, for the Fresnel factor it gives
            if (!light_used && !(last && fresnel)) {
                continue;
            }
            s32 bits = 0;
            if (light.directional) {
                bits |= LIGHT_DIRECTIONAL;
            }
            if (light.two_sided_diffuse) {
                bits |= LIGHT_TWO_SIDED;
            }
            if (last && fresnel) {
                bits |= LIGHT_FRESNEL;
            }
            if (light_used) {
                bool attenuated = false;
                if (light.dist_atten_enable) {
                    bits |= LIGHT_DISTANCE;
                    attenuated = true;
                }
                if (light.spot_atten_enable && supported(Sampler::SpotlightAttenuation)) {
                    if (light.spot_one) {
                        bits |= LIGHT_SPOT_FLAT;
                    } else {
                        bits |= LIGHT_SPOT;
                        attenuated = true;
                        note_input(lighting.lut_sp);
                    }
                }
                if (spec0_used) {
                    bits |= LIGHT_SPECULAR_0;
                }
                if (spec1_used) {
                    bits |= LIGHT_SPECULAR_1;
                }
                if (light.geometric_factor_0) {
                    bits |= LIGHT_GEOMETRIC_0;
                }
                if (light.geometric_factor_1) {
                    bits |= LIGHT_GEOMETRIC_1;
                }
                if ((light.geometric_factor_0 && spec0_used) ||
                    (light.geometric_factor_1 && spec1_used)) {
                    bits |= LIGHT_GEOMETRIC;
                }
                if (lighting.shadow_primary && light.shadow_enable) {
                    bits |= LIGHT_SHADOW_PRIMARY;
                }
                if (lighting.shadow_secondary && light.shadow_enable) {
                    bits |= LIGHT_SHADOW_SECONDARY;
                }
                // Where the generated shader passes over the rest of a light that adds nothing
                // at a pixel, this one does
                const bool facing_scales_all =
                    light.ambient_zero && (!secondary_used || lighting.clamp_highlights);
                const bool looks_up =
                    (spec0_used && d0_looked_up) ||
                    (spec1_used && (d1_looked_up || rr_looked_up || rg_looked_up || rb_looked_up));
                if (looks_up && (facing_scales_all || attenuated)) {
                    bits |= LIGHT_SKIPS;
                    if (facing_scales_all) {
                        bits |= LIGHT_SKIPS_FACING_AWAY;
                    }
                }
            }
            config.lights[count].x = static_cast<s32>(light.num.Value());
            config.lights[count].y = bits;
            count++;
        }

        if (lighting.bump_renorm) {
            flags |= LIGHTING_RENORM;
        }
        if (lighting.clamp_highlights) {
            flags |= LIGHTING_CLAMP_HIGHLIGHTS;
        }
        if (lighting.enable_primary_alpha) {
            flags |= LIGHTING_PRIMARY_ALPHA;
        }
        if (lighting.enable_secondary_alpha) {
            flags |= LIGHTING_SECONDARY_ALPHA;
        }
        if (lighting.enable_shadow) {
            flags |= LIGHTING_SHADOW;
            if (lighting.shadow_invert) {
                flags |= LIGHTING_SHADOW_INVERT;
            }
            if (lighting.shadow_alpha) {
                flags |= LIGHTING_SHADOW_ALPHA;
            }
            config.shadow.x = static_cast<s32>(lighting.shadow_selector.Value());
            units_taken |= 1u << lighting.shadow_selector;
        }
        if (by_half_vector) {
            flags |= LIGHTING_HALF_VECTOR;
        }
        if (lighting.config == LightingRegs::LightingConfig::Config7) {
            flags |= LIGHTING_TANGENT;
        }
        using Bump = LightingRegs::LightingBumpMode;
        const Bump bump = lighting.bump_mode.Value();
        if (bump == Bump::NormalMap || bump == Bump::TangentMap) {
            config.lighting.y = bump == Bump::NormalMap ? 1 : 2;
            config.lighting.z = static_cast<s32>(lighting.bump_selector.Value());
            units_taken |= 1u << lighting.bump_selector;
        }
        // With lighting on and no light left there is still the scene's ambient colour: the
        // shader goes through no light then, which it does for a count below zero as well
        config.lighting.x = count != 0 ? count : -1;
        config.lighting.w = flags;
    }

    if ((units_taken & 8u) != 0 && fs.proctex.enable) {
        return false;
    }

    // The texture units that are taken: how each is sampled
    for (u32 unit = 0; unit < 3; unit++) {
        if ((units_taken & (1u << unit)) == 0) {
            continue;
        }
        Common::Vec4i& out = config.units[unit];
        if ((texture.single_level >> unit) & 1) {
            out.x = 1;
        } else {
            out.x = texture.hardware_lod ? 2 : 3;
        }
        out.y = static_cast<s32>(texture.texture_border_color[unit].enable_s.Value()) |
                static_cast<s32>(texture.texture_border_color[unit].enable_t.Value()) << 1;
        out.z = static_cast<s32>((texture.rows_from_top >> unit) & 1);
    }
    if (config.units[0].x != 0) {
        if (texture0_type == TextureType::Disabled) {
            config.units[0].x = 0;
        } else if (texture0_type == TextureType::Projection2D) {
            config.units[0].x = 4;
        } else if (texture0_type != TextureType::Texture2D) {
            config.units[0].x = 1;
        }
    }
    config.units[0].w = texture.shadow_texture_orthographic ? 1 : 0;
    config.units[2].w = texture.texture2_use_coord1 ? 1 : 0;
    return true;
}

} // namespace Vulkan
