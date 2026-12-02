// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The fragment shader a draw is drawn with while its own is still being compiled (an option, see
// Vulkan::StandIn): one shader for every configuration of the PICA's fragment stage it knows,
// which reads from uniforms what a generated shader has built in. It works out what the generated
// shader of the same configuration works out, by the same expressions, and takes several times
// as long for a pixel.
//
// Without a #version line: whoever compiles it puts that before the text, and these:
//   TEX0_KIND     what texture unit 0 is declared as: 0 a 2D texture, 1 a shadow map, 2 a cube map
//   WRITES_DEPTH  1: the shader sets the depth (W-buffering, or a depth range the viewport cannot
//                 take); 0: the depth is the rasterizer's
//   BARYCENTRIC   1: the quaternions of the three vertices come as they are and are put together
//                 here; 0: the stage before did that
//   REAL_BRANCHES 1: what depends on the configuration is branched on, not worked out both ways
//   SHADOW_TARGET 1: the draw renders a shadow map: what it comes to goes into the image of the
//                 map, texel by texel, and no colour or depth is written (WRITES_DEPTH is 0)

#extension GL_ARB_separate_shader_objects : enable
#extension GL_EXT_control_flow_attributes : enable
#if BARYCENTRIC
#extension GL_EXT_fragment_shader_barycentric : enable
#endif

#if REAL_BRANCHES
#define BRANCH [[dont_flatten]]
#else
#define BRANCH
#endif

layout (location = 1) in vec4 primary_color;
layout (location = 2) in vec2 texcoord0;
layout (location = 3) in vec2 texcoord1;
layout (location = 4) in vec2 texcoord2;
layout (location = 5) in float texcoord0_w;
#if BARYCENTRIC
layout (location = 6) in pervertexEXT vec4 normquats[];
#else
layout (location = 6) in vec4 normquat;
#endif
layout (location = 7) in vec3 view;
layout (location = 8) in float w_depth;

layout (location = 0) out vec4 color;

#define NUM_TEV_STAGES 6
#define NUM_LIGHTS 8
#define NUM_LIGHTING_SAMPLERS 24

struct LightSrc {
    vec3 specular_0;
    vec3 specular_1;
    vec3 diffuse;
    vec3 ambient;
    vec3 position;
    float position_length;
    vec3 spot_direction;
    float dist_atten_bias;
    float dist_atten_scale;
};

// One combiner stage (Vulkan::StandInStage). The values a stage can take are kept as 40 floats,
// four for each: the vertex colour, the two colours of lighting, the four texture units, the
// combiner buffer, the stage's constant and what the stage before put out.
struct Stage {
    // Where the red of the three colour operands is among the values (x, y, z); the operation
    ivec4 red;
    // The same for green; the operation of the alpha
    ivec4 green;
    // The same for blue; which of the PICA's stages this is
    ivec4 blue;
    // Where the three alpha operands are; 1: the stage's colour goes into the buffer, 2: its
    // alpha does, 4: the stage puts out what it was given
    ivec4 alpha;
    // An operand is its value times the sign plus the addend: (1, 0) as it is, (-1, 1) one minus
    // it. In w: what the colour, and with alpha_sign the alpha, is multiplied by at the end.
    vec4 color_sign;
    vec4 color_add;
    vec4 alpha_sign;
    vec4 alpha_add;
};

