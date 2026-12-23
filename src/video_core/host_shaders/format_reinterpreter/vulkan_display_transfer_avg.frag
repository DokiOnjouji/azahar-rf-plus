// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#version 450 core

// PICA200 GX_DisplayTransfer truncating 2x1 / 1x2 / 2x2 box-filter downsample and
// truncating narrow-format conversion (RGBA8/RGB8 -> RGBA8/RGB565/RGB5A1/RGBA4).
// On real PICA200 hardware, each source texel is truncated to the destination format's
// channel bit width before the box-filter average.
// Push constant `mode_bits` encodes bitmask:
//   bit 0: average 2x along X
//   bit 1: average 2x along Y
//   bits 2..3: destination bit truncation (0=8888, 1=565, 2=5551, 3=4444)

layout(push_constant) uniform PushConstants {
    vec2 tex_scale;
    vec2 tex_offset;
    float mode_bits;
};

layout(binding = 0) uniform sampler2D color_tex;
layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 frag_color;

ivec4 fetch_truncated(ivec2 coord, ivec2 max_coord, int dst_fmt) {
    ivec4 s = ivec4(texelFetch(color_tex, clamp(coord, ivec2(0), max_coord), 0) * 255.0 + 0.5);
    if (dst_fmt == 1) {
        return ivec4(s.r >> 3, s.g >> 2, s.b >> 3, 1);
    } else if (dst_fmt == 2) {
        return ivec4(s.rgb >> 3, s.a >> 7);
    } else if (dst_fmt == 3) {
        return s >> 4;
    }
    return s;
}

void main() {
    int mode = int(mode_bits + 0.5);
    bool avg_x = (mode & 1) != 0;
    bool avg_y = (mode & 2) != 0;
    int dst_fmt = (mode >> 2) & 3;

    ivec2 max_coord = textureSize(color_tex, 0) - ivec2(1);
    vec2 base_f = texcoord - vec2(avg_x ? 0.5 : 0.0, avg_y ? 0.5 : 0.0);
    ivec2 base = ivec2(floor(base_f));

    ivec4 s00 = fetch_truncated(base, max_coord, dst_fmt);
    ivec4 out_val = s00;
    if (avg_x && avg_y) {
        ivec4 s10 = fetch_truncated(base + ivec2(1, 0), max_coord, dst_fmt);
        ivec4 s01 = fetch_truncated(base + ivec2(0, 1), max_coord, dst_fmt);
        ivec4 s11 = fetch_truncated(base + ivec2(1, 1), max_coord, dst_fmt);
        out_val = (s00 + s10 + s01 + s11) >> 2;
    } else if (avg_x) {
        ivec4 s10 = fetch_truncated(base + ivec2(1, 0), max_coord, dst_fmt);
        out_val = (s00 + s10) >> 1;
    } else if (avg_y) {
        ivec4 s01 = fetch_truncated(base + ivec2(0, 1), max_coord, dst_fmt);
        out_val = (s00 + s01) >> 1;
    }

    if (dst_fmt == 1) {
        frag_color = vec4(float(out_val.r) / 31.0, float(out_val.g) / 63.0,
                          float(out_val.b) / 31.0, 1.0);
    } else if (dst_fmt == 2) {
        frag_color = vec4(vec3(out_val.rgb) / 31.0, float(out_val.a));
    } else if (dst_fmt == 3) {
        frag_color = vec4(out_val) / 15.0;
    } else {
        frag_color = vec4(out_val) / 255.0;
    }
}
