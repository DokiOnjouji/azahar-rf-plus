// Licensed under GPLv3 or any later version
#pragma once

#include <cstdint>

namespace VideoCore {

// Budget only optional work. Required guest uploads must never be deferred.
// The first item may exceed the limit, so an indivisible texture cannot starve.
class TextureUploadPolicy {
public:
    struct Thresholds {
        /// Two 1024-square RGBA8 maps fit in one slice. This also covers all
        /// cells of a common 512-square 2x sprite sheet with room to spare.
        static constexpr std::uint64_t BYTES_PER_SLICE = 8 * 1024 * 1024;
        /// Count each mip against the original per-frame upload limit.
        static constexpr unsigned PACK_CALLBACKS = 8;
        /// Bound queued metadata to 128 full slices of single-level requests.
        static constexpr unsigned MAX_PENDING_SURFACES = PACK_CALLBACKS * 128;
    };

    static constexpr bool Fits(std::uint64_t used, std::uint64_t bytes) {
        return used == 0 || (used < Thresholds::BYTES_PER_SLICE &&
                             bytes <= Thresholds::BYTES_PER_SLICE - used);
    }

    constexpr bool CanSubmit(std::uint64_t bytes, unsigned levels = 1) const {
        return levels <= Thresholds::PACK_CALLBACKS - attempts && Fits(uploaded, bytes);
    }

    constexpr void Complete(std::uint64_t bytes, bool submitted, unsigned levels = 1) {
        attempts += levels;
        if (submitted)
            uploaded += bytes;
    }

    constexpr void Reset() {
        *this = {};
    }

private:
    std::uint64_t uploaded{};
    unsigned attempts{};
};

} // namespace VideoCore