// Pica::Shader::Generator::FSUniformData, with Vulkan::StandInConfig after it
layout (set = 0, binding = 2, std140) uniform fs_data {
    int framebuffer_scale;
    int alphatest_ref;
    float depth_scale;
    float depth_offset;
    float shadow_bias_constant;
    float shadow_bias_linear;
    int scissor_x1;
    int scissor_y1;
    int scissor_x2;
    int scissor_y2;
    int fog_lut_offset;
    int proctex_noise_lut_offset;
    int proctex_color_map_offset;
    int proctex_alpha_map_offset;
    int proctex_lut_offset;
    int proctex_diff_lut_offset;
    float proctex_bias;
    int shadow_texture_bias;
    ivec4 lighting_lut_offset[NUM_LIGHTING_SAMPLERS / 4];
    vec3 fog_color;
    vec2 proctex_noise_f;
    vec2 proctex_noise_a;
    vec2 proctex_noise_p;
    vec3 lighting_global_ambient;
    LightSrc light_src[NUM_LIGHTS];
    vec4 const_color[NUM_TEV_STAGES];
    vec4 tev_combiner_buffer_color;
    vec3 tex_lod_bias;
    vec4 tex_border_color[3];
    vec4 blend_color;
    vec4 tex_size[3];

    // x: the comparisons of the alpha with its reference that pass (1 less, 2 equal, 4 greater);
    // y: the depth, 0 the rasterizer's, 1 the vertex stage's (W-buffering), 2 by scale and offset;
    // z: the scissor test, 0 none, 1 drops what is inside, 2 what is outside;
    // w: fog, 0 none, 1 by the depth, 2 by one minus it
    ivec4 si_frame;
    // A texture unit. x: 0 not sampled, 1 its only level, 2 the GPU's level with the bias, 3 the
    // level by the PICA's formula, 4 (unit 0) projected; y: 1 the border colour outside 0..1 in
    // s, 2 in t; z: rows from the top; w: of unit 0 a shadow map without perspective, of unit 2
    // sampled with the coordinates of unit 1
    ivec4 si_units[3];
    // x: the lights (0: no lighting); y: 0 no bump mapping, 1 a normal map, 2 a tangent map;
    // z: its unit; w: bits, see LIGHTING_ below
    ivec4 si_lighting;
    // x: the unit of the shadow
    ivec4 si_shadow;
    // The tables the lights share, in the order D0, D1, SP, FR, RR, RG, RB. x: 0 not there and
    // 2 flat (the value is si_lut_values.y), 1 looked up, 3 the red reflection's value;
    // y: what it is looked up by; z: by its absolute value
    ivec4 si_luts[7];
    // x: its scale; y: its value where it is not looked up
    vec4 si_lut_values[7];
    // A light. x: which of the PICA's; y: bits, see LIGHT_ below
    ivec4 si_lights[NUM_LIGHTS];
    // x: the stages gone through; y: the draw is shaded once for a square of 1, 2 or 4 pixels a
    // side (0, 1, 2): the level of detail of its textures goes by pixels all the same
    ivec4 si_stage_count;
    Stage si_stages[NUM_TEV_STAGES];
};

layout (set = 0, binding = 3) uniform samplerBuffer texture_buffer_lut_lf;

#if TEX0_KIND == 1
layout (set = 1, binding = 0) uniform usampler2D tex0;
#elif TEX0_KIND == 2
layout (set = 1, binding = 0) uniform samplerCube tex0;
#else
layout (set = 1, binding = 0) uniform sampler2D tex0;
#endif
layout (set = 1, binding = 1) uniform sampler2D tex1;
layout (set = 1, binding = 2) uniform sampler2D tex2;

#if SHADOW_TARGET
layout (set = 2, binding = 0, r32ui) uniform uimage2D shadow_buffer;
#endif

const int LIGHTING_RENORM = 1;
const int LIGHTING_CLAMP_HIGHLIGHTS = 2;
const int LIGHTING_SHADOW = 4;
const int LIGHTING_SHADOW_INVERT = 8;
const int LIGHTING_SHADOW_ALPHA = 16;
const int LIGHTING_PRIMARY_ALPHA = 32;
const int LIGHTING_SECONDARY_ALPHA = 64;
const int LIGHTING_HALF_VECTOR = 128;
const int LIGHTING_TANGENT = 256;

const int LIGHT_DIRECTIONAL = 1;
const int LIGHT_TWO_SIDED = 2;
const int LIGHT_DISTANCE = 4;
const int LIGHT_SPOT = 8;
const int LIGHT_SPOT_FLAT = 16;
const int LIGHT_FRESNEL = 32;
const int LIGHT_SKIPS = 64;
const int LIGHT_SKIPS_FACING_AWAY = 128;
const int LIGHT_GEOMETRIC = 256;
const int LIGHT_GEOMETRIC_0 = 512;
const int LIGHT_GEOMETRIC_1 = 1024;
const int LIGHT_SPECULAR_0 = 2048;
const int LIGHT_SPECULAR_1 = 4096;
const int LIGHT_SHADOW_PRIMARY = 8192;
const int LIGHT_SHADOW_SECONDARY = 16384;

