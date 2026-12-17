// Licensed under GPLv3 or any later version
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace VideoCore {

// Decode metadata only. Never follow a guest pointer or infer a Unicode value from pixels.
class FontAtlasPolicy {
    using Bytes = std::span<const std::uint8_t>;
    using Word = std::uint32_t;

public:
    struct Thresholds {
        /// One short idle slice per VBlank. Never spin waiting for guest memory.
        static constexpr Word SLICE = 2 * 1024 * 1024;
        /// Limit table decoding per idle slice, including duplicate or invalid headers.
        static constexpr Word MAX_HEADERS = 16;
        /// One packed record contains the Unicode scalar, page, packed XY and metrics.
        static constexpr Word RECORD = 16;
        /// Bound a packed table to a single BMP repertoire and a few font sizes.
        static constexpr Word MAX_GLYPHS = 32768;
        /// Covers the 96-sheet bundled shared font with room for another font.
        static constexpr Word MAX_PAGES = 128;
        /// A 1024-square GS5 atlas expanded 4x occupies 16 MiB as an R8 mask.
        static constexpr Word MAX_SIDE = 1024;
        /// Same lower limit as the existing HD pure-alpha draw classification.
        static constexpr Word MIN_SIDE = 256;
        /// Covers ordinary dialogue glyphs, excluding tiny marks and large sprites.
        static constexpr Word MIN_CELL = 10;
        /// Limits temporary Android glyph rasterization to 128 pixels per side.
        static constexpr Word MAX_CELL = 32;
        /// Matches the verified 4x offline atlas prototype.
        static constexpr Word SCALE = 4;
        /// Each Android bitmap is at most 4 MiB, including padding to full tile rows.
        static constexpr Word BATCH_BYTES = 4 * 1024 * 1024;
        /// Kotlin returns 32 glyphs per row of a compact mask.
        static constexpr Word COLUMNS = 32;
        /// Avoid hashing arbitrarily large standard fonts within one emulation slice.
        static constexpr Word STANDARD_BYTES = 8 * 1024 * 1024;
        /// Four dialogue sheets plus one separate Latin/kana sheet in mixed-script scenes.
        static constexpr Word MAX_IMAGES = 5;
        /// Keep the original four full-sized R8 masks budget (64 MiB at 4x scale).
        static constexpr Word MAX_TEXELS = 4 * MAX_SIDE * MAX_SIDE;
        /// Keep the current working set when another page is drawn every frame.
        static constexpr Word KEEP_FRAMES = 2;
        /// During discovery only, allow one decoder wait per eight busy VBlanks.
        static constexpr Word BUSY_INTERVAL = 8;
        /// Cache negative matches too, so unrelated HUD masks are not tested on every draw.
        static constexpr Word MAX_RESULTS = 64;
        /// Compare across a page, including the start and end of the populated region.
        static constexpr Word SAMPLES = 32;
        /// Require a large majority to fit better than a different character on the same page.
        static constexpr Word MIN_WINS = 26;
        /// Guard against blank sheets, simple borders and repeated icons.
        static constexpr double MIN_CORRELATION = 0.38;
        /// An absolute margin over mismatched glyphs rejects shared cell patterns.
        static constexpr double MIN_MARGIN = 0.10;
        /// One native dialogue em for comparing differently sized proportional cells.
        static constexpr Word PROBE_SIDE = 16;
        /// Use the same native ink cutoff for fitting bearings and counting separated dots.
        static constexpr Word INK_THRESHOLD = 48;
        /// Allow for one native texel of font bearing variation.
        static constexpr int SHIFT = 1;
        /// Stop repeatedly verifying unrelated, changing HUD masks after this many misses.
        static constexpr Word MAX_FAILURES = 96;
        /// Five seconds at 60 Hz before retrying discovery or a resource failure.
        static constexpr Word RETRY_FRAMES = 300;
        /// Back off to one scan per minute at 60 Hz when metadata stays unchanged.
        static constexpr Word MAX_RETRY_FRAMES = 3600;
    };
    using T = Thresholds;
    struct Cell {
        Word code, x, y, w, h;
        bool operator==(const Cell&) const = default;
    };
    struct Page {
        // Exact dimensions for hashed sheets, minimum verified extent for packed pages.
        Word width{}, height{}, bits{};
        std::uint64_t hash{};
        std::vector<Cell> cells;
        // Fit punctuation and proportional glyphs to the original ink rectangle.
        std::vector<Cell> marks{};
        // A packed sheet without enough Han must prove its own mapping, even
        // when another sheet in the same table already matched.
        std::vector<Cell> anchors{};
        // Exact punctuation aliases have no unique code. Keep only their geometry.
        std::vector<Cell> contours{};

        std::span<const Cell> Samples() const {
            return anchors.empty() ? std::span{cells} : std::span{anchors};
        }
        bool operator==(const Page&) const = default;
    };
    struct Key {
        std::uint64_t hash{};
        Word width{}, height{}, bits{};
        bool operator==(const Key&) const = default;

        Word Texels() const {
            return width * height;
        }

        bool Matches(const Page& page) const {
            if (page.hash)
                return page.hash == hash && page.width == width && page.height == height &&
                       page.bits == bits;
            return width >= page.width && height >= page.height;
        }
    };

    // Called on the emulation thread once per safe VBlank, after normal waits.
    class Schedule {
    public:
        bool Due(bool requested, bool busy, bool refresh = false) {
            // Give first discovery priority. With an active decoder a
            // background recheck can wait for a larger gap between drains.
            const auto interval = T::BUSY_INTERVAL * (refresh ? 4 : 1);
            if (requested && busy && ++skipped < interval)
                return false;
            skipped = 0;
            return requested;
        }
        void Reset() {
            skipped = 0;
        }

    private:
        Word skipped{};
    };

    // Resident images are keyed by surface contents. Retry misses whenever the
    // discovered metadata changes, including a replacement with the same page count.
    class Cache {
        struct Record {
            Key key;
            std::size_t revision{};
            std::uint64_t used{};
        };
        std::array<Record, T::MAX_IMAGES> hits{};
        std::array<std::uint64_t, T::MAX_IMAGES> frames{};
        std::array<Record, T::MAX_RESULTS> misses{};
        std::uint64_t clock{};
        std::optional<std::uint64_t> last_lookup;
        std::uint64_t draw_frame{};

        template <typename Records>
        std::size_t Remember(Records& records, Key key, std::size_t revision) {
            auto slot =
                std::min_element(records.begin(), records.end(),
                                 [](const auto& a, const auto& b) { return a.used < b.used; });
            *slot = {key, revision, ++clock};
            return static_cast<std::size_t>(slot - records.begin());
        }

    public:
        std::optional<std::size_t> Find(Key key, std::size_t revision,
                                        std::uint64_t frame = 0) {
            // TickFrame also runs when the game produces no draw (e.g. 30 fps at
            // 60 Hz). Only age the working set when a font lookup actually occurs.
            if (last_lookup != frame) {
                last_lookup = frame;
                ++draw_frame;
            }
            for (std::size_t i = 0; i < hits.size(); ++i) {
                if (hits[i].used && hits[i].key == key) {
                    frames[i] = draw_frame;
                    hits[i].used = ++clock;
                    return i;
                }
            }
            for (auto& r : misses) {
                if (r.used && r.key == key && r.revision == revision) {
                    r.used = ++clock;
                    return T::MAX_IMAGES;
                }
            }
            return std::nullopt;
        }
        bool Resident(std::size_t slot) const {
            return slot < hits.size() && hits[slot].used != 0;
        }
        bool CanAdmit(Key key) const {
            Word protected_texels = key.Texels();
            std::size_t active{};
            for (std::size_t i = 0; i < hits.size(); ++i) {
                if (hits[i].used && draw_frame - frames[i] < T::KEEP_FRAMES) {
                    ++active;
                    protected_texels += hits[i].key.Texels();
                }
            }
            return active < hits.size() && protected_texels <= T::MAX_TEXELS;
        }
        // Poll checks CanAdmit again after verification. The LRU order also
        // orders draw frames, so any extra victims are outside the active set.
        std::size_t Save(Key key) {
            const auto i = Remember(hits, key, 0);
            frames[i] = draw_frame;
            Word total{};
            for (const auto& hit : hits)
                if (hit.used)
                    total += hit.key.Texels();
            while (total > T::MAX_TEXELS) {
                auto* oldest = &hits[i];
                for (auto& hit : hits)
                    if (hit.used && hit.used < oldest->used)
                        oldest = &hit;
                total -= oldest->key.Texels();
                *oldest = {};
            }
            return i;
        }
        // Compare only candidates for each resident mask, once per changed scan.
        // The next Poll on the GPU thread retires invalidated images.
        void Revalidate(const std::vector<Page>& old_pages, const std::vector<Page>& next) {
            for (std::size_t i = 0; i < hits.size(); ++i) {
                if (!hits[i].used)
                    continue;
                const auto matches = [&](const Page& p) { return hits[i].key.Matches(p); };
                auto a = old_pages.begin();
                auto b = next.begin();
                for (;;) {
                    a = std::find_if(a, old_pages.end(), matches);
                    b = std::find_if(b, next.end(), matches);
                    if (a == old_pages.end() && b == next.end())
                        break;
                    if (a == old_pages.end() || b == next.end() || *a != *b) {
                        hits[i] = {};
                        break;
                    }
                    ++a;
                    ++b;
                }
            }
        }
        void Reject(Key key, std::size_t revision) {
            Remember(misses, key, revision);
        }
        void Reset() {
            *this = {};
        }
    };

    using Hash = std::uint64_t (*)(Bytes);

    // The existing UI shader policy stays strict. This predicate authorizes only
    // a metadata and pixel check. An unverified draw keeps its original sampler.
    template <typename Draw>
    static bool MayProbe(Word mode, const Draw& draw, bool repeat, bool depth_overlay) {
        return mode == 7 && draw.single_plain_texture && draw.original && draw.alpha_only &&
               draw.alpha_mask && draw.source_over && (draw.clamped || repeat) &&
               (draw.flat || (repeat && depth_overlay)) && draw.scale_x_eighths >= 16 &&
               draw.scale_y_eighths >= 16 && Eligible(draw.width, draw.height);
    }
    static Word BatchSize(Word w, Word h) {
        if (!SizeOK(w, h))
            return 0;
        return T::BATCH_BYTES / (w * h * T::SCALE * T::SCALE * T::COLUMNS) * T::COLUMNS;
    }
    static bool Eligible(Word width, Word height) {
        return width >= T::MIN_SIDE && width <= T::MAX_SIDE && height >= T::MIN_SIDE &&
               height <= T::MAX_SIDE && !(width % 8) && !(height % 8);
    }
    void Reset() {
        pages.clear();
        staged.clear();
        revision = 0;
        cursor = failures = 0;
        finished = overflow = background = false;
        scan_started = 0;
        retry_frames = T::RETRY_FRAMES;
        paused_at.reset();
    }
    void Started(std::uint64_t frame) {
        scan_started = frame;
    }
    std::size_t Revision() const {
        return revision;
    }
    // A menu font may precede the dialogue font. Even a pure hit stream can gain
    // conflicting metadata, so recheck it at the slowest discovery interval.
    bool Ready(std::uint64_t frame, bool resident = false, bool background_only = false) {
        const auto interval = resident ? T::MAX_RETRY_FRAMES : retry_frames;
        if (finished && frame - scan_started >= interval) {
            finished = false;
            background = resident || background_only;
            cursor = 0;
            scan_started = frame;
            retry_frames = std::min(retry_frames * 2, T::MAX_RETRY_FRAMES);
        }
        // Promote a running scan only for a candidate that can start a job.
        if (!resident && !background_only)
            background = false;
        return !pages.empty();
    }
    bool Background() const {
        return background;
    }
    bool Finished() const {
        return finished;
    }
    // Only throttle new jobs. Already uploaded pages stay usable during a pause.
    bool CanAttempt(std::uint64_t frame) const {
        return !paused_at || frame - *paused_at >= T::RETRY_FRAMES;
    }
    void Defer(std::uint64_t frame) {
        failures = 0;
        paused_at = frame;
    }
    void Failed(std::uint64_t frame) {
        if (++failures >= T::MAX_FAILURES)
            Defer(frame);
    }
    void Succeeded() {
        failures = 0;
        paused_at.reset();
    }
    const std::vector<Page>& Pages() const {
        return pages;
    }

    void Inspect(Bytes ram, Hash hash, Cache* cache = nullptr) {
        if (finished || ram.size() < cursor)
            return;
        // A later slice may contain an equally good candidate. Publish only a complete
        // scan, including the first one, so an early guess cannot become a resident hit.
        auto& output = staged;
        Word headers{};
        // Until the first metadata arrives, preserve the discovery bandwidth
        // even for a cached miss. Busy frames still use the background cadence.
        const auto slice = background && !pages.empty() ? T::SLICE / 2 : T::SLICE;
        const auto end = std::min(ram.size(), cursor + slice);
        // The 3DS heap aligns both section headers and these arrays on word boundaries.
        for (; cursor < end && cursor + 32 <= ram.size(); cursor += 4) {
            if (ram[cursor] != ' ' && ram[cursor] != 'C')
                continue;
            bool break_after_header = false;
            const auto data = ram.subspan(cursor);
            if (cursor >= 28 && Read32(data, 0) == ' ' && data[4] == data[20] &&
                Read32(data, 16) == '!' && data[11] == 1 && data[27] == 1) {
                ++headers;
                const auto records = Read32(ram, cursor - 28);
                Packed(data, records, output);
                break_after_header = records >= 4096 * T::RECORD;
            } else if (Magic(data, 0, "CFNT") || Magic(data, 0, "CFNU")) {
                ++headers;
                // An actual font can hash several MiB beyond this slice.
                // Do not parse multiple full tables in the same VBlank.
                if (Standard(data, hash, output))
                    break_after_header = true;
            }
            if (break_after_header || headers >= T::MAX_HEADERS || overflow) {
                // Resume after the last examined word, even if every header was a duplicate.
                cursor += 4;
                break;
            }
        }
        finished = cursor + 32 > ram.size() || overflow;
        if (!finished)
            return;
        // An omitted page could be an equally good match. Publish no replacements
        // for a truncated scan, including on refresh. Exactly MAX_PAGES is legal.
        if (overflow) {
            staged.clear();
            overflow = false;
        }
        if (pages != staged) {
            if (cache)
                cache->Revalidate(pages, staged);
            pages.swap(staged);
            ++revision;
            retry_frames = T::RETRY_FRAMES;
        }
        staged.clear();
    }

    // Pearson correlation compensates for differences in the source font's weight.
    // A reference is a tightly packed, top-down alpha tile at native resolution.
    static double Similarity(Bytes alpha, Word stride, const Cell& c, Bytes reference) {
        if (!stride || !SizeOK(c.w, c.h) || reference.size() != c.w * c.h || c.x > stride ||
            c.w > stride - c.x || c.y > alpha.size() / stride || c.h > alpha.size() / stride - c.y)
            return 0;
        double best{};
        for (int dy = -T::SHIFT; dy <= T::SHIFT; ++dy) {
            for (int dx = -T::SHIFT; dx <= T::SHIFT; ++dx) {
                double xx{}, yy{}, xy{}, x{}, y{};
                for (Word j = 0; j < c.h; ++j) {
                    for (Word i = 0; i < c.w; ++i) {
                        const Word u = i + dx, v = j + dy;
                        const double a = alpha[(c.y + j) * stride + c.x + i];
                        const double b = u < c.w && v < c.h ? reference[v * c.w + u] : 0;
                        x += a;
                        y += b;
                        xx += a * a;
                        yy += b * b;
                        xy += a * b;
                    }
                }
                const double n = c.w * c.h;
                const double denom = (n * xx - x * x) * (n * yy - y * y);
                if (denom > 0)
                    best = std::max(best, (n * xy - x * y) / std::sqrt(denom));
            }
        }
        return best;
    }

    // A slanted exclamation spans much more than its stroke width. Compare
    // the centers of the top of the stem and the dot, ignoring faint fringes.
    static int ExclamationSlant(const Cell& ink, Bytes mask, Word stride) {
        if ((ink.code != '!' && ink.code != 0xff01) || ink.h < T::MIN_CELL ||
            ink.w * 3 <= ink.h || ink.w >= ink.h || ink.h > T::MAX_CELL || !stride ||
            ink.x >= stride || ink.w > stride - ink.x || ink.y >= mask.size() / stride ||
            ink.h > mask.size() / stride - ink.y)
            return 0;
        const auto center = [&](Word row) {
            int sum{}, count{};
            for (Word y = row; y < row + ink.h / 4; ++y) {
                for (Word x = 0; x < ink.w; ++x) {
                    const int a = mask[y * stride + ink.x + x];
                    if (a >= T::INK_THRESHOLD) {
                        sum += static_cast<int>(x) * a;
                        count += a;
                    }
                }
            }
            return count ? (sum + count / 2) / count : -1;
        };
        const int top = center(ink.y), bottom = center(ink.y + ink.h - ink.h / 4);
        if (top < 0 || bottom < 0 || 2 * std::abs(top - bottom) < static_cast<int>(ink.w))
            return 0;
        return top > bottom ? 1 : -1;
    }

    // Some localized fonts draw three dots in a two-dot leader cell. Preserve
    // the source count within this punctuation family, never classify arbitrary ink.
    static bool IsLeader(Word code) {
        return code == 0x2025 || code == 0x2026 || code == 0x22ef;
    }

    static Word LeaderGlyph(const Cell& c, Bytes mask, Word stride) {
        if (!IsLeader(c.code))
            return c.code;
        if (!stride || c.x >= stride || c.w > stride - c.x ||
            c.y >= mask.size() / stride || c.h > mask.size() / stride - c.y)
            return 0;
        Word runs{};
        bool inside{};
        for (Word x = c.x; x < c.x + c.w; ++x) {
            bool ink{};
            for (Word y = c.y; y < c.y + c.h; ++y)
                ink |= mask[y * stride + x] >= T::INK_THRESHOLD;
            runs += ink && !inside;
            inside = ink;
        }
        if (runs == 2)
            return 0x2025;
        if (runs == 3)
            return c.code == 0x22ef ? c.code : 0x2026;
        return 0;
    }

    // Tighten the 4x interpolated edge of a shared glyph. Retain a quarter of
    // faint coverage so even a subpixel comma tail cannot be erased.
    static constexpr std::uint8_t ContourAlpha(std::uint8_t alpha) {
        return static_cast<std::uint8_t>(std::clamp(3 * alpha - 224, (alpha + 3) / 4, 255));
    }

    static bool Matches(Word wins, double correct, double other) {
        return wins >= T::MIN_WINS && correct >= T::SAMPLES * T::MIN_CORRELATION &&
               correct - other >= T::SAMPLES * T::MIN_MARGIN;
    }

private:
    static bool Magic(Bytes d, Word p, const char* name) {
        return std::memcmp(d.data() + p, name, 4) == 0;
    }
    static Word Read16(Bytes d, Word p) {
        return d[p] | (Word(d[p + 1]) << 8);
    }
    static Word Read32(Bytes d, Word p) {
        return Read16(d, p) | (Read16(d, p + 2) << 16);
    }
    static bool Han(Word c) {
        return c >= 0x4e00 && c <= 0x9fff;
    }
    static bool Punctuation(Word code) {
        // Explicitly exclude space, game icons and private-use glyphs. Keep fullwidth
        // and vertical presentation forms distinct from their ASCII equivalents.
        constexpr std::u16string_view marks =
            uR"(!"%'()*,-./:;?[]_{})"
            u"·‐‑–—―‘’“”‥…‧⋯、。〈〉《》「」『』【】〔〕〖〗〜・"
            u"！＂％＇（），－．／：；？［］｛｝～｡｢｣､･"
            u"︐︑︒︓︔︕︖︙︰︱︲︵︶︷︸︹︺︻︼︽︾︿﹀﹁﹂﹃﹄";
        return marks.find(static_cast<char16_t>(code)) != marks.npos;
    }
public:
    static bool Digit(Word c) {
        return (c >= '0' && c <= '9') || (c >= 0xff10 && c <= 0xff19);
    }
    static bool LetterOrDigit(Word code) {
        // Only fold for classification. Render the actual fullwidth code point.
        const Word c = code >= 0xff01 && code <= 0xff5e ? code - 0xfee0 : code;
        return Digit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    }
    static bool Kana(Word c) {
        // Independent kana only. Combining dakuten and handakuten need their base.
        return (c >= 0x3041 && c <= 0x3096) || (c >= 0x309d && c <= 0x309f) ||
               (c >= 0x30a1 && c <= 0x30fa) || (c >= 0x30fc && c <= 0x30ff) ||
               (c >= 0x31f0 && c <= 0x31ff) || (c >= 0xff66 && c <= 0xff9d);
    }
private:
    static bool Fitted(Word code) {
        return LetterOrDigit(code) || Kana(code) || code == 0x3005 || code == 0x3006 ||
               code == 0x3007 || Punctuation(code);
    }
    static bool SizeOK(Word w, Word h) {
        return w >= T::MIN_CELL && w <= T::MAX_CELL && h >= T::MIN_CELL && h <= T::MAX_CELL;
    }

    static bool SelectAnchors(Page& page) {
        if (page.cells.size() >= T::SAMPLES)
            return true;
        if (page.marks.size() < T::SAMPLES)
            return false;
        // Prefer kana, whose silhouettes are more distinctive than narrow Latin glyphs.
        // No punctuation, icons or combining signs may authenticate a packed page.
        for (const auto& c : page.marks) {
            if (Kana(c.code) && SizeOK(c.w, c.h))
                page.anchors.push_back(c);
        }
        if (page.anchors.size() < T::SAMPLES) {
            for (const auto& c : page.marks) {
                if (LetterOrDigit(c.code) && c.h >= T::MIN_CELL)
                    page.anchors.push_back(c);
            }
        }
        return page.anchors.size() >= T::SAMPLES;
    }

    void AddPage(std::vector<Page>& output, Page&& page) {
        if (std::find(output.begin(), output.end(), page) != output.end())
            return;
        if (output.size() == T::MAX_PAGES) {
            overflow = true;
            return;
        }
        output.push_back(std::move(page));
    }

    void Packed(Bytes d, Word length, std::vector<Page>& output) {
        if (length % T::RECORD || length > d.size() || length / T::RECORD > T::MAX_GLYPHS)
            return;
        Word previous{};
        // Sorted Unicode is required, but punctuation may precede Han in another
        // sheet (e.g. page 2, then page 0, then page 2). Validate geometry per page.
        std::vector<Page> found;
        for (Word p = 0; p < length; p += T::RECORD) {
            const Word code = Read32(d, p), page = d[p + 4];
            const Word x = Read16(d, p + 5) & 4095, y = Read16(d, p + 6) >> 4;
            const Word w = d[p + 9], h = d[p + 10];
            if (code <= previous || code > 0xffff || page >= T::MAX_PAGES || d[p + 8] ||
                d[p + 11] != 1 || !w || !h || x + w > T::MAX_SIDE || y + h > T::MAX_SIDE)
                return;
            previous = code;
            if (!Han(code)) {
                if (w <= T::MAX_CELL && h <= T::MAX_CELL && Fitted(code)) {
                    if (page >= found.size())
                        found.resize(page + 1);
                    found[page].marks.push_back({code, x, y, w, h});
                }
                continue;
            }
            if (!SizeOK(w, h))
                return;
            if (page >= found.size())
                found.resize(page + 1);
            auto& cells = found[page].cells;
            if (!cells.empty()) {
                const auto& last = cells.back();
                if (w != last.w || h != last.h || (y == last.y ? x < last.x + w : y < last.y + h))
                    return;
            }
            cells.push_back({code, x, y, w, h});
        }
        std::array<Word, T::MAX_PAGES> mark_rows{};
        static_assert(T::MAX_SIDE <= 32 * 32);
        const auto rows = [](Word y, Word h) {
            // One bit per 32 rows of the 1024-pixel sheet. Bounds were checked above.
            return (~Word{} << (y / 32)) & (~Word{} >> (31 - (y + h - 1) / 32));
        };
        for (std::size_t i = 0; i < found.size(); ++i) {
            if (found[i].cells.size() < T::SAMPLES && found[i].marks.size() < T::SAMPLES)
                continue;
            for (const auto& mark : found[i].marks) {
                mark_rows[i] |= rows(mark.y, mark.h);
            }
        }
        // Han cells have fixed dimensions and validated row order. Check every
        // other record, including icons, against the rows it can intersect.
        // Keep testing shared rectangles against later records. A single icon,
        // letter, space or partial overlap vetoes the entire group in any order.
        constexpr Word shared = 0x10000; // Outside the validated packed code range.
        const auto symbol = [](Word code) {
            return code == '|' || code == 0xff5c || Punctuation(code);
        };
        for (Word p = 0; p < length; p += T::RECORD) {
            const Word index = d[p + 4];
            if (index >= found.size() || (found[index].cells.empty() && !mark_rows[index]))
                continue;
            const Word x = Read16(d, p + 5) & 4095, y = Read16(d, p + 6) >> 4;
            const Word w = d[p + 9], h = d[p + 10], code = Read32(d, p);
            auto& page = found[index];
            if (mark_rows[index] & rows(y, h)) {
                for (auto& mark : page.marks) {
                    if (!mark.code || mark.code == code || y >= mark.y + mark.h ||
                        mark.y >= y + h || x >= mark.x + mark.w || mark.x >= x + w)
                        continue;
                    const bool exact = x == mark.x && y == mark.y && w == mark.w && h == mark.h;
                    mark.code = exact && (mark.code == shared || symbol(mark.code)) && symbol(code)
                                    ? shared
                                    : 0;
                }
            }
            if (Han(code))
                continue;
            auto it = std::lower_bound(page.cells.begin(), page.cells.end(), y + 1,
                                       [](const Cell& cell, Word row) {
                                           return cell.y + cell.h < row;
                                       });
            for (; it != page.cells.end() && it->y < y + h; ++it) {
                if (x < it->x + it->w && it->x < x + w)
                    it->code = 0;
            }
        }
        for (auto& page : found) {
            std::erase_if(page.cells, [](const Cell& cell) { return cell.code == 0; });
            std::erase_if(page.marks, [&](const Cell& c) {
                if (c.code != shared)
                    return c.code == 0;
                const Cell area{0, c.x, c.y, c.w, c.h};
                if (std::find(page.contours.begin(), page.contours.end(), area) ==
                    page.contours.end())
                    page.contours.push_back(area);
                return true;
            });
            if (!SelectAnchors(page))
                continue;
            // Check geometry once per table, not for every candidate texture.
            const auto extend = [&](const Cell& c) {
                page.width = std::max(page.width, c.x + c.w);
                page.height = std::max(page.height, c.y + c.h);
            };
            std::for_each(page.cells.begin(), page.cells.end(), extend);
            if (!page.anchors.empty())
                std::for_each(page.marks.begin(), page.marks.end(), extend);
            AddPage(output, std::move(page));
        }
    }

    // BCFNT and relocated CFNU. Offsets below are relative to the FINF/TGLP bodies,
    // as in core/hle/service/apt/bcfnt. Only Unicode encodings are usable here.
    bool Standard(Bytes d, Hash hash, std::vector<Page>& output) {
        if (!hash || d.size() < 84 || Read16(d, 4) != 0xfeff || Read16(d, 6) != 20 ||
            !Magic(d, 20, "FINF") || Read32(d, 24) != 32 || d[35] > 1 || !Magic(d, 52, "TGLP") ||
            !SizeOK(d[60], d[61]))
            return false;
        const Word size = Read32(d, 12), base = Read32(d, 36) - 60;
        const Word length = Read32(d, 56), bytes = Read32(d, 64), count = Read16(d, 68);
        const Word format = Read16(d, 70), cols = Read16(d, 72), rows = Read16(d, 74);
        const Word width = Read16(d, 76), height = Read16(d, 78), data = Read32(d, 80) - base;
        const Word w = d[60], h = d[61], bits = format == 11 ? 4 : 8;
        if (size > d.size() || size < 84 || length < 32 || length > size - 52 ||
            !Eligible(width, height) || (format != 11 && format != 8) || !rows || !cols ||
            cols * (w + 1) > width || rows * (h + 1) > height || !count || count > T::MAX_PAGES ||
            bytes != width * height * bits / 8 || count > T::STANDARD_BYTES / bytes || data < 84 ||
            data > length + 52 || count > (length + 52 - data) / bytes)
            return false;
        const Word per = rows * cols;
        std::vector<Word> codes(per * count);
        const Word alternate = Read16(d, 30);
        if (alternate < codes.size())
            codes[alternate] = 0xffff;
        Word next = Read32(d, 44), processed{};
        Word end = length + 52;
        while (next) {
            const Word p = next - base - 8;
            if (p < end || p > size - 22 || !Magic(d, p, "CMAP"))
                return false;
            const Word len = Read32(d, p + 4), lo = Read16(d, p + 8), hi = Read16(d, p + 10);
            const Word kind = Read16(d, p + 12), q = p + 20;
            if (len < 22 || len > size - p || hi < lo || kind > 2)
                return false;
            const Word n = kind == 2 ? Read16(d, q) : hi - lo + 1;
            if ((kind == 1 && 2 * n > len - 20) || (kind == 2 && 4 * n > len - 22) || !n ||
                (processed += n) > 65536)
                return false;
            for (Word i = 0; i < n; ++i) {
                const Word code = kind == 2 ? Read16(d, q + 2 + 4 * i) : lo + i;
                const Word index = kind == 2   ? Read16(d, q + 4 + 4 * i)
                                   : kind == 1 ? Read16(d, q + 2 * i)
                                               : Read16(d, q) + i;
                if (index == 0xffff)
                    continue;
                if (index >= codes.size() || code < lo || code > hi)
                    return false;
                // Shared glyphs (aliases or the missing-glyph cell) must remain original.
                codes[index] = codes[index] || !(Han(code) || Fitted(code)) ? 0xffff : code;
            }
            end = p + len;
            next = Read32(d, p + 16);
        }
        for (Word j = 0; j < count && !overflow; ++j) {
            Page page{width, height, bits, 0, {}};
            for (Word i = 0; i < per; ++i) {
                const Word code = codes[j * per + i];
                if (code && code != 0xffff) {
                    auto& dest = Han(code) ? page.cells : page.marks;
                    dest.push_back({code, 1 + i % cols * (w + 1), 1 + i / cols * (h + 1), w, h});
                }
            }
            // Unlike packed pages, the entire BCFNT sheet is verified by hash.
            if (!page.cells.empty() || !page.marks.empty()) {
                page.hash = hash(d.subspan(data + j * bytes, bytes));
                if (page.hash)
                    AddPage(output, std::move(page));
            }
        }
        return true;
    }

    std::vector<Page> pages, staged;
    std::size_t revision{};
    std::size_t cursor{};
    Word failures{}, retry_frames{T::RETRY_FRAMES};
    bool finished{}, overflow{}, background{};
    std::uint64_t scan_started{};
    std::optional<std::uint64_t> paused_at;
};

} // namespace VideoCore
