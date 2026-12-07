// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <unordered_map>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>
#include "common/common_types.h"
#include "video_core/liveness/column_use.h"
#include "video_core/liveness/memory_ranges.h"
#include "video_core/work_rules.h"

namespace VideoCore {

class GPU;

/**
 * Leaves out GPU work whose result nobody gets to see. One of the rules of WorkRules, the one
 * that votes Unseen, and the one that keeps the watch over what was left out wrongly.
 *
 * A game in stereoscopic mode renders the top screen twice. With one eye on display, half of
 * that is for nothing, as is anything else a game renders and then does not use. Which work
 * that is cannot be told from the buffers it goes to: games pass the image of one eye through
 * the buffer of the other while processing it. It can be told from where the results end up.
 *
 * Every draw, copy, transfer and fill is noted with the memory it reads and the memory it
 * writes. When a frame ends, the last two frames are gone through backwards, starting from
 * what was put on display or read by the game: a piece of work was needed if something needed
 * reads what it wrote before that is replaced. Frames repeat, so what comes after the last
 * frame is taken to be those frames again.
 *
 * Not all that is not needed is work for an image nobody sees. A game draws a shadow map that
 * nothing in a menu samples, or one step more of a blur than this scene takes from: nothing
 * reads it, now. It is made for what may come, and that comes with the next scene, in the very
 * frame that would find it left out. Draws and fills of that kind are carried out. Left out
 * are those that go into an image that is not shown (as large as one that is, or put where
 * the image of the other eye goes) or are made from one, a fill that is filled over before
 * anything else is done, and the copies and transfers nothing reads, for what they cost, with
 * the draws that make one image of a whole screen from another.
 *
 * Work that was not needed for a while is left out from then on. It is recognized by what it
 * reads and writes and by which copy, transfer or fill came before it, not by its position in
 * the frame, so that a scene with more or fewer objects in it remains the same frame. Copies,
 * transfers and fills that come up more than once are told apart by counting them from the
 * last time an image was put in a place for display, not from where the frame began: a frame
 * ends at the VBlank that takes up the swap, which is not always at the same point of what
 * the game does. The
 * memory it would have written counts as stale, and so does what other work makes from it.
 * Should anything stale get on display or to the game, the guess was wrong: everything is
 * rendered again, for longer each time.
 *
 * A game may also keep both eyes in one buffer, one above the other, and process the two
 * with one draw over all of it. So a draw is taken to write the rows its viewport and
 * scissor confine it to, and what is needed of it is followed by rows: a row it writes is
 * made from the same row of what its target held, and, where its texture coordinates go
 * with the rows in a straight line (a rectangle on the screen), from the rows of the
 * texture that line gives. The reach of a filter beyond those is not followed: where two
 * images meet in a buffer, a game's filter takes in a row of the other one, and that row
 * is not kept as it was for it.
 */
class FrameLiveness final : public WorkRule {
public:
    explicit FrameLiveness(GPU& gpu);
    ~FrameLiveness() override;

    const char* Name() const override {
        return "unseen work";
    }
    const char* Why() const override {
        return "nobody sees its result";
    }
    /// As a rule it is told of every piece of work the game sends, also of what another rule
    /// leaves out as done already: memory is then as if that had been carried out, which is
    /// how it is entered here.
    Vote OnDraw(DrawFacts& facts) override;
    Vote OnFill(const FillFacts& facts) override;
    Vote OnTransfer(const TransferFacts& facts) override;
    void OnDone() override;
    void OnFrameEnd(const FrameFacts& facts) override;

    /// Titles that are known not to cope with a missing right eye are left alone
    void SetAllowed(bool allowed_) {
        allowed = allowed_;
    }

    /// Whether a draw with these registers replaces all its target holds, if its triangles
    /// cover the viewport. Cheap, to be asked before the triangles are looked at.
    bool MayReplaceTarget(const Pica::RegsInternal& regs) const;