const int LUT_D0 = 0;
const int LUT_D1 = 1;
const int LUT_SP = 2;
const int LUT_FR = 3;
const int LUT_RR = 4;
const int LUT_RG = 5;
const int LUT_RB = 6;

vec3 quaternion_rotate(vec4 q, vec3 v) {
    return v + cross(q.xyz, cross(q.xyz, v) + v * q.w) * 2.0;
}

float byteround(float x) {
    return round(x * 255.0) * (1.0 / 255.0);
}

vec3 byteround(vec3 x) {
    return round(x * 255.0) * (1.0 / 255.0);
}

vec4 byteround(vec4 x) {
    return round(x * 255.0) * (1.0 / 255.0);
}

float getLod(vec2 coord) {
    vec2 d = max(abs(dFdx(coord)), abs(dFdy(coord)));
    return log2(max(d.x, d.y));
}

bool OnBorder(int unit, vec2 coord) {
    int sides = si_units[unit].y;
    return ((sides & 1) != 0 && (coord.x < 0.0 || coord.x > 1.0)) ||
           ((sides & 2) != 0 && (coord.y < 0.0 || coord.y > 1.0));
}

vec4 Sample2D(sampler2D tex, int unit, vec2 coord) {
    ivec4 how = si_units[unit];
    vec4 texel = vec4(0.0);
    BRANCH if (how.x != 0) {
        if (OnBorder(unit, coord)) {
            texel = tex_border_color[unit];
        } else {
            vec2 at = how.z != 0 ? vec2(coord.x, 1.0 - coord.y) : coord;
            BRANCH if (how.x == 1) {
                texel = textureLod(tex, at, 0.0);
            } else BRANCH if (how.x == 2) {
                texel = texture(tex, at, tex_lod_bias[unit] - float(si_stage_count.y));
            } else {
                texel = textureLod(tex, at,
                                   getLod(coord * tex_size[unit].xy) + tex_lod_bias[unit] -
                                       float(si_stage_count.y));
            }
        }
    }
    return texel;
}

#if TEX0_KIND == 1
float CompareShadow(ivec2 at, ivec2 size, uint texel, uint z) {
    if (any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, size))) {
        return 1.0;
    }
    return (texel >> 8) <= z ? 0.0 : float(texel & 255u) * (1.0 / 255.0);
}

vec4 SampleUnit0() {
    vec4 texel = vec4(0.0);
    BRANCH if (si_units[0].x != 0) {
        if (OnBorder(0, texcoord0)) {
            texel = tex_border_color[0];
        } else {
            vec2 uv = si_units[0].w != 0 ? texcoord0 : texcoord0 / vec2(texcoord0_w);
            uint z = uint(max(0, int(min(abs(texcoord0_w), 1.0) * 16777215.0) - shadow_texture_bias));
            vec2 size = tex_size[0].xy;
            ivec2 whole_size = ivec2(size);
            vec2 coord = fma(size, uv, vec2(-0.5));
            vec2 coord_floor = floor(coord);
            vec2 f = coord - coord_floor;
            ivec2 i = ivec2(coord_floor);
            // The four texels around the point with one gather, at the corner they share: it
            // returns those at (0, 1), (1, 1), (1, 0) and (0, 0), in that order
            uvec4 texels = textureGather(tex0, (coord_floor + vec2(1.0)) * tex_size[0].zw, 0);
            vec2 s_xy = vec2(CompareShadow(i, whole_size, texels.w, z),
                             CompareShadow(i + ivec2(1, 0), whole_size, texels.z, z));
            vec2 s_zw = vec2(CompareShadow(i + ivec2(0, 1), whole_size, texels.x, z),
                             CompareShadow(i + ivec2(1, 1), whole_size, texels.y, z));
            vec2 t = mix(s_xy, s_zw, f.yy);
            texel = vec4(mix(t.x, t.y, f.x));
        }
    }
    return texel;
}
#elif TEX0_KIND == 2
vec4 SampleUnit0() {
    vec4 texel = vec4(0.0);
    BRANCH if (si_units[0].x != 0) {
        if (OnBorder(0, texcoord0)) {
            texel = tex_border_color[0];
        } else {
            texel = texture(tex0, vec3(texcoord0, texcoord0_w), -float(si_stage_count.y));
        }
    }
    return texel;
}
#else
vec4 SampleUnit0() {
    vec4 texel;
    BRANCH if (si_units[0].x == 4) {
        if (OnBorder(0, texcoord0)) {
            texel = tex_border_color[0];
        } else {
            float t = si_units[0].z != 0 ? texcoord0_w - texcoord0.y : texcoord0.y;
            texel = textureProj(tex0, vec3(texcoord0.x, t, texcoord0_w),
                                -float(si_stage_count.y));
        }
    } else {
        texel = Sample2D(tex0, 0, texcoord0);
    }
    return texel;
}
#endif

