// Licensed under GPLv3 or any later version
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include "video_core/heuristics/sprite_policy.h"
#include "video_core/heuristics/texture_upload_policy.h"

namespace VideoCore {

// One host page per original sheet. Only non-overlapping, fully inferred
// cells may be sampled. A different packing falls back to normal sprite rendering.
class CnnAtlasPolicy {
public:
    struct Thresholds {
        /// Both upstream models produce four phases at twice the source resolution.
        static constexpr unsigned SCALE = 2;
        /// Eight common 512-square RGBA pages at 2x, or two full 1024-square sheets.
        static constexpr unsigned MAX_BYTES = 32 * 1024 * 1024;
        /// Limit handles for games with many small icons, independently of the byte budget.
        static constexpr unsigned PAGES = 16;
        /// Two full software batches per sheet cover alternating menu and portrait states.
        static constexpr unsigned CELLS = 2 * SpritePolicy::Thresholds::MAX_BATCH_VERTICES / 6;
        /// Keep a small history even when all resident pages are in use.
        static constexpr unsigned PROBES = 2 * PAGES;
        /// Two seconds at 60 Hz protect recently drawn sheets against cache thrashing.
        static constexpr unsigned KEEP_FRAMES = 120;
        /// Give a failing optional allocation one second to recover at 60 Hz.
        static constexpr unsigned RETRY_FRAMES = 60;
    };

    static constexpr bool Eligible(bool alpha_only, std::uint64_t upload_tick,
                                   std::uint64_t current_tick) {
        return !alpha_only && upload_tick == current_tick;
    }

    // Track alpha through the common replace/modulate chain. A game can read
    // RGB from a texture but take coverage from a vertex or a different channel.
    template <typename Stage, std::size_t N>
    static constexpr bool UsesCoverage(const std::array<Stage, N>& stages) {
        bool previous = false;
        for (const auto& s : stages) {
            const auto covered = [previous](auto source, auto modifier) {
                return modifier == Stage::AlphaModifier::SourceAlpha &&
                       (source == Stage::Source::Texture0 ||
                        (previous && source == Stage::Source::Previous));
            };
            const bool first = covered(s.alpha_source1, s.alpha_modifier1);
            if (s.color_op == Stage::Operation::Dot3_RGBA)
                previous = false;
            else if (s.alpha_op == Stage::Operation::Replace)
                previous = first;
            else
                previous = s.alpha_op == Stage::Operation::Modulate &&
                           (first || covered(s.alpha_source2, s.alpha_modifier2));
        }
        return previous;
    }

    struct Key {
        std::uint64_t hash;
        unsigned width, height, format, mode;
        bool straight_alpha{};
        bool operator==(const Key&) const = default;
        unsigned Bytes() const {
            return width * height * Thresholds::SCALE * Thresholds::SCALE * 4;
        }
    };
    struct Cell {
        unsigned left, bottom, right, top; // exclusive upper bounds
        bool operator==(const Cell&) const = default;
        constexpr unsigned UploadBytes() const {
            return (right - left) * (top - bottom) * Thresholds::SCALE * Thresholds::SCALE * 4;
        }
        bool Overlaps(const Cell& c) const {
            return left < c.right && right > c.left && bottom < c.top && top > c.bottom;
        }
    };
    struct Batch {
        std::array<Cell, SpritePolicy::Thresholds::MAX_BATCH_VERTICES / 6> cells;
        unsigned size{};
        auto View() const {
            return std::span{cells}.first(size);
        }
    };
    enum class Action { Skip, Generate, Bind };
    using T = Thresholds;
    struct Request {
        Action action{};
        unsigned slot{};
        Batch missing;
    };