    /// Whether a draw with these registers samples something the GPU drew in a way that
    /// makes it worth finding out how its texture coordinates go with the rows of its
    /// target. Cheap, to be asked before the vertices are looked at.
    bool WantsTextureRows(const Pica::RegsInternal& regs) const;

    /// Called for each draw. Returns false for the ones to leave out, which are none if the
    /// draw cannot be left out any more.
    /// overwrites_colour, overwrites_depth: the draw writes every pixel of the rows it is
    /// confined to anew, the colour or depth and stencil of it, whatever those held: its
    /// triangles cover its viewport, the viewport is as wide as the target (for the colour, as
    /// what is in use of it), and no test or
    /// blending lets through what was there (a clear done by drawing, also one that tests
    /// nothing but still writes depth, which replaces_target does not take in).
    bool ShouldAllowDraw(const Pica::RegsInternal& regs, bool replaces_target,
                         bool may_leave_out = true, const DrawTextureRows* texture_rows = nullptr,
                         bool overwrites_colour = false, bool overwrites_depth = false);

    /// Called for each texture copy and display transfer. Returns false for the ones to leave
    /// out; the game is told they are done as usual.
    bool ShouldAllowTransfer(const Pica::DisplayTransferConfig& config);

    /// Called for each memory fill. Returns false for the ones to leave out.
    bool ShouldAllowFill(const Pica::MemoryFillConfig& config);

    /// Guest memory the GPU may have written is about to be read from outside the GPU
    static void NoteGuestRead(PAddr start, u32 size);

    /// Called for each VBlank, before the screens are put together
    void NoteDisplay();

    /// Called when the game swaps the buffers of the top screen
    void EndFrame();

private:
    enum class Kind : u8 { Draw, Copy, Transfer, Fill, GuestRead, Count };

    /// How something a draw reads goes with the rows of its target
    struct Link {
        enum class How : u8 {
            Whole,  ///< Any of it may go into any row
            Rows,   ///< What the target held, colour or depth: row for row
            Mapped, ///< A texture whose rows go with those of the target in a straight line
        };
        How how{How::Whole};
        /// Rows: 0 for the colour buffer, 1 for the depth buffer
        u8 buffer{};
        /// Mapped: row of the texture = scale * row of the target + offset, both as rows
        /// of memory; the bytes a row of the texture takes and how many rows it has
        f32 scale{};
        f32 offset{};
        u32 row_bytes{};
        u32 rows{};
        /// Mapped: what is taken past the texture's edge: the row at the edge or none, the
        /// rows from the other end on, or the rows back from that edge
        enum class Edge : u8 { Stops, Repeats, Mirrors };
        Edge edge{Edge::Stops};
        bool operator==(const Link&) const = default;

        /// Mapped: whether rows first to last of the target take from past the texture's edge
        /// by more than a filter does
        bool PastEdge(u32 first, u32 last) const {
            const f32 one_end = scale * static_cast<f32>(first) + offset;
            const f32 other_end = scale * static_cast<f32>(last) + offset;
            return std::min(one_end, other_end) < -1.f ||
                   std::max(one_end, other_end) > static_cast<f32>(rows) + 1.f;
        }
    };