// What a lighting table holds at a position: of 0 to 1 in 256 steps, or of -1 to 1 in as many
float LightingLut(int table, float pos, bool from_zero) {
    float steps = from_zero ? 256.0 : 128.0;
    float lowest = from_zero ? 0.0 : -128.0;
    float highest = from_zero ? 255.0 : 127.0;
    int index = int(clamp(floor(pos * steps), lowest, highest));
    float delta = fma(pos, steps, -float(index));
    index += index < 0 ? 256 : 0;
    vec2 entry =
        texelFetch(texture_buffer_lut_lf, lighting_lut_offset[table >> 2][table & 3] + index).rg;
    return fma(entry.g, delta, entry.r);
}

// A table by the configuration of one of the shared ones: its position among what a table can be
// looked up by, as it is or of its absolute value, of which a light lit from one side takes none
// below zero
float LookedUp(int which, int table, float inputs[6], bool two_sided) {
    ivec4 lut = si_luts[which];
    float pos = inputs[lut.y];
    bool from_zero = lut.z != 0;
    if (from_zero) {
        pos = two_sided ? abs(pos) : max(pos, 0.0);
    }
    return si_lut_values[which].x * LightingLut(table, pos, from_zero);
}

float SharedLut(int which, int table, float inputs[6], bool two_sided) {
    float value = si_lut_values[which].y;
    BRANCH if (si_luts[which].x == 1) {
        value = LookedUp(which, table, inputs, two_sided);
    }
    return value;
}

// What a combiner stage can take, four floats each (see Stage): an operand is one of them for each
// of its components, which is all the ways an operand can be picked from a value. Everything is
// put here as soon as it is worked out and read from here, so that it is held once.
float values[40];

void Put(int at, vec4 value) {
    values[at] = value.x;
    values[at + 1] = value.y;
    values[at + 2] = value.z;
    values[at + 3] = value.w;
}

const int VALUE_PRIMARY_COLOR = 0;
const int VALUE_PRIMARY_FRAGMENT_COLOR = 4;
const int VALUE_SECONDARY_FRAGMENT_COLOR = 8;
const int VALUE_TEXTURE_0 = 12;
const int VALUE_TEXTURE_1 = 16;
const int VALUE_TEXTURE_2 = 20;
const int VALUE_TEXTURE_3 = 24;
const int VALUE_BUFFER = 28;
const int VALUE_CONSTANT = 32;
const int VALUE_PREVIOUS = 36;

vec4 TexelOf(int unit) {
    int at = VALUE_TEXTURE_0 + unit * 4;
    return vec4(values[at], values[at + 1], values[at + 2], values[at + 3]);
}