    Request Lookup(Key key, std::span<const Cell> cells, std::uint64_t frame, bool busy) {
        if (!key.hash || cells.empty() || cells.size() > Batch{}.cells.size() ||
            key.width > SpritePolicy::Thresholds::MAX_ATLAS_SIDE ||
            key.height > SpritePolicy::Thresholds::MAX_ATLAS_SIDE)
            return {};
        const auto found = std::find_if(pages.begin(), pages.end(),
                                        [&](auto& page) { return page.key == key; });
        const bool resident = found != pages.end();
        if (!resident && (busy || frame < retry || !SeenAgain(key, frame)))
            return {};
        const auto candidate = resident ? found : std::min_element(
            pages.begin(), pages.end(), [](auto& a, auto& b) {
                if (!a.key.hash || !b.key.hash)
                    return !a.key.hash && b.key.hash;
                return a.last < b.last;
            });
        if (resident)
            candidate->last = frame;
        else if ((candidate->key.hash && frame - candidate->last < T::KEEP_FRAMES) ||
                 bytes - candidate->key.Bytes() + key.Bytes() > T::MAX_BYTES)
            return {};

        Request request{Action::Bind, static_cast<unsigned>(candidate - pages.begin()), {}};
        const auto ready = std::span{candidate->cells}.first(resident ? candidate->count : 0);
        for (const auto& c : cells) {
            if (c.left >= c.right || c.bottom >= c.top || c.right > key.width || c.top > key.height)
                return {};
            if (std::find(ready.begin(), ready.end(), c) != ready.end())
                continue;
            if (busy || frame < retry)
                return {};
            auto missing = request.missing.View();
            if (std::find(missing.begin(), missing.end(), c) != missing.end())
                continue;
            const auto overlaps = [&](const Cell& v) { return v.Overlaps(c); };
            if (ready.size() + missing.size() >= T::CELLS ||
                std::any_of(ready.begin(), ready.end(), overlaps) ||
                std::any_of(missing.begin(), missing.end(), overlaps))
                return {};
            request.missing.cells[request.missing.size++] = c;
            request.action = Action::Generate;
        }
        // Validate the entire draw before taking a prefix. The next lookup
        // skips committed cells. A draw binds only when all its cells are ready.
        unsigned upload_bytes = 0;
        for (unsigned i = 0; i < request.missing.size; ++i) {
            const unsigned next = request.missing.cells[i].UploadBytes();
            if (!TextureUploadPolicy::Fits(upload_bytes, next)) {
                request.missing.size = i;
                break;
            }
            upload_bytes += next;
        }
        return request;
    }

    // Called only after every cell in this batch has been uploaded.
    void Commit(Key key, const Request& request, std::uint64_t frame) {
        auto& page = pages[request.slot];
        if (page.key != key) {
            bytes -= page.key.Bytes();
            bytes += key.Bytes();
            page.key = key;
            page.count = 0;
        }
        page.last = frame;
        for (auto c : request.missing.View())
            page.cells[page.count++] = c;
    }
    bool Matches(unsigned slot, Key key) const {
        return pages[slot].key == key;
    }
    // Prune cold pages even if the next sheet is too large for the remaining bytes.
    template <typename Release>
    void Expire(std::uint64_t frame, Release release) {
        for (unsigned i = 0; i < pages.size(); ++i) {
            auto& page = pages[i];
            if (page.key.hash && frame - page.last >= T::KEEP_FRAMES) {
                bytes -= page.key.Bytes();
                page = {};
                release(i);
            }
        }
    }
    void Defer(std::uint64_t frame) {
        retry = frame + T::RETRY_FRAMES;
    }
    void Reset() {
        for (auto& page : pages)
            page = {};
        probes = {};
        bytes = 0;
        retry = 0;
    }

private:
    // Do not enqueue a newly observed sheet on its first frame. Animated
    // surfaces with different contents on every upload should stay cheap.
    bool SeenAgain(Key key, std::uint64_t frame) {
        auto* oldest = &probes.front();
        for (auto& probe : probes) {
            if (probe.key == key) {
                if (frame - probe.last >= T::KEEP_FRAMES)
                    probe.last = frame;
                return frame > probe.last;
            }
            if (!probe.key.hash || probe.last < oldest->last)
                oldest = &probe;
        }
        *oldest = {key, frame};
        return false;
    }
    struct Probe {
        Key key{};
        std::uint64_t last{};
    };
    struct Page : Probe {
        std::array<Cell, T::CELLS> cells{};
        unsigned count{};
    };
    std::array<Page, T::PAGES> pages{};
    std::array<Probe, T::PROBES> probes{};
    unsigned bytes{};
    std::uint64_t retry{};
};
} // namespace VideoCore