    /// A piece of work
    struct Step {
        /// What makes it the same piece of work in another frame
        u64 key{};
        /// The memory it writes: the colour buffer of a draw or the destination, then the
        /// depth buffer of a draw
        std::array<MemoryRange, 2> writes{};
        /// The memory it reads that the GPU may have written, including what it writes to
        /// unless it replaces that
        boost::container::static_vector<MemoryRange, 12> reads;
        /// For a draw, one for each read: how it goes with the rows written
        boost::container::static_vector<Link, 12> links;
        /// For a draw: the rows of memory of its target it is confined to, in the eights
        /// memory holds them in. Both zero for other work.
        u32 first_row{};
        u32 last_row{};
        /// For a draw: where its colour and its depth buffer begin, what a row of each
        /// takes and what each is laid out as
        std::array<PAddr, 2> buffer_start{};
        std::array<u32, 2> row_bytes{};
        std::array<u32, 2> buffer_layout{};
        /// For a texture copy that leaves gaps: the lines it writes of the first place. It
        /// replaces those and nothing between them, so what it is laid over stays read for
        /// the gaps; an earlier copy into the same lines wrote nothing that is left.
        LinePattern lines{};
        Kind kind{};
        /// Nothing of what the first place it writes held is left afterwards
        bool replaces{};
        /// A draw: nothing of what the rows of its depth buffer held is left afterwards, and
        /// nothing of it went into the result
        bool replaces_depth{};
        /// The image in the first place it writes is all new afterwards
        bool renews{};
        /// Its result is on display or goes to the game
        bool shown{};
        /// Carried out whatever is found of it (a draw whose vertices are with the rasterizer
        /// already). Whether it is needed, and with it what it reads, is found like any other
        /// step's: where it is not, it is carried out over what was left out, and what it
        /// writes is as stale as that.
        bool always_carried_out{};
        /// Its result is an image, on display or not
        bool is_image{};
        bool operator==(const Step&) const = default;
    };

    /// What the step of a draw is made from, short of its textures: the registers its target,
    /// its rows and what it writes are read from, and what the caller found out about it
    struct DrawSignature {
        PAddr colour{};
        PAddr depth{};
        u32 width{};
        u32 height{};
        u32 formats{};
        s32 viewport_corner_y{};
        u32 viewport_size_y{};
        u32 scissor{};
        u32 flags{};
        bool operator==(const DrawSignature&) const = default;
    };
    /// The last draw that went the long way, if it sampled nothing the GPU wrote: a draw with
    /// the same signature that samples nothing of that either, with nothing else noted in
    /// between (`events` as it was), is the same step once more. Noting the same step twice
    /// changes nothing but the counts (see Submit), so such a draw gets the same answer
    /// without being made into a step. Games draw dozens of things one after the other into
    /// one target with textures of their own, which is all that differs between them here.
    struct DrawMemo {
        DrawSignature signature;
        u64 events{};
        u64 key{};
        bool valid{};
        bool carried_out{};
        bool kept_for_later{};
    };

    struct Verdict {
        /// Looks at the last frames in a row that found this work not needed
        u16 unneeded_streak{};
        /// Frame it last appeared in
        u32 last_frame{};
        /// Bookkeeping of the look at the last frames that is under way
        u32 look{};
        bool needed_in_look{};
        bool kept_in_look{};
        bool updated_in_look{};
        /// The last look found nothing that reads it, and no image it goes into: it is
        /// carried out for what may come
        bool kept_for_later{};
    };

    struct ShownPlace {
        MemoryRange range;
        u32 last_frame{};
    };