void Lighting() {
    int flags = si_lighting.w;

    vec3 surface_normal = vec3(0.0, 0.0, 1.0);
    vec3 surface_tangent = vec3(1.0, 0.0, 0.0);
    if (si_lighting.y != 0) {
        vec3 perturbation = TexelOf(si_lighting.z).rgb * 2.0 - vec3(1.0);
        if (si_lighting.y == 1) {
            surface_normal = perturbation;
            if ((flags & LIGHTING_RENORM) != 0) {
                float val = 1.0 - fma(perturbation.x, perturbation.x, perturbation.y * perturbation.y);
                surface_normal.z = sqrt(max(val, 0.0));
            }
        } else {
            surface_tangent = perturbation;
        }
    }

#if BARYCENTRIC
    vec4 normquat_0 = normquats[0];
    vec4 normquat_1 = normquats[1];
    vec4 normquat_2 = normquats[2];
    normquat_1 = dot(normquat_0, normquat_1) < 0.0 ? -normquat_1 : normquat_1;
    normquat_2 = dot(normquat_0, normquat_2) < 0.0 ? -normquat_2 : normquat_2;
    vec4 normquat = normquat_0 * gl_BaryCoordEXT.x +
                    (normquat_1 * gl_BaryCoordEXT.y + normquat_2 * gl_BaryCoordEXT.z);
#endif
    vec4 normalized_normquat = normalize(normquat);
    vec3 normal = quaternion_rotate(normalized_normquat, surface_normal);
    vec3 tangent = quaternion_rotate(normalized_normquat, surface_tangent);

    vec4 shadow = vec4(1.0);
    if ((flags & LIGHTING_SHADOW) != 0) {
        shadow = TexelOf(si_shadow.x);
        if ((flags & LIGHTING_SHADOW_INVERT) != 0) {
            shadow = vec4(1.0) - shadow;
        }
    }

    vec3 normalized_view = normalize(view);
    // What a table can be looked up by: NH, VH, NV, LN, SP, CP
    float inputs[6] = float[6](0.0, 0.0, dot(normal, normalized_view), 0.0, 0.0, 0.0);

    vec4 diffuse_sum = vec4(0.0, 0.0, 0.0, 1.0);
    vec4 specular_sum = vec4(0.0, 0.0, 0.0, 1.0);
    int count = si_lighting.x;
    for (int i = 0; i < count; i++) {
        int num = si_lights[i].x;
        int light = si_lights[i].y;
        bool two_sided = (light & LIGHT_TWO_SIDED) != 0;

        vec3 light_vector = light_src[num].position;
        float light_distance = light_src[num].position_length;
        BRANCH if ((light & LIGHT_DIRECTIONAL) == 0) {
            light_vector = light_vector + view;
            light_distance = length(light_vector);
            light_vector = normalize(light_vector);
        }
        vec3 half_vector = normalized_view + light_vector;

        float facing = dot(light_vector, normal);
        float dot_product = two_sided ? abs(facing) : max(facing, 0.0);
        float clamp_highlights =
            (flags & LIGHTING_CLAMP_HIGHLIGHTS) != 0 ? sign(dot_product) : 1.0;

        inputs[3] = facing;
        inputs[4] = dot(light_vector, light_src[num].spot_direction);
        BRANCH if ((flags & LIGHTING_HALF_VECTOR) != 0) {
            vec3 normalized_half_vector = normalize(half_vector);
            inputs[0] = dot(normal, normalized_half_vector);
            inputs[1] = dot(normalized_view, normalized_half_vector);
            if ((flags & LIGHTING_TANGENT) != 0) {
                inputs[5] = dot(normalized_half_vector - normal * inputs[0], tangent);
            }
        }

        float dist_atten = 1.0;
        BRANCH if ((light & LIGHT_DISTANCE) != 0) {
            float index = fma(light_src[num].dist_atten_scale, light_distance,
                              light_src[num].dist_atten_bias);
            dist_atten = LightingLut(16 + num, clamp(index, 0.0, 1.0), true);
        }

        // Only the last light has the Fresnel factor
        BRANCH if ((light & LIGHT_FRESNEL) != 0) {
            float value = SharedLut(LUT_FR, 3, inputs, two_sided);
            if ((flags & LIGHTING_PRIMARY_ALPHA) != 0) {
                diffuse_sum.a = value;
            }
            if ((flags & LIGHTING_SECONDARY_ALPHA) != 0) {
                specular_sum.a = value;
            }
        }

        float spot_atten = 1.0;
        BRANCH if ((light & LIGHT_SPOT) != 0) {
            spot_atten = LookedUp(LUT_SP, 8 + num, inputs, two_sided);
        } else if ((light & LIGHT_SPOT_FLAT) != 0) {
            spot_atten = si_lut_values[LUT_SP].x;
        }
        float atten = dist_atten * spot_atten;

        // Where the light adds nothing its tables are not looked up, as in the generated shader
        bool adds = true;
        if ((light & LIGHT_SKIPS) != 0) {
            float scale = (light & LIGHT_SKIPS_FACING_AWAY) != 0 ? atten * dot_product : atten;
            adds = scale != 0.0;
        }
        BRANCH if (adds) {
            float geo_factor = 1.0;
            if ((light & LIGHT_GEOMETRIC) != 0) {
                geo_factor = dot(half_vector, half_vector);
                geo_factor = geo_factor == 0.0 ? 0.0 : min(dot_product / geo_factor, 1.0);
            }

            vec3 specular_0 = vec3(0.0);
            BRANCH if ((light & LIGHT_SPECULAR_0) != 0) {
                specular_0 = light_src[num].specular_0 * SharedLut(LUT_D0, 0, inputs, two_sided);
                if ((light & LIGHT_GEOMETRIC_0) != 0) {
                    specular_0 *= geo_factor;
                }
            }

            vec3 specular_1 = vec3(0.0);
            BRANCH if ((light & LIGHT_SPECULAR_1) != 0) {
                float refl_r = SharedLut(LUT_RR, 6, inputs, two_sided);
                float refl_g = refl_r;
                BRANCH if (si_luts[LUT_RG].x != 3) {
                    refl_g = SharedLut(LUT_RG, 5, inputs, two_sided);
                }
                float refl_b = refl_r;
                BRANCH if (si_luts[LUT_RB].x != 3) {
                    refl_b = SharedLut(LUT_RB, 4, inputs, two_sided);
                }
                float d1 = SharedLut(LUT_D1, 1, inputs, two_sided);
                specular_1 = (vec3(refl_r, refl_g, refl_b) * d1) * light_src[num].specular_1;
                if ((light & LIGHT_GEOMETRIC_1) != 0) {
                    specular_1 *= geo_factor;
                }
            }

            // The shadow darkens the light's diffuse part, not its ambient one
            vec3 diffuse = light_src[num].diffuse * dot_product;
            if ((light & LIGHT_SHADOW_PRIMARY) != 0) {
                diffuse *= shadow.rgb;
            }
            diffuse_sum.rgb += (diffuse + light_src[num].ambient) * atten;

            vec3 specular = (specular_0 + specular_1) * (clamp_highlights * atten);
            if ((light & LIGHT_SHADOW_SECONDARY) != 0) {
                specular *= shadow.rgb;
            }
            specular_sum.rgb += specular;
        }
    }

    if ((flags & LIGHTING_SHADOW_ALPHA) != 0) {
        if ((flags & LIGHTING_PRIMARY_ALPHA) != 0) {
            diffuse_sum.a *= shadow.a;
        }
        if ((flags & LIGHTING_SECONDARY_ALPHA) != 0) {
            specular_sum.a *= shadow.a;
        }
    }

    diffuse_sum.rgb += lighting_global_ambient;
    diffuse_sum = clamp(diffuse_sum, vec4(0.0), vec4(1.0));
    specular_sum = clamp(specular_sum, vec4(0.0), vec4(1.0));
    Put(VALUE_PRIMARY_FRAGMENT_COLOR, diffuse_sum);
    Put(VALUE_SECONDARY_FRAGMENT_COLOR, specular_sum);
}

