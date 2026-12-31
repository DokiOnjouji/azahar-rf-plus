// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <limits>
#include "gp_cnn.h"

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace VideoCore::Cnn {
namespace {

#include "gp_cnn_weights.inc"

using Byte = std::uint8_t;

// A 3x3 layer consumes three rows. Replicate the first and last texels of
// each row so no convolution fetch can escape into an adjacent sprite.
struct Rows {
    std::vector<float> samples;
    unsigned pitch;

    Rows(unsigned width, unsigned channels)
        : samples((width + 2) * channels * 3), pitch((width + 2) * channels) {}

    float* operator[](unsigned y) {
        return samples.data() + (y % 3) * pitch;
    }

    void Pad(unsigned row, unsigned channels) {
        float* start = (*this)[row];
        std::copy_n(start + channels, channels, start);
        std::copy_n(start + pitch - 2 * channels, channels, start + pitch - channels);
    }
};

template <unsigned In, unsigned Out, bool Final = false>
void Convolve(Rows& src, Rows& dst, unsigned y, unsigned width, unsigned height,
              const float (&bias)[Out], const float (&kernel)[9 * In * Out],
              const float* slope = nullptr) {
    const float* rows[]{src[y == 0 ? 0 : y - 1], src[y], src[std::min(y + 1, height - 1)]};
    float* out = dst[y] + Out;
    for (unsigned x = 0; x < width; ++x, out += Out) {
        const float* w = kernel;
#if defined(__aarch64__) && defined(__ARM_NEON)
        float32x4_t sum[Out / 4];
        for (unsigned j = 0; j < Out / 4; ++j)
            sum[j] = vld1q_f32(bias + 4 * j);
        for (const float* row : rows) {
            const float* in = row + x * In;
            for (unsigned k = 0; k < 3 * In; ++k, w += Out) {
                for (unsigned j = 0; j < Out / 4; ++j)
                    sum[j] = vfmaq_n_f32(sum[j], vld1q_f32(w + 4 * j), in[k]);
            }
        }
        for (unsigned j = 0; j < Out / 4; ++j) {
            auto value = sum[j];
            if constexpr (!Final) {
                const auto zero = vdupq_n_f32(0.f);
                const auto pos = vmaxq_f32(value, zero);
                value = slope ? vfmaq_f32(pos, vminq_f32(value, zero), vld1q_f32(slope + 4 * j))
                              : vminq_f32(pos, vdupq_n_f32(1.f));
            }
            vst1q_f32(out + 4 * j, value);
        }
#else
        float sum[Out];
        std::copy_n(bias, Out, sum);
        for (const float* row : rows) {
            const float* in = row + x * In;
            for (unsigned k = 0; k < 3 * In; ++k, w += Out) {
                for (unsigned j = 0; j < Out; ++j)
                    sum[j] += w[j] * in[k];
            }
        }
        for (unsigned j = 0; j < Out; ++j) {
            const float v = sum[j];
            if constexpr (Final)
                out[j] = v;
            else
                out[j] = slope ? (v < 0.f ? slope[j] * v : v) : std::clamp(v, 0.f, 1.f);
        }
#endif
    }
    if constexpr (!Final)
        dst.Pad(y, Out);
}

// Keep one three-row ring per stage. Each stage trails its input by one
// scanline. The final steps flush the bottom border without extra image buffers.
template <typename Read, typename Write>
void Infer(Model model, unsigned width, unsigned height, Read read, Write write) {
    const bool ac = model == Model::ACNet;
    const unsigned depth = ac ? 6 : 4;
    Rows src(width, 1), a(width, 8), b(width, 8), c(width, ac ? 8 : 4);
    Rows d(width, ac ? 8 : 0), e(width, ac ? 8 : 0), dst(width, 4);
    for (unsigned step = 0; step < height + depth; ++step) {
        if (step < height) {
            float* p = src[step] + 1;
            for (unsigned x = 0; x < width; ++x)
                p[x] = read(x, step);
            src.Pad(step, 1);
        }
        // Unsigned underflow skips stages that have not yet received a row.
        if (ac) {
            if (step - 1 < height)
                Convolve<1, 8>(src, a, step - 1, width, height, ACNet0Bias, ACNet0Kernel,
                               ACNet0Slope);
            if (step - 2 < height)
                Convolve<8, 8>(a, b, step - 2, width, height, ACNet1Bias, ACNet1Kernel,
                               ACNet1Slope);
            if (step - 3 < height)
                Convolve<8, 8>(b, c, step - 3, width, height, ACNet2Bias, ACNet2Kernel,
                               ACNet2Slope);
            if (step - 4 < height)
                Convolve<8, 8>(c, d, step - 4, width, height, ACNet3Bias, ACNet3Kernel,
                               ACNet3Slope);
            if (step - 5 < height)
                Convolve<8, 8>(d, e, step - 5, width, height, ACNet4Bias, ACNet4Kernel,
                               ACNet4Slope);
            if (step >= 6)
                Convolve<8, 4, true>(e, dst, step - 6, width, height, ACNet5Bias, ACNet5Kernel);
        } else {
            if (step - 1 < height)
                Convolve<1, 8>(src, a, step - 1, width, height, CuNNy0Bias, CuNNy0Kernel);
            if (step - 2 < height)
                Convolve<8, 8>(a, b, step - 2, width, height, CuNNy1Bias, CuNNy1Kernel);
            if (step - 3 < height)
                Convolve<8, 4>(b, c, step - 3, width, height, CuNNy2Bias, CuNNy2Kernel);
            if (step >= 4)
                Convolve<4, 4, true>(c, dst, step - 4, width, height, CuNNy3Bias, CuNNy3Kernel);
        }
        if (step >= depth) {
            const unsigned y = step - depth;
            write(y, dst[y] + 4);
        }
    }
}

float Luma(const Byte* p) {
    return 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2];
}

Byte Round(float value) {
    return static_cast<Byte>(std::clamp(value + 0.5f, 0.f, 255.f));
}

} // namespace