    void UpdateActive();
    void Forget();
    static DrawSignature SignatureOf(const Pica::RegsInternal& regs, bool replaces_target,
                                     bool may_leave_out, bool overwrites_colour,
                                     bool overwrites_depth, bool by_rows);
    /// Enters memory the GPU writes
    void NoteWritten(const MemoryRange& range);
    /// Whether the GPU wrote anything in the 64 KiB pieces of memory the range touches (two
    /// words looked at for most textures); whether it wrote any of the range itself
    bool WrittenNear(PAddr start, PAddr end) const;
    bool WrittenIntersects(const MemoryRange& range) const {
        return WrittenNear(range.start, range.end) && written.Intersects(range);
    }
    /// Whether a draw with these registers samples memory the GPU wrote: exactly when its
    /// step gets a read for a texture
    bool SamplesWritten(const Pica::RegsInternal& regs) const;
    bool IsShown(const MemoryRange& range) const;
    /// Whether what is put there by a copy, transfer or fill is the image of a screen
    bool IsImage(Kind kind, const MemoryRange& range) const;
    /// Finishes a step, decides whether it is carried out and notes it
    bool Submit(Step& step);
    /// What a step that is carried out makes of what is stale
    void CarryOut(const Step& step);
    void AddRead(Step& step, const MemoryRange& range) const;
    void AddRead(Step& step, const MemoryRange& range, const Link& link) const;
    /// Rows of one of the buffers of a draw, as memory
    static MemoryRange RowsOf(const Step& step, u32 buffer, u32 first, u32 last);
    /// The rows of its target a draw has to produce for what is read after it. False if
    /// none.
    static bool NeededRows(const Step& step, const MemoryRanges& live, u32& first, u32& last);
    /// The same for a display transfer that is followed by rows: the rows of what it puts out
    /// that lie in a place on display or are read after it; all of them for an image where
    /// `images` asks what goes into an image at all. False if none.
    bool TransferRows(const Step& step, const MemoryRanges& live, bool images, u32& first,
                      u32& last) const;
    /// Whether display transfers, and draws of a few vertices, are followed by the rows they
    /// reach (see ShouldAllowTransfer)
    static bool FollowsRowsOfTransfers();
    /// Adds what a draw reads to produce those rows
    static void AddReadsFor(const Step& step, u32 first, u32 last, MemoryRanges& live);
    /// The rows of its target a draw makes from stale memory, and one of the stale reads.
    /// False if none.
    bool StaleRows(const Step& step, u32& first, u32& last, const MemoryRange*& read) const;
    /// The key of a copy, transfer or fill, which tells apart the times it comes up since an
    /// image was last put in a place for display
    u64 NextOccurrence(u64 base);
    /// A copy or transfer put an image in a place for display: counting starts over
    void BeginStretch(u64 base);
    void GuestRead(const MemoryRange& range);
    void Mispredicted(const char* reader, const MemoryRange& range);
    void LookAtLastFrames();
    const Step& StepAt(std::size_t index) const {
        return index < previous.size() ? previous[index] : current[index - previous.size()];
    }
    /// Goes through the last two frames backwards from what is on display or read by the
    /// game, with `images` from what is an image at all, and finds the steps that go into
    /// it. False if that did not come to an end.
    bool GoBack(bool images, std::vector<bool>& found) const;
    /// Takes the steps that are not needed, go into no image and may yet be read one day for
    /// needed, and finds them
    void KeepForLater();
    /// Whether the memory a fill fills is filled again with nothing done but fills in between
    bool IsFilledAgain(std::size_t index) const;
    /// Whether a step makes one image from another, a draw one at least as large as a screen
    static bool IsCopy(const Step& step);
    /// Writes to the log what the frame that just ended was made of, see EndFrame
    void LogOutline() const;
    /// Writes to the log, for each kind of work of the last frame once, whether the look finds
    /// Looks at the last frames in a row that have to find a piece of work not needed before it
    /// is left out
    static constexpr u16 REQUIRED_UNNEEDED = 30;
    /// Times the last frames are gone through until what is needed no longer changes
    static constexpr int MAX_ROUNDS = 8;