vec3 CombineColor(int operation, vec3 c1, vec3 c2, vec3 c3) {
    vec3 result;
    BRANCH if (operation < 2) {
        result = operation == 0 ? c1 : c1 * c2;
    } else BRANCH if (operation < 4) {
        result = c1 + c2;
        result -= operation == 3 ? vec3(0.5) : vec3(0.0);
    } else BRANCH if (operation < 6) {
        result = operation == 4 ? mix(c2, c1, c3) : c1 - c2;
    } else BRANCH if (operation < 8) {
        result = vec3(dot(c1 - vec3(0.5), c2 - vec3(0.5)) * 4.0);
    } else BRANCH if (operation == 8) {
        result = fma(c1, c2, c3);
    } else BRANCH if (operation == 9) {
        result = min(c1 + c2, vec3(1.0)) * c3;
    } else {
        result = vec3(0.0);
    }
    return result;
}

float CombineAlpha(int operation, float a1, float a2, float a3) {
    float result;
    BRANCH if (operation < 2) {
        result = operation == 0 ? a1 : a1 * a2;
    } else BRANCH if (operation < 4) {
        result = a1 + a2;
        result -= operation == 3 ? 0.5 : 0.0;
    } else BRANCH if (operation < 6) {
        result = operation == 4 ? mix(a2, a1, a3) : a1 - a2;
    } else BRANCH if (operation == 8) {
        result = fma(a1, a2, a3);
    } else BRANCH if (operation == 9) {
        result = min(a1 + a2, 1.0) * a3;
    } else {
        result = 0.0;
    }
    return result;
}