std::vector<Byte> Upscale(Model model, std::span<const Byte> rgba, unsigned width,
                          unsigned height, bool straight_alpha) {
    if (!width || !height || width > std::numeric_limits<unsigned>::max() / 16 / height ||
        rgba.size() != width * height * 4)
        return {};
    // Ignore hidden RGB only if texture alpha actually controls the blend.
    const Byte* color = nullptr;
    bool varied_alpha = false, varied_color = false;
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        const Byte* p = &rgba[i];
        varied_alpha |= p[3] != rgba[3];
        if ((!straight_alpha || p[3]) && !varied_color) {
            if (!color)
                color = p;
            varied_color = !std::equal(p, p + 3, color);
        }
        if (varied_color && varied_alpha)
            break;
    }
    std::vector<Byte> result(rgba.size() * 4);
    if (!color)
        return result;
    auto at = [&](unsigned x, unsigned y) { return &rgba[4 * (y * width + x)]; };
    // Run coverage separately for visual-novel portraits and text masks. Only
    // varying planes use inference. Both models shuffle phases as 2 * y + x.
    auto render = [&](bool alpha) {
        auto read = [&](unsigned x, unsigned y) {
            const Byte* p = at(x, y);
            return (alpha ? p[3] : (!straight_alpha || p[3]) ? Luma(p) : 0.f) / 255.f;
        };
        auto write = [&](unsigned y, const float* residual) {
            for (unsigned x = 0; x < width; ++x) {
                const Byte* p = at(x, y);
                for (unsigned phase = 0; phase < 4; ++phase) {
                    const unsigned dx = phase % 2, dy = phase / 2;
                    const unsigned nx = dx ? std::min(width - 1, x + 1) : x ? x - 1 : 0;
                    const unsigned ny = dy ? std::min(height - 1, y + 1) : y ? y - 1 : 0;
                    const Byte *q = at(nx, y), *r = at(x, ny), *s = at(nx, ny);
                    Byte* out = &result[4 * ((2 * y + dy) * 2 * width + 2 * x + dx)];
                    const float change = residual ? residual[4 * x + phase] * 255.f : 0.f;
                    // At 2x the bilinear weights are 9:3:3:1. Normalize RGB by
                    // coverage so arbitrary transparent texels cannot add a fringe.
                    const float total = 9.f * p[3] + 3 * q[3] + 3 * r[3] + s[3];
                    const Byte low = std::min({p[3], q[3], r[3], s[3]});
                    if (alpha) {
                        const Byte high = std::max({p[3], q[3], r[3], s[3]});
                        const float base = model == Model::ACNet ? p[3] : total / 16.f;
                        out[3] = std::clamp(Round(base + change), low, high);
                        continue;
                    }
                    if (!varied_alpha)
                        out[3] = p[3];
                    if (!varied_color || (straight_alpha && total == 0.f)) {
                        std::copy_n(color, 3, out);
                        continue;
                    }
                    std::array<float, 3> rgb;
                    for (unsigned k = 0; k < 3; ++k) {
                        rgb[k] = straight_alpha
                            ? (9.f * p[k] * p[3] + 3 * q[k] * q[3] + 3 * r[k] * r[3] +
                               s[k] * s[3]) / total
                            : (9.f * p[k] + 3 * q[k] + 3 * r[k] + s[k]) / 16.f;
                    }
                    const float lum = 0.299f * rgb[0] + 0.587f * rgb[1] + 0.114f * rgb[2];
                    const float base = model == Model::ACNet ? Luma(p) : lum;
                    // The coverage network owns the silhouette. Fade the luma
                    // correction at transparent boundaries instead of darkening them.
                    const float shift = (base + change - lum) * (straight_alpha ? low / 255.f : 1.f);
                    for (unsigned k = 0; k < 3; ++k) {
                        const auto value = Round(rgb[k] + shift);
                        // Do not extend premultiplied colour into a transparent margin.
                        out[k] = !straight_alpha && low < 255
                                     ? std::clamp(value, std::min({p[k], q[k], r[k], s[k]}),
                                                  std::max({p[k], q[k], r[k], s[k]}))
                                     : value;
                    }
                }
            }
        };
        if (alpha || varied_color)
            Infer(model, width, height, read, write);
        else
            for (unsigned y = 0; y < height; ++y)
                write(y, nullptr);
    };
    if (varied_alpha)
        render(true);
    render(false);
    return result;
}

} // namespace VideoCore::Cnn