    /// What a look at the last frames found, for a step of a kind
    void Explain() const;
    /// Whether that was done since it was last asked for
    bool explained = false;
    /// Whether the log was told of a draw that takes rows of a texture from past its edge
    bool past_edge_told = false;
    /// Whether the game drew with the stencil test on lately (see OnDraw)
    bool StencilInUse() const {
        return stencil_seen && frame - stencil_last_frame <= STENCIL_FORGOTTEN_AFTER;
    }
    /// Frames without stencil-test draws before forgetting that the game uses stencil (10s @ 60fps).
    static constexpr u32 STENCIL_FORGOTTEN_AFTER = 600;
    bool stencil_seen = false;
    u32 stencil_last_frame = 0;
    /// Colour-buffer column-usage and shared-depth trackers (liveness/column_use.h).
    ColumnUseTracker column_use_tracker;
    DepthUseTracker depth_use_tracker;
    /// Notes how far a draw reaches into its colour buffer
    void NoteColumns(const Pica::RegsInternal& regs);
    /// Memory written by something other than draws into the colour buffer that begins there
    void NoteWholeWrite(const MemoryRange& range, PAddr but = 0);
    /// Whether the viewport of a draw is as wide as what is in use of its colour buffer
    bool ViewportSpansColumnsInUse(const Pica::RegsInternal& regs) const;
    /// Notes which buffers the draw is made with, and tells whether its depth buffer has been
    /// drawn with more than one colour buffer lately (see OnDraw)
    bool NoteDepthUse(const Pica::RegsInternal& regs);
    /// Frames in a row with a transfer left out and every draw carried out, below zero
    /// while the outline was written lately; how often it was written
    s32 outline_streak = 0;
    u32 outlines_logged = 0;

    GPU& gpu;
    bool allowed = true;
    bool active = false;

    /// Counts frames, for ageing
    u32 frame = 0;
    /// Frames to render everything for after a wrong guess, and how many of those there were
    u32 distrust = 0;
    u32 wrong_guesses = 0;
    /// How often the time after a wrong guess was doubled, the time the last one was given,
    /// and the frames since it
    u32 distrust_doublings = 0;
    u32 last_distrust = 0;
    u64 frames_since_wrong_guess = 0;

    /// The steps of the frame under way and of the one before
    std::vector<Step> current;
    std::vector<Step> previous;
    bool too_many_steps = false;
    bool previous_too_many_steps = false;
    /// Whether the last step noted was carried out
    bool last_carried_out = false;
    std::vector<bool> needed;
    /// The steps that go into an image, and those that are carried out for what may come
    std::vector<bool> in_image;
    std::vector<bool> for_later;

    /// The last copy, transfer or fill, which the draws after it go with
    u64 anchor = 0;
    /// The copy or transfer that last put an image in a place for display
    u64 stretch = 0;
    bool stretch_began_in_frame = false;
    /// Whether copies, transfers and fills are counted from there, not from where the frame
    /// began
    bool counts_from_display = true;
    /// How often each copy, transfer and fill came up since then already
    boost::container::small_vector<std::pair<u64, u32>, 32> occurrences;

    std::unordered_map<u64, Verdict> verdicts;
    u32 look = 0;

    /// All memory the GPU was seen writing, and a bit for each 64 KiB of memory that any of
    /// it is in
    MemoryRanges written;
    /// Log2 byte granularity (64 KiB) for the coarse GPU-written memory bitset.
    static constexpr u32 COARSE_SHIFT = 16;
    std::array<u64, (u64{1} << (32 - COARSE_SHIFT)) / 64> written_coarse{};

    /// Counts everything that changes what a step is made into or what is made of it: a
    /// step noted, a frame ended, a display seen, a wrong guess
    u64 events = 0;
    DrawMemo draw_memo;
    /// Draws answered from the memo and draws in all since the last status line; how often
    /// a draw that the memo would have answered went the long way to compare, and how often
    /// that came out differently (never, unless something is missing from the signature)
    u32 draws_repeated = 0;
    u32 draws_asked = 0;
    u32 memo_checks = 0;
    u32 memo_differences = 0;
    /// Why the other draws were not, since the last status line: the draw samples something
    /// the GPU wrote; the draw before it did; something else was noted between the two;
    /// its signature is another
    u32 memo_sampling = 0;
    u32 memo_after_sampling = 0;
    u32 memo_after_other = 0;
    u32 memo_other_signature = 0;