#if SHADOW_TARGET
// A texel of a shadow map with a fragment at depth d and of intensity s put in: the depth in its
// upper 24 bits, the intensity in the lower 8
uint UpdateShadow(uint pixel, uint d, uint s) {
    uvec2 ref = uvec2(pixel >> 8, pixel & 0xFFu);
    if (d < ref.x) {
        if (s == 0u) {
            ref.x = d;
        } else {
            s = uint(float(s) / (shadow_bias_constant + shadow_bias_linear * float(d) / float(ref.x)));
            ref.y = min(s, ref.y);
        }
    }
    return (ref.x << 8) | ref.y;
}
#endif

void main() {
    // The alpha test passes nothing
    if (si_frame.x == 0) {
        discard;
    }

#if SHADOW_TARGET
    float depth = si_frame.y == 0 ? gl_FragCoord.z
                  : (si_frame.y == 1 ? w_depth : fma(-gl_FragCoord.z, depth_scale, depth_offset));
#elif WRITES_DEPTH
    float depth = si_frame.y == 1 ? w_depth : fma(-gl_FragCoord.z, depth_scale, depth_offset);
    gl_FragDepth = depth;
#else
    float depth = gl_FragCoord.z;
#endif

    if (si_frame.z != 0) {
        bool inside =
            all(greaterThanEqual(gl_FragCoord.xy, vec2(float(scissor_x1), float(scissor_y1)))) &&
            all(lessThan(gl_FragCoord.xy, vec2(float(scissor_x2), float(scissor_y2))));
        if (inside == (si_frame.z == 1)) {
            discard;
        }
    }

    vec4 value = SampleUnit0();
    Put(VALUE_TEXTURE_0, value);
    value = Sample2D(tex1, 1, texcoord1);
    Put(VALUE_TEXTURE_1, value);
    value = Sample2D(tex2, 2, si_units[2].w != 0 ? texcoord1 : texcoord2);
    Put(VALUE_TEXTURE_2, value);
    value = vec4(0.0);
    Put(VALUE_TEXTURE_3, value);
    Put(VALUE_PRIMARY_FRAGMENT_COLOR, value);
    Put(VALUE_SECONDARY_FRAGMENT_COLOR, value);
    BRANCH if (si_lighting.x != 0) {
        Lighting();
    }
    value = byteround(primary_color);
    Put(VALUE_PRIMARY_COLOR, value);
    value = vec4(0.0);
    Put(VALUE_BUFFER, value);
    Put(VALUE_CONSTANT, value);
    Put(VALUE_PREVIOUS, value);

    vec4 combiner_output = vec4(0.0);
    vec4 next_combiner_buffer = tev_combiner_buffer_color;
    int stages = si_stage_count.x;
    for (int s = 0; s < stages; s++) {
        ivec4 red = si_stages[s].red;
        ivec4 green = si_stages[s].green;
        ivec4 blue = si_stages[s].blue;
        ivec4 alpha = si_stages[s].alpha;
        BRANCH if ((alpha.w & 4) == 0) {
            vec4 color_sign = si_stages[s].color_sign;
            vec4 color_add = si_stages[s].color_add;
            vec4 constant = const_color[blue.w];
            Put(VALUE_CONSTANT, constant);

            // (Only the operands the operation takes: reading one costs more than working with it)
            vec3 c1 = vec3(values[red.x], values[green.x], values[blue.x]) * color_sign.x +
                      vec3(color_add.x);
            vec3 c2 = vec3(0.0);
            vec3 c3 = vec3(0.0);
            BRANCH if (red.w != 0) {
                c2 = vec3(values[red.y], values[green.y], values[blue.y]) * color_sign.y +
                     vec3(color_add.y);
                BRANCH if (red.w == 4 || red.w >= 8) {
                    c3 = vec3(values[red.z], values[green.z], values[blue.z]) * color_sign.z +
                         vec3(color_add.z);
                }
            }
            vec3 color_output =
                byteround(clamp(CombineColor(red.w, c1, c2, c3), vec3(0.0), vec3(1.0)));

            float alpha_output = color_output.r;
            // (The result of the dot product over all four channels is the alpha as well)
            BRANCH if (red.w != 7) {
                vec4 alpha_sign = si_stages[s].alpha_sign;
                vec4 alpha_add = si_stages[s].alpha_add;
                float a1 = values[alpha.x] * alpha_sign.x + alpha_add.x;
                float a2 = values[alpha.y] * alpha_sign.y + alpha_add.y;
                float a3 = values[alpha.z] * alpha_sign.z + alpha_add.z;
                alpha_output = byteround(clamp(CombineAlpha(green.w, a1, a2, a3), 0.0, 1.0));
            }

            combiner_output = vec4(clamp(color_output * color_sign.w, vec3(0.0), vec3(1.0)),
                                   clamp(alpha_output * color_add.w, 0.0, 1.0));
            Put(VALUE_PREVIOUS, combiner_output);
        }

        // The next stage finds in the buffer what the stages before this one left for it
        Put(VALUE_BUFFER, next_combiner_buffer);
        if ((alpha.w & 1) != 0) {
            next_combiner_buffer.rgb = combiner_output.rgb;
        }
        if ((alpha.w & 2) != 0) {
            next_combiner_buffer.a = combiner_output.a;
        }
    }

    int alpha_byte = int(round(combiner_output.a * 255.0));
    int side = alpha_byte < alphatest_ref ? 1 : (alpha_byte == alphatest_ref ? 2 : 4);
    if ((si_frame.x & side) == 0) {
        discard;
    }

    BRANCH if (si_frame.w != 0) {
        float fog_index = (si_frame.w == 2 ? 1.0 - depth : depth) * 128.0;
        float fog_i = clamp(floor(fog_index), 0.0, 127.0);
        float fog_f = fog_index - fog_i;
        vec2 fog_lut_entry = texelFetch(texture_buffer_lut_lf, int(fog_i) + fog_lut_offset).rg;
        float fog_factor = clamp(fma(fog_f, fog_lut_entry.g, fog_lut_entry.r), 0.0, 1.0);
        combiner_output.rgb = mix(fog_color.rgb, combiner_output.rgb, vec3(fog_factor));
    }

#if SHADOW_TARGET
    uint d = uint(clamp(depth, 0.0, 1.0) * 16777215.0);
    uint s = uint(combiner_output.g * 255.0);
    ivec2 image_coord = ivec2(gl_FragCoord.xy);
    uint old = imageLoad(shadow_buffer, image_coord).x;
    uint new1;
    uint old2;
    do {
        old2 = old;
        new1 = UpdateShadow(old, d, s);
    } while ((old = imageAtomicCompSwap(shadow_buffer, image_coord, old, new1)) != old2);
#else
    color = byteround(combiner_output);
#endif
}
