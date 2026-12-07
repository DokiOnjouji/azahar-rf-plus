// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <catch2/catch_test_macros.hpp>
#include "video_core/heuristics/downscaled_target_policy.h"
#include "video_core/heuristics/late_readback_policy.h"
#include "video_core/heuristics/pacing_policy.h"
#include "video_core/heuristics/resolution_policy.h"
#include "video_core/heuristics/scale_policy.h"
#include "video_core/liveness/column_use.h"
#include "video_core/liveness/memory_ranges.h"
#include "video_core/renderer_vulkan/vk_clear_substitution.h"
#include "video_core/renderer_vulkan/vk_depth_first_policy.h"
#include "video_core/renderer_vulkan/vk_in_place_policy.h"
#include "video_core/renderer_vulkan/vk_render_pass_policy.h"

namespace {

TEST_CASE("DepthFirstPolicy A/B trial turns, win margin, and loss backoff", "[video_core]") {
    using Policy = Vulkan::DepthFirstPolicy;
    using T = Policy::Thresholds;
    Policy policy;

    const u64 fb = 0x18000000ULL;
    const u64 area = 0x0000000000F00190ULL;

    SECTION("Warm-up stays off, then runs balanced (with, without, without, with) trial and keeps winner") {
        // Warm-up frames (1..WARM_FRAMES): must stay off.
        u64 frame = 1;
        for (; frame <= T::WARM_FRAMES; frame++) {
            auto& target = policy.TargetFor(fb, area, frame);
            target.eligible = 20;
            CHECK(target.state == Policy::Target::State::Off);
            CHECK_FALSE(target.on_now);
        }

        // Trial turns (32 frames): turns 0 and 3 ON, turns 1 and 2 OFF.
        for (u32 trial_frame = 1; trial_frame <= T::TRIAL_FRAMES; trial_frame++, frame++) {
            auto& target = policy.TargetFor(fb, area, frame);
            target.eligible = 20;
            CHECK(target.state == Policy::Target::State::Trying);
            const u32 turn = (trial_frame - 1) / T::TURN_FRAMES;
            const bool expected_on = (turn == 0 || turn == 3);
            CHECK(target.on_now == expected_on);
            // Report GPU pass time: 5.5 ms with depth-first vs. 6.3 ms without (>3% win).
            policy.NotePassTime(fb, expected_on, expected_on ? 5'500'000ULL : 6'300'000ULL, 1);
        }

        // Next frame after trial finishes: decides On and holds for HOLD_FRAMES.
        auto& decided = policy.TargetFor(fb, area, frame);
        CHECK(decided.state == Policy::Target::State::On);
        CHECK(decided.on_now);
        CHECK(decided.hold == T::HOLD_FRAMES);
    }

    SECTION("Small or negative gain leaves depth-first off and doubles hold backoff") {
        u64 frame = 1;
        for (; frame <= T::WARM_FRAMES; frame++) {
            policy.TargetFor(fb, area, frame).eligible = 20;
        }
        // Trial where depth-first is only 1% faster (below 3% WIN_RATIO margin).
        for (u32 i = 0; i < T::TRIAL_FRAMES; i++, frame++) {
            auto& target = policy.TargetFor(fb, area, frame);
            target.eligible = 20;
            policy.NotePassTime(fb, target.on_now, target.on_now ? 6'000'000ULL : 6'050'000ULL, 1);
        }
        auto& decided = policy.TargetFor(fb, area, frame);
        CHECK(decided.state == Policy::Target::State::Off);
        CHECK_FALSE(decided.on_now);
        CHECK(decided.hold == T::HOLD_FRAMES);

        // Advance through hold period and lose a second trial -> hold doubles.
        const u32 first_hold = decided.hold;
        for (u32 i = 0; i < first_hold; i++) {
            frame++;
            policy.TargetFor(fb, area, frame).eligible = 20;
        }
        for (u32 i = 0; i < T::TRIAL_FRAMES; i++) {
            frame++;
            auto& target = policy.TargetFor(fb, area, frame);
            target.eligible = 20;
            policy.NotePassTime(fb, target.on_now, target.on_now ? 6'500'000ULL : 6'000'000ULL, 1);
        }
        frame++;
        auto& decided2 = policy.TargetFor(fb, area, frame);
        CHECK(decided2.state == Policy::Target::State::Off);
        CHECK(decided2.hold == first_hold * 2);
    }
}

TEST_CASE("MemoryRanges interval merging, cutting, layout compatibility, and line gaps",
          "[video_core]") {
    using namespace VideoCore;
    const u32 colour240 = MemoryLayout::Make(MemoryLayout::Colour, 240, 32);
    const u32 depth240 = MemoryLayout::Make(MemoryLayout::Depth, 240, 24);
    const u32 depth128 = MemoryLayout::Make(MemoryLayout::Depth, 128, 24);
    const u32 tex240 = MemoryLayout::Make(MemoryLayout::Texture, 240, 32);

    SECTION("Merges adjacent/overlapping same-layout ranges and splits on middle Remove") {
        MemoryRanges set;
        set.Add({0x18000000, 0x18001000, colour240});
        set.Add({0x18001000, 0x18002000, colour240});
        CHECK(set.Size() == 1);

        // Middle cut splits into two pieces.
        set.Remove({0x18000800, 0x18001200, 0});
        CHECK(set.Size() == 2);
        CHECK(set.Intersects({0x18000000, 0x18000800, colour240}));
        CHECK_FALSE(set.Intersects({0x18000800, 0x18001200, colour240}));
        CHECK(set.Intersects({0x18001200, 0x18002000, colour240}));

        // Hull spans outer bounds clipped to query.
        const auto hull = set.Hull({0x18000400, 0x18001800, colour240});
        CHECK(hull.start == 0x18000400);
        CHECK(hull.end == 0x18001800);
    }

    SECTION("Layout compatibility: texture matches colour, depth requires matching pixel row layout") {
        MemoryRanges set;
        set.Add({0x18010000, 0x18020000, depth240});
        CHECK_FALSE(set.Intersects({0x18010000, 0x18020000, colour240}));
        CHECK_FALSE(set.Intersects({0x18010000, 0x18020000, depth128}));
        CHECK(set.Intersects({0x18010000, 0x18020000, depth240}));
        CHECK(set.Intersects({0x18010000, 0x18020000, 0})); // raw Bytes always compatible

        MemoryRanges colour_set;
        colour_set.Add({0x18030000, 0x18040000, colour240});
        CHECK(colour_set.Intersects({0x18030000, 0x18040000, tex240}));
    }

    SECTION("RemoveLines leaves gaps that do not intersect identical line-pattern copies") {
        MemoryRanges set;
        set.Add({0x18050000, 0x18060000, colour240});
        const LinePattern pat{0x18050000, 960, 64}; // 240 px RGBA8 + 16 px stride gap
        set.RemoveLines({0x18050000, 0x18060000, colour240}, pat);

        // Same line pattern writes only the already-removed lines -> no intersection.
        CHECK_FALSE(set.IntersectsLines({0x18050000, 0x18060000, colour240}, pat));
        // Whole-range check still sees the remaining gaps.
        CHECK(set.Intersects({0x18050000, 0x18060000, colour240}));
        // A different line pattern still intersects the gaps.
        const LinePattern other_pat{0x18050000, 480, 32};
        CHECK(set.IntersectsLines({0x18050000, 0x18060000, colour240}, other_pat));
    }
}

TEST_CASE("PacingPolicy render-ahead detection and hold/release lifecycle", "[video_core]") {
    VideoCore::PacingPolicy pace;
    constexpr PAddr fb0 = 0x18000000;
    constexpr PAddr fb1 = 0x18100000;
    constexpr u32 fb_size = 240 * 400 * 3;
    pace.NoteShown(fb0);
    pace.NoteShown(fb1);

    CHECK(pace.FindShownTarget(fb0, fb_size, fb_size) == fb0);
    CHECK(pace.FindShownTarget(fb1, fb_size, fb_size) == fb1);
    CHECK(pace.FindShownTarget(0x18400000, fb_size, fb_size) == 0);

    // First PERIODS_AHEAD periods that finish 2 images in 1 VBlank build history without holding.
    for (int i = 0; i < VideoCore::PacingPolicy::Thresholds::PERIODS_AHEAD; ++i) {
        pace.NoteFilled(fb0);
        CHECK_FALSE(pace.ShouldHold(fb1, true));
        pace.NoteFilled(fb1);
        pace.EndPeriod();
        pace.ClearFilled();
    }

    // Once history has PERIODS_AHEAD bits set, a second image in one period is held until VBlank.
    pace.NoteFilled(fb0);
    CHECK(pace.ShouldHold(fb1, true));
    CHECK_FALSE(pace.ShouldHold(fb1, false));
    pace.Hold(fb1, 12345);
    CHECK(pace.HasHeld());
    CHECK(pace.HeldDelay() == 12345);
    pace.EndPeriod();
    pace.ReleaseHeld();
    CHECK_FALSE(pace.HasHeld());

    // ResetTransient clears filled and history when nothing is held.
    pace.ResetTransient();
    pace.NoteFilled(fb0);
    CHECK_FALSE(pace.ShouldHold(fb1, true));
}

TEST_CASE("ColumnUseTracker and DepthUseTracker standalone behavior", "[video_core]") {
    using namespace VideoCore;
    ColumnUseTracker cols;
    const u32 layout = MemoryLayout::Make(MemoryLayout::Colour, 256, 32);
    const MemoryRange fb{0x18000000, 0x18000000 + 256 * 400 * 4, layout};

    // Draw 240 columns in stretch 0 (frames 1..63), then stretch 1 (frame 64) rolls now -> before.
    ColumnUseTracker::DrawKey key{.colour = 0x18000000, .right = 240, .frame = 1};
    CHECK(cols.NoteDraw(key, fb, {}));
    CHECK_FALSE(cols.NoteDraw(key, fb, {})); // exact duplicate fast-path dedup
    CHECK_FALSE(cols.ViewportSpansColumnsInUse(0x18000000, layout, 0, 240.f, 10));

    key.frame = ColumnUseTracker::Thresholds::COLUMN_STRETCH + 2;
    CHECK(cols.NoteDraw(key, fb, {}));
    CHECK(cols.ViewportSpansColumnsInUse(0x18000000, layout, 0, 240.f, key.frame));
    CHECK_FALSE(cols.ViewportSpansColumnsInUse(0x18000000, layout, 0, 200.f, key.frame));

    // A non-draw whole write invalidates the column span until another full stretch elapses.
    cols.NoteWholeWrite({0x18000000, 0x18001000, 0}, key.frame);
    CHECK_FALSE(cols.ViewportSpansColumnsInUse(0x18000000, layout, 0, 240.f, key.frame));

    // DepthUseTracker: pairing one depth buffer with two colour buffers marks it shared for SHARED_FOR frames.
    DepthUseTracker depths;
    CHECK_FALSE(depths.NotePairing(0x18200000, 0x18000000, 10));
    CHECK_FALSE(depths.NotePairing(0x18200000, 0x18000000, 11));
    CHECK(depths.NotePairing(0x18200000, 0x18100000, 12));
    CHECK(depths.NotePairing(0x18200000, 0x18100000, 12 + DepthUseTracker::Thresholds::SHARED_FOR));
    CHECK_FALSE(depths.NotePairing(0x18200000, 0x18100000,
                                   12 + DepthUseTracker::Thresholds::SHARED_FOR + 1));
}

TEST_CASE("Vulkan::ConstantDrawColour static TEV evaluation", "[video_core]") {
    Pica::RegsInternal regs{};
    auto& fb = regs.framebuffer.framebuffer;
    auto& om = regs.framebuffer.output_merger;
    fb.allow_color_write.Assign(1);
    om.red_enable.Assign(1);
    om.green_enable.Assign(1);
    om.blue_enable.Assign(1);
    om.alpha_enable.Assign(1);
    om.logic_op.Assign(Pica::FramebufferRegs::LogicOp::Copy);

    // Stage 0 outputs constant RGBA (0x20, 0x40, 0x60, 0xFF); stages 1..5 pass through Previous.
    auto& s0 = regs.texturing.tev_stage0;
    s0.color_op.Assign(Pica::TexturingRegs::TevStageConfig::Operation::Replace);
    s0.alpha_op.Assign(Pica::TexturingRegs::TevStageConfig::Operation::Replace);
    s0.color_source1.Assign(Pica::TexturingRegs::TevStageConfig::Source::Constant);
    s0.alpha_source1.Assign(Pica::TexturingRegs::TevStageConfig::Source::Constant);
    s0.const_r.Assign(0x20);
    s0.const_g.Assign(0x40);
    s0.const_b.Assign(0x60);
    s0.const_a.Assign(0xFF);
    for (auto* pass : {&regs.texturing.tev_stage1, &regs.texturing.tev_stage2,
                       &regs.texturing.tev_stage3, &regs.texturing.tev_stage4,
                       &regs.texturing.tev_stage5}) {
        pass->color_op.Assign(Pica::TexturingRegs::TevStageConfig::Operation::Replace);
        pass->alpha_op.Assign(Pica::TexturingRegs::TevStageConfig::Operation::Replace);
        pass->color_source1.Assign(Pica::TexturingRegs::TevStageConfig::Source::Previous);
        pass->alpha_source1.Assign(Pica::TexturingRegs::TevStageConfig::Source::Previous);
    }

    u32 why = 0;
    const auto c = Vulkan::ConstantDrawColour(regs, std::nullopt, &why);
    REQUIRE(c.has_value());
    CHECK(*c == std::array<u8, 4>{0x20, 0x40, 0x60, 0xFF});

    // Enabling depth write rejects plain colour clear (reason 5), unless depth_stencil_cleared is true.
    om.depth_write_enable.Assign(1);
    CHECK_FALSE(Vulkan::ConstantDrawColour(regs, std::nullopt, &why, false).has_value());
    CHECK(why == 5);
    CHECK(Vulkan::ConstantDrawColour(regs, std::nullopt, &why, true).has_value());
}

TEST_CASE("ScalePolicy per-screen target attribution, scissor inheritance, and expiry",
          "[video_core]") {
    using namespace VideoCore;
    ScalePolicy policy;
    const Common::ResolutionScale top_scale = Common::ResolutionScale::FromSteps(16);    // 4x
    const Common::ResolutionScale bottom_scale = Common::ResolutionScale::FromSteps(4);  // 1x
    const ScalePolicy::SurfaceInterval rows{0x18000000, 0x1804B000};
    const Common::Rectangle<s32> vp{0, 320, 240, 0};

    // Register top (screen 0) and bottom (screen 1) display buffers.
    policy.NoteShownBuffer(0x18100000, 240 * 400 * 3, 0);
    policy.NoteShownBuffer(0x18200000, 240 * 320 * 3, 1);
    CHECK(policy.ScreenOfBuffer(0x18100000) == 0);
    CHECK(policy.ScreenOfBuffer(0x18200000) == 1);
    CHECK(policy.ScreenOfBuffer(0x18300000) == -1);

    // Frame 1 (initial phase `after == -1`): unmarked use defaults to top_scale, then copy to
    // bottom screen marks it and records `buffer_outs.screen == 1`.
    auto& first_use = policy.NoteTargetUse(0x18000000, 240, 320, 0, vp, vp, [&] { return rows; });
    CHECK(policy.ScaleOf(first_use, top_scale, bottom_scale) == top_scale);
    policy.NoteCopiedOut(rows, 1);
    CHECK(policy.ScaleOf(first_use, top_scale, bottom_scale) == bottom_scale);

    // Frame 2 (steady-state phase `after == 1`): drawn and copied to bottom screen.
    policy.TickFrame(nullptr, top_scale, bottom_scale);
    auto& steady = policy.NoteTargetUse(0x18000000, 240, 320, 0, vp, vp, [&] { return rows; });
    policy.NoteCopiedOut(rows, 1);
    CHECK(policy.ScaleOf(steady, top_scale, bottom_scale) == bottom_scale);

    // A scissored sub-draw inside the steady-state bottom-marked use (`after == 1`) inherits
    // bottom_scale immediately on creation.
    const Common::Rectangle<s32> scissored{16, 200, 200, 16};
    const ScalePolicy::SurfaceInterval sub_rows{0x18002000, 0x18030000};
    auto& sub =
        policy.NoteTargetUse(0x18000000, 240, 320, 0, scissored, vp, [&] { return sub_rows; });
    CHECK(policy.ScaleOf(sub, top_scale, bottom_scale) == bottom_scale);

    // Equal top and bottom scales always return top_scale.
    CHECK(policy.ScaleOf(sub, top_scale, top_scale) == top_scale);

    // After TARGET_USE_MARK_FRAMES + 1 frames without refresh, bottom mark expires back to
    // top_scale.
    for (u64 i = 0; i <= ScalePolicy::Thresholds::TARGET_USE_MARK_FRAMES; ++i) {
        policy.TickFrame(nullptr, top_scale, bottom_scale);
    }
    const auto& refreshed =
        policy.NoteTargetUse(0x18000000, 240, 320, 0, vp, vp, [&] { return rows; });
    CHECK(policy.ScaleOf(refreshed, top_scale, bottom_scale) == top_scale);
}

TEST_CASE("DepthStorePolicy unread streak, partial CutOff, miss backoff, and AlwaysStore",
          "[video_core]") {
    using namespace Vulkan;
    DepthStorePolicy policy;
    constexpr u64 IMG = 0xDEADBEEF;
    const PassRect full{0, 0, 240, 400};
    const PassRect top_half{0, 0, 240, 200};
    const PassRect bot_half{0, 200, 240, 200};

    // 1. Warm up UNREAD_TO_TRUST (60) passes that each overwrite without loading.
    u64 pass_num = 1;
    for (u32 i = 0; i < DepthStorePolicy::Thresholds::UNREAD_TO_TRUST; ++i) {
        const auto res = policy.BeginPass(IMG, full, /*loads=*/false, pass_num++);
        CHECK(res.pass_index == 0);
        CHECK_FALSE(res.may_omit_store);
        CHECK_FALSE(res.loaded_dropped);
        policy.EndPass(IMG, res.pass_index, full, /*stored=*/true, "next", pass_num);
    }

    // 2. Pass 61 overwrites pass 60 -> unread reaches 60 -> may_omit_store becomes true!
    const auto omit = policy.BeginPass(IMG, full, /*loads=*/false, pass_num++);
    CHECK(omit.pass_index == 0);
    CHECK(omit.may_omit_store);
    policy.EndPass(IMG, omit.pass_index, full, /*stored=*/false, "end", pass_num);
    CHECK(policy.HasLeftUnstored(IMG, &full));

    // 3. Partial clear of top_half trims dropped rect to bot_half (via RectCutOff).
    policy.NoteCleared(IMG, top_half);
    CHECK_FALSE(policy.HasLeftUnstored(IMG, &top_half));
    CHECK(policy.HasLeftUnstored(IMG, &bot_half));

    // 4. Loading pass + draw testing depth in bot_half triggers first miss -> 60,000-pass backoff!
    const auto load_res = policy.BeginPass(IMG, full, /*loads=*/true, pass_num++);
    CHECK(load_res.loaded_dropped);
    CHECK_FALSE(policy.NoteDepthTested(IMG, full, bot_half, pass_num));
    CHECK(policy.MissCount(IMG) == 1);
    CHECK_FALSE(policy.HasLeftUnstored(IMG));

    // Even after 60 more unread passes, store elision stays blocked during PASSES_AFTER_MISS.
    for (u32 i = 0; i <= DepthStorePolicy::Thresholds::UNREAD_TO_TRUST; ++i) {
        const auto res = policy.BeginPass(IMG, full, /*loads=*/false, pass_num++);
        CHECK_FALSE(res.may_omit_store);
        policy.EndPass(IMG, res.pass_index, full, /*stored=*/true, "next", pass_num);
    }

    // 5. After backoff expires, elision resumes; a 2nd miss disables it permanently.
    pass_num += DepthStorePolicy::Thresholds::PASSES_AFTER_MISS;
    const auto resumed = policy.BeginPass(IMG, full, /*loads=*/false, pass_num++);
    CHECK(resumed.may_omit_store);
    policy.EndPass(IMG, resumed.pass_index, full, /*stored=*/false, "end", pass_num);
    policy.NoteExternalRead(IMG, &full, "blit", pass_num);
    CHECK(policy.MissCount(IMG) == 2);

    // AlwaysStore permanently blocks a fresh image.
    constexpr u64 IMG2 = 0xCAFEBABE;
    CHECK(policy.AlwaysStore(IMG2));
    CHECK_FALSE(policy.AlwaysStore(IMG2));
    for (u32 i = 0; i <= DepthStorePolicy::Thresholds::UNREAD_TO_TRUST; ++i) {
        const auto res = policy.BeginPass(IMG2, full, /*loads=*/false, pass_num++);
        CHECK_FALSE(res.may_omit_store);
        policy.EndPass(IMG2, res.pass_index, full, /*stored=*/true, "next", pass_num);
    }
}

TEST_CASE("PassSuspendPolicy comes-back learning, other_work interruption, and failure backoff",
          "[video_core]") {
    using namespace Vulkan;
    PassSuspendPolicy policy;
    constexpr u64 TARGET = 0x10002;

    CHECK_FALSE(policy.ComesBackTo(TARGET, 10));

    // Interrupted by non-draw work (other_work): does NOT learn comes-back.
    policy.NotePassLeft(TARGET, 10);
    policy.NoteOtherWork();
    policy.NotePassBeginsLoading(TARGET, 15);
    CHECK_FALSE(policy.ComesBackTo(TARGET, 15));

    // Clean leave + reload within COMES_BACK_WITHIN (64) passes: learns comes-back!
    policy.NotePassLeft(TARGET, 20);
    policy.NotePassBeginsLoading(TARGET, 30);
    CHECK(policy.ComesBackTo(TARGET, 30));

    // 3 consecutive wasted suspensions block TARGET for COMES_BACK_BLOCKED_FOR passes.
    policy.NotePassWentOn(TARGET, false, 35);
    CHECK(policy.ComesBackTo(TARGET, 35));
    policy.NotePassWentOn(TARGET, false, 36);
    CHECK(policy.ComesBackTo(TARGET, 36));
    policy.NotePassWentOn(TARGET, false, 37);
    CHECK_FALSE(policy.ComesBackTo(TARGET, 37));

    // Blocked even if it leaves and reloads before COMES_BACK_BLOCKED_FOR elapses.
    policy.NotePassLeft(TARGET, 50);
    policy.NotePassBeginsLoading(TARGET, 55);
    CHECK_FALSE(policy.ComesBackTo(TARGET, 55));

    // After COMES_BACK_BLOCKED_FOR elapses, learning works again.
    const u64 after_block = 37 + PassSuspendPolicy::Thresholds::COMES_BACK_BLOCKED_FOR;
    policy.NotePassLeft(TARGET, after_block);
    policy.NotePassBeginsLoading(TARGET, after_block + 5);
    CHECK(policy.ComesBackTo(TARGET, after_block + 5));
}

TEST_CASE("ResolutionPolicy: overload step-down, roomy step-up, patience doubling, and model flip",
          "[video_core]") {
    using namespace VideoCore;
    using T = ResolutionPolicy::Thresholds;
    ResolutionPolicy policy;
    const auto asked = Common::ResolutionScale::Whole(4); // max reduction = 2 (down to 2x)
    CHECK(ResolutionPolicy::MostReduction(asked) == 2);

    const ResolutionPolicy::WindowMetrics hot{
        .load = 0.96f, .waited = 0.25f, .frame_rate = 0.9f, .behind = true};
    const ResolutionPolicy::WindowMetrics cool{
        .load = 0.30f, .waited = 0.0f, .frame_rate = 1.0f, .behind = false};

    // 1. Overload for OVERLOADED_WINDOWS (3) lowers reduction 0 -> 1 and flips GPU model on after 2.
    u32 reduction = 0;
    bool model_costs = false;
    for (u32 i = 0; i < T::OVERLOADED_WINDOWS - 1; ++i) {
        const auto d = policy.EvaluateWindow(hot, asked, reduction, true, true, model_costs, 1.0);
        CHECK(d.scale_action == ResolutionPolicy::ScaleAction::None);
        model_costs = d.model_costs_frames;
    }
    CHECK(model_costs); // flipped after MODEL_CHANGE_WINDOWS (2)
    const auto drop = policy.EvaluateWindow(hot, asked, reduction, true, true, model_costs, 1.0);
    CHECK(drop.scale_action == ResolutionPolicy::ScaleAction::Lowered);
    CHECK(drop.reduction == 1);
    reduction = drop.reduction;

    // 2. Settling windows ignore load before roomy windows count toward raise.
    for (u32 i = 0; i < T::SETTLING_WINDOWS; ++i) {
        const auto d = policy.EvaluateWindow(cool, asked, reduction, true, true, model_costs, 1.0);
        CHECK(d.scale_action == ResolutionPolicy::ScaleAction::None);
    }
    for (u32 i = 0; i < T::ROOMY_WINDOWS - 1; ++i) {
        const auto d = policy.EvaluateWindow(cool, asked, reduction, true, true, model_costs, 1.0);
        CHECK(d.scale_action == ResolutionPolicy::ScaleAction::None);
    }
    const auto raised = policy.EvaluateWindow(cool, asked, reduction, true, true, model_costs, 1.0);
    CHECK(raised.scale_action == ResolutionPolicy::ScaleAction::RaisedRoom);
    CHECK(raised.reduction == 0);
    reduction = raised.reduction;

    // 3. Failing immediately after an unproven raise doubles raise_patience (60 -> 120).
    for (u32 i = 0; i < T::SETTLING_WINDOWS; ++i) {
        (void)policy.EvaluateWindow(hot, asked, reduction, true, false, false, 1.0);
    }
    for (u32 i = 0; i < T::OVERLOADED_WINDOWS; ++i) {
        const auto d = policy.EvaluateWindow(hot, asked, reduction, true, false, false, 1.0);
        reduction = d.reduction;
    }
    CHECK(reduction == 1);
    CHECK(policy.RaisePatience() == T::CALM_WINDOWS * 2);
}

TEST_CASE("DownscaledTargetPolicy: half-scale X/XY, stride-safe full-size use, per-viewport split",
          "[video_core]") {
    using namespace VideoCore;
    DownscaledTargetPolicy policy;

    auto make_params = [](PAddr addr, u32 w, u32 h, u32 stride) {
        SurfaceParams p{};
        p.addr = addr;
        p.width = w;
        p.height = h;
        p.stride = stride;
        p.is_tiled = true;
        p.pixel_format = PixelFormat::RGBA8;
        p.UpdateParams();
        return p;
    };

    const auto buf = make_params(0x18000000, 480, 400, 480);
    const Common::Rectangle<u32> full_vp{0, 400, 480, 0};
    const Common::Rectangle<u32> small_vp{0, 320, 240, 0};

    // 1. Half-X display transfer marks target half_x only.
    CHECK(policy.NoteDisplayTransferSource(buf, /*half_x=*/true, /*half_y=*/false));
    const auto d1 = policy.EvaluateScale(buf, full_vp);
    CHECK(d1.found);
    CHECK(d1.half_x);
    CHECK_FALSE(d1.half_y);

    // 2. Full-size use with a DIFFERENT stride (Luigi's Mansion) does NOT invalidate half-scale!
    const auto diff_stride = make_params(0x18000000, 240, 320, 240);
    CHECK_FALSE(policy.NoteFullSizeUse(diff_stride));

    // 3. Full-size use with the SAME stride invalidates half-scale for small_vp while preserving
    // full_vp's recorded half-scale outcome (Majora's Mask split-screen).
    (void)policy.EvaluateScale(buf, small_vp);
    CHECK(policy.NoteFullSizeUse(buf));
    const auto d_small = policy.EvaluateScale(buf, small_vp);
    CHECK(d_small.found);
    CHECK_FALSE(d_small.half_x);
    CHECK_FALSE(d_small.half_y);
}

TEST_CASE("LateReadbackPolicy: pixel cap, streak promotion, gap reset, and once-only notify",
          "[video_core]") {
    using namespace VideoCore;
    using T = LateReadbackPolicy::Thresholds;
    LateReadbackPolicy policy;

    CHECK(LateReadbackPolicy::IsEligible(16, 16, 1));
    CHECK_FALSE(LateReadbackPolicy::IsEligible(32, 32, 1));
    CHECK_FALSE(LateReadbackPolicy::IsEligible(8, 8, 2));

    constexpr PAddr ADDR = 0x18050000;
    constexpr u32 SIZE = 1024;

    // Reads with a gap > LATE_FRAME_GAP reset streak instead of promoting.
    CHECK_FALSE(policy.NoteRead(ADDR, SIZE, 1).promoted);
    CHECK_FALSE(policy.NoteRead(ADDR, SIZE, 10).promoted);

    // Build LATE_STREAK (8) consecutive recurring frames -> promotes on frame 8!
    for (u64 f = 11; f < 10 + T::LATE_STREAK - 1; ++f) {
        const auto d = policy.NoteRead(ADDR, SIZE, f);
        CHECK_FALSE(d.promoted);
        CHECK_FALSE(d.newly_promoted);
    }
    const auto first_promote = policy.NoteRead(ADDR, SIZE, 10 + T::LATE_STREAK - 1);
    CHECK(first_promote.promoted);
    CHECK(first_promote.newly_promoted);

    // Subsequent reads stay promoted with newly_promoted == false.
    const auto second = policy.NoteRead(ADDR, SIZE, 10 + T::LATE_STREAK);
    CHECK(second.promoted);
    CHECK_FALSE(second.newly_promoted);
}

TEST_CASE("Vulkan::InPlaceData: calm trial promotion, write invalidation, and GPU wait tick",
          "[video_core]") {
    u32 watch_on = 0;
    u32 watch_off = 0;
    u32 settled = 0;
    Vulkan::InPlaceData in_place{
        [&](PAddr, u32, bool watch) { (watch ? watch_on : watch_off)++; },
        [&](PAddr, u32) { settled++; },
        /*log=*/false,
    };

    constexpr PAddr VERT_ADDR = 0x20004000; // FCRAM page
    constexpr u32 VERT_SIZE = 256;

    // 1. Fresh page enters Trial (copied for CALM_FRAMES = 30 frames), watched once.
    CHECK_FALSE(in_place.Use(VERT_ADDR, VERT_SIZE, /*tick=*/1));
    CHECK(watch_on == 1);
    for (u32 f = 1; f < 30; ++f) {
        in_place.OnFrame();
        CHECK_FALSE(in_place.Use(VERT_ADDR, VERT_SIZE, /*tick=*/1 + f));
    }

    // 2. On frame 30 it promotes to InPlace and settles once!
    in_place.OnFrame();
    CHECK(in_place.Use(VERT_ADDR, VERT_SIZE, /*tick=*/50));
    CHECK(settled == 1);
    const u64 gen_before = in_place.Generation();

    // 3. CPU write while GPU is at tick 40 (< last_use 50) returns wait tick 50, unwatches,
    // bumps generation, and forces copied mode again.
    CHECK(in_place.OnWrite(VERT_ADDR, VERT_SIZE, /*gpu_tick=*/40) == 50);
    CHECK(watch_off == 1);
    CHECK(in_place.Generation() == gen_before + 1);
    CHECK_FALSE(in_place.Use(VERT_ADDR, VERT_SIZE, /*tick=*/51));
}

} // namespace
