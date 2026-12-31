// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace VideoCore::Cnn {

enum class Model { ACNet, CuNNy };

/// Reconstruct a single sprite at 2x. Both buffers contain RGBA8 in row-major order.
/// Keep RGB independent when the combiner does not use A as straight coverage.
/// Neighbours are clamped to the supplied cell at every convolution, including hidden layers.
std::vector<std::uint8_t> Upscale(Model model, std::span<const std::uint8_t> rgba, unsigned width,
                                  unsigned height, bool straight_alpha = true);

} // namespace VideoCore::Cnn
