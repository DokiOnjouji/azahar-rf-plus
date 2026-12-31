// SPDX-License-Identifier: LGPL-3.0-or-later
// RAVU-Lite R2, Copyright (c) 2017 Bin Jin.
// https://github.com/bjin/mpv-prescalers/blob/b3f0a59d68f33b7162051ea5970a5169558f0ea2/ravu-lite-r2.hook
// GP adaptation: bound each tap to the sprite, classify visible intensity,
// and apply the same four-phase kernel to RGBA. No intermediate frame.
// See misc/licenses/ravu-lite-lgpl.txt and LICENSE.txt.
#pragma once

namespace VideoCore::RavuLite {

inline constexpr char Lookup[] = R"ravu(
ivec2 lo = ivec2(cell.xy), hi = ivec2(cell.zw);
ivec2 src = ivec2(floor(p + 0.5));
vec2 subpixel = p - vec2(src);
vec2 footprint = fwidth(p);
vec4 s0 = texelFetch(tex0, clamp(src + ivec2(-1, -1), lo, hi), 0);
vec4 s1 = texelFetch(tex0, clamp(src + ivec2(-1, 0), lo, hi), 0);
vec4 s2 = texelFetch(tex0, clamp(src + ivec2(-1, 1), lo, hi), 0);
vec4 s3 = texelFetch(tex0, clamp(src + ivec2(0, -1), lo, hi), 0);
vec4 s4 = texelFetch(tex0, clamp(src + ivec2(0, 0), lo, hi), 0);
vec4 s5 = texelFetch(tex0, clamp(src + ivec2(0, 1), lo, hi), 0);
vec4 s6 = texelFetch(tex0, clamp(src + ivec2(1, -1), lo, hi), 0);
vec4 s7 = texelFetch(tex0, clamp(src + ivec2(1, 0), lo, hi), 0);
vec4 s8 = texelFetch(tex0, clamp(src + ivec2(1, 1), lo, hi), 0);
const vec3 luma = vec3(0.299, 0.587, 0.114);
float luma0 = dot(s0.rgb, luma) * s0.a;
float luma1 = dot(s1.rgb, luma) * s1.a;
float luma2 = dot(s2.rgb, luma) * s2.a;
float luma3 = dot(s3.rgb, luma) * s3.a;
float luma4 = dot(s4.rgb, luma) * s4.a;
float luma5 = dot(s5.rgb, luma) * s5.a;
float luma6 = dot(s6.rgb, luma) * s6.a;
float luma7 = dot(s7.rgb, luma) * s7.a;
float luma8 = dot(s8.rgb, luma) * s8.a;
vec3 abd = vec3(0.0);
float gx, gy;
gx = (luma3-luma0);
gy = (luma1-luma0);
abd += vec3(gx * gx, gx * gy, gy * gy) * 0.1018680644198163;
gx = (luma4-luma1);
gy = (luma2-luma0)/2.0;
abd += vec3(gx * gx, gx * gy, gy * gy) * 0.11543163961422666;
gx = (luma5-luma2);
gy = (luma2-luma1);
abd += vec3(gx * gx, gx * gy, gy * gy) * 0.1018680644198163;
gx = (luma6-luma0)/2.0;
gy = (luma4-luma3);
abd += vec3(gx * gx, gx * gy, gy * gy) * 0.11543163961422666;
gx = (luma7-luma1)/2.0;
gy = (luma5-luma3)/2.0;
abd += vec3(gx * gx, gx * gy, gy * gy) * 0.13080118386382833;
gx = (luma8-luma2)/2.0;
gy = (luma5-luma4);
abd += vec3(gx * gx, gx * gy, gy * gy) * 0.11543163961422666;
gx = (luma6-luma3);
gy = (luma7-luma6);
abd += vec3(gx * gx, gx * gy, gy * gy) * 0.1018680644198163;
gx = (luma7-luma4);
gy = (luma8-luma6)/2.0;
abd += vec3(gx * gx, gx * gy, gy * gy) * 0.11543163961422666;
gx = (luma8-luma5);
gy = (luma8-luma7);
abd += vec3(gx * gx, gx * gy, gy * gy) * 0.1018680644198163;
float a = abd.x, b = abd.y, d = abd.z;
float T = a + d, D = a * d - b * b;
float delta = sqrt(max(T * T / 4.0 - D, 0.0));
float L1 = T / 2.0 + delta, L2 = T / 2.0 - delta;
float sqrtL1 = sqrt(L1), sqrtL2 = sqrt(max(L2, 0.0));
const float pi = 3.141592653589793;
const float eps = 1.192092896e-7;
float theta = abs(b) < eps ? 0.0 : mod(atan(L1 - a, b) + pi, pi);
float mu = (sqrtL1 - sqrtL2) / max(sqrtL1 + sqrtL2, eps);
int angle = clamp(int(theta * 24.0 / pi), 0, 23);
int strength = int(sqrtL1 >= 0.004) + int(sqrtL1 >= 0.016) + int(sqrtL1 >= 0.05);
int coherence = int(mu >= 0.25) + int(mu >= 0.5);
int idx = ((angle * 4 + strength) * 3 + coherence) * 5;
// At 2x, the phase is one-hot in the upstream order (x * 2 + y).
vec2 q = clamp(2.0 * subpixel + 0.5, 0.0, 1.0);
vec4 phase = vec4(1.0 - q.x, 1.0 - q.x, q.x, q.x) * vec4(1.0 - q.y, q.y, 1.0 - q.y, q.y);
vec4 w = texelFetch(texture_buffer_lut_rgba, idx);
vec4 result = s0 * dot(w, phase) + s8 * dot(w.wzyx, phase);
w = texelFetch(texture_buffer_lut_rgba, idx + 1);
result += s1 * dot(w, phase) + s7 * dot(w.wzyx, phase);
w = texelFetch(texture_buffer_lut_rgba, idx + 2);
result += s2 * dot(w, phase) + s6 * dot(w.wzyx, phase);
w = texelFetch(texture_buffer_lut_rgba, idx + 3);
result += s3 * dot(w, phase) + s5 * dot(w.wzyx, phase);
result += s4 * dot(texelFetch(texture_buffer_lut_rgba, idx + 4), phase);
// Negative lobes must not create a fringe beyond the local colour range.
vec4 low = min(min(min(s0, s1), min(s2, s3)), min(min(s5, s6), min(s7, s8)));
vec4 high = max(max(max(s0, s1), max(s2, s3)), max(max(s5, s6), max(s7, s8)));
float zoom = 1.0 - smoothstep(0.5, 1.0, max(footprint.x, footprint.y));
return mix(s4, clamp(result, min(low, s4), max(high, s4)), zoom);
)ravu";

} // namespace VideoCore::RavuLite