    /// What a look at two frames found, kept with the steps of the two: a look finds the same
    /// again whenever two frames are made of those steps, and is then not gone through
    /// (LookAtLastFrames). Frames repeat, but mostly not one like the one before it: a game
    /// that swaps between two buffers for a screen names in every other frame what it named
    /// two frames earlier, so the looks at the last few different pairs of frames are kept.
    struct KeptLook {
        std::vector<Step> before;
        std::vector<Step> after;
        u64 before_hash{};
        u64 after_hash{};
        /// For each kind of work in the two frames: whether any of its steps was needed, and
        /// whether that is for what may come
        struct Outcome {
            u64 key;
            bool needed;
            bool kept_for_later;
        };
        std::vector<Outcome> outcome;
        std::vector<bool> needed;
        bool valid{};
    };
    /// Number of recent two-frame liveness analyses cached to cover double/triple buffer alternation.
    static constexpr std::size_t KEPT_LOOKS = 4;
    /// Frames of more steps than this are looked at every time: keeping them costs more
    /// memory than the look costs time
    static constexpr std::size_t MOST_KEPT_STEPS = 1024;
    std::array<KeptLook, KEPT_LOOKS> kept_looks;
    u32 kept_next = 0;
    /// A hash over the steps of the frame under way as far as a quick comparison goes, and
    /// that of the frame before
    static u64 HashOf(const std::vector<Step>& steps);
    u64 previous_hash = 0;
    /// Looks gone through in a row without one being found among the kept ones: past a
    /// number of them only one look in eight is kept, so that a game whose frames do not
    /// repeat does not pay for the copies
    u32 looks_in_a_row = 0;
    u32 looks_repeated = 0;
    u32 looks_made = 0;
    /// Where the last frame that was not made of the steps of the one before first differed
    /// from it (for the status line)
    void NoteDifference();
    std::array<u32, 2> difference_steps{};
    u32 difference_index = 0;
    Kind difference_kind{};
    const char* difference_what = "none yet";
    /// Memory that does not hold what it should: what work left out would have written, and
    /// what was made from that
    MemoryRanges stale;
    /// What it was before the step just left out, for the case that another rule finds its
    /// result to be there already (OnDone)
    MemoryRanges stale_before;
    bool just_left_out = false;
#ifdef CITRA_ENABLE_TRACE_MARKERS
    /// For the log of builds that say more: the steps left out since the last wrong guess, one
    /// of each kind, so that a wrong guess can say which of them wrote what was then read
    struct LeftOutStep {
        u64 key{};
        MemoryRange write;
        Kind kind{};
        u32 first_row{};
        u32 last_row{};
        u32 frame{};
        u32 place{};
        /// Not left out but carried out over stale memory, which made what it wrote stale as
        /// well: the stale memory it read
        MemoryRange from;
    };
    std::vector<LeftOutStep> left_out_steps;
    /// Whether each step of `current` and of `previous` was left out
    std::vector<bool> current_left;
    std::vector<bool> previous_left;
    /// Lines written on why a draw was not taken to renew a shared depth buffer (see OnDraw),
    /// and the counts of vertices of the draws that were taken to
    u32 renews_told = 0;
    std::array<u32, 8> renewers{};
    u32 renewers_next = 0;
#endif
    /// Framebuffers that were on display lately, and those of the eye that is not
    using Places = boost::container::small_vector<ShownPlace, 8>;
    Places shown_places;
    Places unseen_places;
    void NotePlace(Places& places, const MemoryRange& place) const;

    /// Steps of this frame and how many of them were left out, by kind
    std::array<u32, static_cast<std::size_t>(Kind::Count)> seen{};
    std::array<u32, static_cast<std::size_t>(Kind::Count)> left_out{};
    /// Steps of this frame that nothing reads and that go into no image, carried out
    std::array<u32, static_cast<std::size_t>(Kind::Count)> kept_for_later{};
    bool leaving_out = false;
    /// How far it has come to be the other way round
    u32 leaving_out_changing = 0;
    u32 frames_since_status = 0;
};

} // namespace VideoCore
