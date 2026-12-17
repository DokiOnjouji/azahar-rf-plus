// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <cmath>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "core/heuristics/auto_frame_delay_policy.h"
#include "video_core/heuristics/front_buffer_pacing_policy.h"
#include "video_core/heuristics/low_latency_pacing_policy.h"

namespace {

using Core::AutoFrameDelayPolicy;
using VideoCore::LowLatencyPacingPolicy;

TEST_CASE("AutoFrameDelayPolicy: eliminates 30 FPS parity sawtooth jitter and backs off on overrun",
          "[core][video_core][low_latency]") {
    AutoFrameDelayPolicy policy;
    constexpr s64 PERIOD_US = 16'688;
    constexpr s64 HEAVY_US = 8'000;
    constexpr s64 LIGHT_US = 500;

    // Simulate a 30 FPS game on a 60 Hz display alternating 8 ms heavy (even) and 0.5 ms light
    // (odd) VBlanks. End after an even heavy frame (f = 40) so the next slot expects LIGHT_US.
    s64 clock_us = 1'000'000;
    std::vector<s64> handovers;
    for (int f = 0; f < 41; ++f) {
        const s64 work_us = (f % 2 == 0) ? HEAVY_US : LIGHT_US;
        clock_us += work_us;
        handovers.push_back(clock_us);

        const auto dec = policy.ComputeSleep(AutoFrameDelayPolicy::Input{
            .now_us = clock_us,
            .emulated_dt_us = PERIOD_US,
            .sleep_scale = 1.0,
            .actual_work_us = work_us,
            .actual_cpu_us = work_us,
            .max_lag_us = 25'000,
            .vsync_enabled = true,
            .pacing_active = true,
        });
        REQUIRE(dec.on_schedule);
        REQUIRE_FALSE(dec.vsync_delay_applied);
        clock_us += dec.sleep_us;
    }

    // After warmup (frames 16..39), consecutive hand-overs must be spaced by exact PERIOD_US
    // (eliminating the 7.5 ms sawtooth jitter of start-anchored limiting).
    for (std::size_t i = 18; i < handovers.size(); ++i) {
        const s64 dt = handovers[i] - handovers[i - 1];
        CHECK(std::abs(dt - PERIOD_US) <= 50);
    }
    CHECK(policy.OverrunBackoffUs() == 0);

    // Parity flip / sudden heavy frame on an expected light slot triggers immediate backoff +
    // parity distrust so subsequent frames budget the global max-parity p90.
    clock_us += HEAVY_US;
    const auto flip_dec = policy.ComputeSleep(AutoFrameDelayPolicy::Input{
        .now_us = clock_us,
        .emulated_dt_us = PERIOD_US,
        .sleep_scale = 1.0,
        .actual_work_us = HEAVY_US,
        .actual_cpu_us = HEAVY_US,
        .max_lag_us = 25'000,
        .vsync_enabled = true,
        .pacing_active = true,
    });
    CHECK(policy.OverrunBackoffUs() == AutoFrameDelayPolicy::Thresholds::OVERRUN_STEP_US);
    CHECK(policy.ParityDistrustFrames() == AutoFrameDelayPolicy::Thresholds::PARITY_DISTRUST_FRAMES);
    // Next predicted budget must include HEAVY_US + safety + overrun backoff (not LIGHT_US).
    CHECK(flip_dec.predicted_work_us >=
          HEAVY_US + AutoFrameDelayPolicy::Thresholds::SAFETY_MARGIN_US +
              AutoFrameDelayPolicy::Thresholds::OVERRUN_STEP_US);

    // Calm frames decay backoff cleanly.
    clock_us += flip_dec.sleep_us;
    for (u32 i = 0; i < AutoFrameDelayPolicy::Thresholds::CALM_FRAMES; ++i) {
        clock_us += 2'000;
        const auto d = policy.ComputeSleep(AutoFrameDelayPolicy::Input{
            .now_us = clock_us,
            .emulated_dt_us = PERIOD_US,
            .sleep_scale = 1.0,
            .actual_work_us = 2'000,
            .actual_cpu_us = 2'000,
            .max_lag_us = 25'000,
            .vsync_enabled = true,
            .pacing_active = true,
        });
        clock_us += d.sleep_us;
    }
    CHECK(policy.OverrunBackoffUs() < AutoFrameDelayPolicy::Thresholds::OVERRUN_STEP_US);

    // Pause / discontinuity guard returns zero sleep safely.
    const auto pause_dec = policy.ComputeSleep(AutoFrameDelayPolicy::Input{
        .now_us = clock_us + 500'000,
        .emulated_dt_us = PERIOD_US,
        .sleep_scale = 1.0,
        .actual_work_us = 500'000,
        .actual_cpu_us = 5'000,
        .max_lag_us = 25'000,
        .vsync_enabled = true,
        .pacing_active = true,
    });
    CHECK(pause_dec.sleep_us == 0);

    policy.Reset();
    CHECK(policy.OverrunBackoffUs() == 0);
    CHECK(policy.ParityDistrustFrames() == 0);
}

TEST_CASE("AutoFrameDelayPolicy: VSync-blocked pre-poll delay when display pacing is inactive",
          "[core][video_core][low_latency]") {
    AutoFrameDelayPolicy policy;
    constexpr s64 PERIOD_US = 16'667;
    s64 clock_us = 100'000;

    // Simulate SwapBuffers blocking until VSync (actual_work_us == PERIOD_US) while CPU is 4 ms.
    AutoFrameDelayPolicy::Decision last{};
    for (int f = 0; f < 10; ++f) {
        clock_us += PERIOD_US;
        last = policy.ComputeSleep(AutoFrameDelayPolicy::Input{
            .now_us = clock_us,
            .emulated_dt_us = PERIOD_US,
            .sleep_scale = 1.0,
            .actual_work_us = PERIOD_US,
            .actual_cpu_us = 4'000,
            .max_lag_us = 25'000,
            .vsync_enabled = true,
            .pacing_active = false,
        });
    }
    CHECK(last.vsync_delay_applied);
    // Expected delay: 16667 - (4000 + 2000) = 10667 us (within 70% cap = 11666 us).
    CHECK(last.sleep_us == PERIOD_US - (4'000 + AutoFrameDelayPolicy::Thresholds::VSYNC_SAFETY_MARGIN_US));

    // When display pacing IS active, VSync fallback must not fire.
    clock_us += PERIOD_US;
    const auto paced = policy.ComputeSleep(AutoFrameDelayPolicy::Input{
        .now_us = clock_us,
        .emulated_dt_us = PERIOD_US,
        .sleep_scale = 1.0,
        .actual_work_us = PERIOD_US,
        .actual_cpu_us = 4'000,
        .max_lag_us = 25'000,
        .vsync_enabled = true,
        .pacing_active = true,
    });
    CHECK_FALSE(paced.vsync_delay_applied);
}

TEST_CASE("LowLatencyPacingPolicy: p95 spike immunity, miss/slip backoff, calm decay, and Reset",
          "[video_core][low_latency]") {
    LowLatencyPacingPolicy policy;
    constexpr double PERIOD_NS = 16'666'667.0;
    constexpr s64 MS = 1'000'000;

    // Feed 31 steady 11 ms samples + 1 isolated 24 ms spike (top <5% must not inflate wanted lead).
    for (int i = 0; i < 31; ++i) {
        policy.NoteDisplayed(11 * MS, true, false);
    }
    policy.NoteDisplayed(24 * MS, true, false);
    CHECK(policy.SampleCount() == 32);

    const auto targets = policy.ComputeTargets(PERIOD_NS, PERIOD_NS, true, 16 * MS, 4 * MS);
    // p95 of 31x 11 ms + 1x 24 ms is 11 ms -> wanted_lead = 11 ms + READY_TARGET_NS (2.0 ms) = 13.0 ms.
    CHECK(targets.wanted_lead_ns == 11 * MS + LowLatencyPacingPolicy::Thresholds::READY_TARGET_NS);
    CHECK(targets.most_lead_ns == std::llround(LowLatencyPacingPolicy::Thresholds::MOST_LEAD_FRAMES * PERIOD_NS));
    CHECK(targets.most_queued_ahead_ns ==
          std::llround(LowLatencyPacingPolicy::Thresholds::MOST_QUEUED_AHEAD_FRAMES * PERIOD_NS));

    // Miss + slip bump adaptive backoff and clamp at MAX_BACKOFF_NS.
    policy.NoteDisplayed(11 * MS, true, true);
    CHECK(policy.MissBackoffNs() == LowLatencyPacingPolicy::Thresholds::MISS_STEP_NS);
    policy.NoteSlip();
    CHECK(policy.MissBackoffNs() ==
          LowLatencyPacingPolicy::Thresholds::MISS_STEP_NS +
              LowLatencyPacingPolicy::Thresholds::SLIP_STEP_NS);

    const auto backed = policy.ComputeTargets(PERIOD_NS, PERIOD_NS, true, 16 * MS, 4 * MS);
    CHECK(backed.wanted_lead_ns ==
          targets.wanted_lead_ns + LowLatencyPacingPolicy::Thresholds::MISS_STEP_NS +
              LowLatencyPacingPolicy::Thresholds::SLIP_STEP_NS);

    // Repeated misses cap at MAX_BACKOFF_NS.
    for (int i = 0; i < 20; ++i) {
        policy.NoteDisplayed(11 * MS, true, true);
    }
    CHECK(policy.MissBackoffNs() == LowLatencyPacingPolicy::Thresholds::MAX_BACKOFF_NS);

    // CALM_FRAMES consecutive on-time frames decay backoff by CALM_DECAY_NS.
    for (u32 i = 0; i < LowLatencyPacingPolicy::Thresholds::CALM_FRAMES; ++i) {
        policy.NoteDisplayed(11 * MS, true, false);
    }
    CHECK(policy.MissBackoffNs() ==
          LowLatencyPacingPolicy::Thresholds::MAX_BACKOFF_NS -
              LowLatencyPacingPolicy::Thresholds::CALM_DECAY_NS);

    // Fallback path (no margin reports) clamps fallback minimum lead cleanly.
    policy.Reset();
    CHECK(policy.SampleCount() == 0);
    CHECK(policy.MissBackoffNs() == 0);
    const auto fallback = policy.ComputeTargets(PERIOD_NS, PERIOD_NS, false, 20 * MS, 2 * MS);
    // Clamped min (8.33 + 2.0 = 10.33 ms) + work (2 ms) + margin (2 ms) = ~14.33 ms (< 1.5 frames).
    CHECK(fallback.wanted_lead_ns < 15 * MS);
    CHECK(fallback.wanted_lead_ns > 13 * MS);
}

TEST_CASE("FrontBufferPacingPolicy: eligibility, porch width, and rejection guards",
          "[video_core][low_latency][front_buffer]") {
    using Policy = VideoCore::FrontBufferPacingPolicy;
    Policy policy;
    constexpr s64 MS = 1'000'000;
    constexpr s64 PERIOD_60HZ = 16'666'667;
    constexpr s64 PERIOD_120HZ = 8'333'333;

    const Policy::EligibilityInputs base{
        .enabled = true,
        .is_main_window = true,
        .is_vsync_enabled = true,
        .frame_limit_percent = 100.0,
        .active_period_ns = PERIOD_60HZ,
        .active_refresh_hz = 60.0,
        .max_supported_refresh_hz = 120.0,
        .platform_supported = true,
    };

    // 120 Hz panel running at 60 Hz: ~8.33 ms transfer + 0.7 ms guard = ~9.03 ms safe_start,
    // 16.67 - 2.2 ms = ~14.47 ms safe_end -> ~5.4 ms tear-free idle window.
    const auto ok_120 = policy.EvaluateEligibility(base);
    REQUIRE(ok_120.allow);
    CHECK(ok_120.safe_start_ns == PERIOD_60HZ / 2 + Policy::Thresholds::TRANSFER_GUARD_NS);
    CHECK(ok_120.safe_end_ns == PERIOD_60HZ - Policy::Thresholds::END_MARGIN_NS);
    CHECK(ok_120.safe_end_ns - ok_120.safe_start_ns >= Policy::Thresholds::MIN_IDLE_WINDOW_NS);

    // 144 Hz panel running at 60 Hz gets an even wider idle porch (~6.94 ms + 0.7 ms = ~7.64 ms).
    auto in_144 = base;
    in_144.max_supported_refresh_hz = 144.0;
    const auto ok_144 = policy.EvaluateEligibility(in_144);
    REQUIRE(ok_144.allow);
    CHECK(ok_144.safe_start_ns < ok_120.safe_start_ns);

    // Reject 120 Hz active mode on a 120 Hz panel (0.63 ms idle porch < copy duration).
    auto active_120 = base;
    active_120.active_period_ns = PERIOD_120HZ;
    active_120.active_refresh_hz = 120.0;
    CHECK_FALSE(policy.EvaluateEligibility(active_120).allow);

    // Reject 60 Hz-max panel at 60 Hz (ratio 1.0 < 1.8 -> no half-frame blanking porch).
    auto max_60 = base;
    max_60.max_supported_refresh_hz = 60.0;
    CHECK_FALSE(policy.EvaluateEligibility(max_60).allow);

    // Reject 90 Hz panel at 60 Hz (ratio 1.5 < 1.8).
    auto max_90 = base;
    max_90.max_supported_refresh_hz = 90.0;
    CHECK_FALSE(policy.EvaluateEligibility(max_90).allow);

    // Reject disabled, secondary window, VSync off, turbo speed, unsupported platform, bad period.
    auto disabled = base;
    disabled.enabled = false;
    CHECK_FALSE(policy.EvaluateEligibility(disabled).allow);

    auto secondary = base;
    secondary.is_main_window = false;
    CHECK_FALSE(policy.EvaluateEligibility(secondary).allow);

    auto no_vsync = base;
    no_vsync.is_vsync_enabled = false;
    CHECK_FALSE(policy.EvaluateEligibility(no_vsync).allow);

    auto turbo = base;
    turbo.frame_limit_percent = 200.0;
    CHECK_FALSE(policy.EvaluateEligibility(turbo).allow);

    auto no_platform = base;
    no_platform.platform_supported = false;
    CHECK_FALSE(policy.EvaluateEligibility(no_platform).allow);

    auto slow_display = base;
    slow_display.active_period_ns = 30 * MS;
    CHECK_FALSE(policy.EvaluateEligibility(slow_display).allow);
}

TEST_CASE("FrontBufferPacingPolicy: phase scheduling, monotonic slots, margin, wrap fallback, and Reset",
          "[video_core][low_latency][front_buffer]") {
    using Policy = VideoCore::FrontBufferPacingPolicy;
    Policy policy;
    constexpr s64 MS = 1'000'000;
    constexpr s64 PERIOD = 16'666'667;
    constexpr s64 VSYNC0 = 100 * PERIOD;
    constexpr s64 SAFE_START = 9'033'333;
    constexpr s64 SAFE_END = 14'466'667;

    // 1. Inside active DSI transfer window (phase = 4 ms < 9.03 ms): sleeps to safe_start.
    const auto s_early =
        policy.ComputeCopySchedule(VSYNC0 + 4 * MS, VSYNC0, PERIOD, SAFE_START, SAFE_END);
    CHECK(s_early.sleep_until_ns == VSYNC0 + SAFE_START);
    CHECK(s_early.target_vsync_ns == VSYNC0 + PERIOD);
    CHECK_FALSE(s_early.deferred_for_monotonic_slot);

    // 2. Inside safe idle window (phase = 11 ms): zero sleep, targets current cycle's VSync.
    const auto s_mid =
        policy.ComputeCopySchedule(VSYNC0 + 11 * MS, VSYNC0, PERIOD, SAFE_START, SAFE_END);
    CHECK(s_mid.sleep_until_ns == VSYNC0 + 11 * MS);
    CHECK(s_mid.target_vsync_ns == VSYNC0 + PERIOD);

    // 3. Past safe_end (phase = 15.5 ms): defers to next cycle's safe_start so copy doesn't tear.
    const auto s_late =
        policy.ComputeCopySchedule(VSYNC0 + 15'500'000, VSYNC0, PERIOD, SAFE_START, SAFE_END);
    CHECK(s_late.sleep_until_ns == VSYNC0 + PERIOD + SAFE_START);
    CHECK(s_late.target_vsync_ns == VSYNC0 + 2 * PERIOD);

    // 4. True work margin adds back voluntary sleep minus PACER_WINDOW_CUSHION_NS.
    const s64 done_ns = VSYNC0 + 10'500'000;
    const s64 sleep_ns = 5 * MS;
    const auto fb = policy.RecordCopyComplete(done_ns, s_early.target_vsync_ns, sleep_ns,
                                              s_early.slot_index);
    CHECK_FALSE(fb.wrapped);
    CHECK_FALSE(fb.should_fallback);
    CHECK(fb.margin_ns == (VSYNC0 + PERIOD) - done_ns);
    CHECK(fb.effective_pacer_margin_ns ==
          fb.margin_ns + sleep_ns - Policy::Thresholds::PACER_WINDOW_CUSHION_NS);

    // 5. Monotonic VSync slot guard: a second frame arriving in the same VSync slot defers to +1.
    const auto s_dup =
        policy.ComputeCopySchedule(VSYNC0 + 12 * MS, VSYNC0, PERIOD, SAFE_START, SAFE_END);
    CHECK(s_dup.deferred_for_monotonic_slot);
    CHECK(s_dup.slot_index == s_early.slot_index + 1);
    CHECK(s_dup.sleep_until_ns == VSYNC0 + PERIOD + SAFE_START);

    // 6. Sustained wraps trigger automatic session fallback; clean frames decay wrap streak.
    for (u32 i = 0; i < Policy::Thresholds::MAX_CONSECUTIVE_WRAPS - 1; ++i) {
        const auto w = policy.RecordCopyComplete(VSYNC0 + (i + 2) * PERIOD + 1 * MS,
                                                 VSYNC0 + (i + 2) * PERIOD, 0,
                                                 s_early.slot_index + 2 + i);
        CHECK(w.wrapped);
        CHECK_FALSE(w.should_fallback);
    }
    // One clean frame decays the streak by 1.
    const auto clean = policy.RecordCopyComplete(VSYNC0 + 20 * PERIOD - 4 * MS,
                                                 VSYNC0 + 20 * PERIOD, 0,
                                                 s_early.slot_index + 20);
    CHECK_FALSE(clean.wrapped);
    CHECK_FALSE(clean.should_fallback);

    // Two more wraps reach MAX_CONSECUTIVE_WRAPS and disengage for the session.
    const auto w1 = policy.RecordCopyComplete(VSYNC0 + 21 * PERIOD + 1 * MS, VSYNC0 + 21 * PERIOD,
                                              0, s_early.slot_index + 21);
    CHECK_FALSE(w1.should_fallback);
    const auto w2 = policy.RecordCopyComplete(VSYNC0 + 22 * PERIOD + 1 * MS, VSYNC0 + 22 * PERIOD,
                                              0, s_early.slot_index + 22);
    CHECK(w2.should_fallback);
    CHECK(policy.IsDisengaged());

    // Disengaged policy rejects eligibility until Reset().
    const Policy::EligibilityInputs ok_in{
        .enabled = true,
        .is_main_window = true,
        .is_vsync_enabled = true,
        .frame_limit_percent = 100.0,
        .active_period_ns = PERIOD,
        .active_refresh_hz = 60.0,
        .max_supported_refresh_hz = 120.0,
        .platform_supported = true,
    };
    CHECK_FALSE(policy.EvaluateEligibility(ok_in).allow);

    policy.Reset();
    CHECK_FALSE(policy.IsDisengaged());
    CHECK(policy.EvaluateEligibility(ok_in).allow);
}

} // namespace
