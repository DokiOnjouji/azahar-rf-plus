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

TEST_CASE("AutoFrameDelayPolicy: Run-Ahead min_work_budget reserves rollback headroom and aligns handover",
          "[core][video_core][low_latency][run_ahead]") {
    AutoFrameDelayPolicy policy;
    constexpr s64 PERIOD_US = 16'667;
    constexpr s64 ROLLBACK_BUDGET_US = 12'000;
    s64 clock_us = 100'000;

    // Inactive min_work_budget_us -> handover align is 0.
    const auto base = policy.ComputeSleep(AutoFrameDelayPolicy::Input{
        .now_us = clock_us,
        .emulated_dt_us = PERIOD_US,
        .sleep_scale = 1.0,
        .actual_work_us = 4'500,
        .actual_cpu_us = 4'500,
        .max_lag_us = 25'000,
        .vsync_enabled = true,
        .pacing_active = true,
        .min_work_budget_us = 0,
    });
    CHECK(policy.ComputeHandoverAlignUs(clock_us + base.sleep_us + 4'500) == 0);
    clock_us += base.sleep_us + 4'500;

    // Activate Run-Ahead rollback headroom (12 ms): wake early, align calm frames to deadline,
    // and let 10.5 ms rollback frames finish on time with zero deadline misses.
    s64 last_handover = clock_us;
    for (int f = 0; f < 12; ++f) {
        const s64 work_us = (f % 3 == 1) ? 10'500 : 4'500;
        const auto dec = policy.ComputeSleep(AutoFrameDelayPolicy::Input{
            .now_us = clock_us,
            .emulated_dt_us = PERIOD_US,
            .sleep_scale = 1.0,
            .actual_work_us = work_us,
            .actual_cpu_us = work_us,
            .max_lag_us = 25'000,
            .vsync_enabled = true,
            .pacing_active = true,
            .min_work_budget_us = ROLLBACK_BUDGET_US,
        });
        CHECK(dec.predicted_work_us >= ROLLBACK_BUDGET_US);
        clock_us += dec.sleep_us;

        // Next frame runs (calm 4.5 ms or rollback 10.5 ms) and aligns handover to deadline.
        const s64 next_work_us = ((f + 1) % 3 == 1) ? 10'500 : 4'500;
        clock_us += next_work_us;
        const s64 align_us = policy.ComputeHandoverAlignUs(clock_us, next_work_us);
        if (f > 0) {
            CHECK(dec.sleep_us + next_work_us + align_us <= PERIOD_US);
        }
        clock_us += align_us;
        const s64 handover_dt = clock_us - last_handover;
        last_handover = clock_us;
        if (f > 0) {
            // Every calm and rollback handover stays locked within +-1 ms of 16.67 ms.
            CHECK(handover_dt >= PERIOD_US - 1'000);
            CHECK(handover_dt <= PERIOD_US + 1'000);
        }
    }
    CHECK(policy.OverrunBackoffUs() == 0);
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

TEST_CASE("FrontBufferPacingPolicy: primary & secondary eligibility, porch width, and rejection guards",
          "[video_core][low_latency][front_buffer]") {
    using Policy = VideoCore::FrontBufferPacingPolicy;
    Policy policy;
    constexpr s64 MS = 1'000'000;
    constexpr s64 PERIOD_60HZ = 16'666'667;
    constexpr s64 PERIOD_120HZ = 8'333'333;

    const Policy::EligibilityInputs base{
        .enabled = true,
        .is_main_window = true,
        .is_low_refresh_rate = false,
        .is_vsync_enabled = true,
        .frame_limit_percent = 100.0,
        .active_period_ns = PERIOD_60HZ,
        .active_refresh_hz = 60.0,
        .max_supported_refresh_hz = 120.0,
        .platform_supported = true,
    };

    // 120 Hz panel running at 60 Hz: ~8.33 ms transfer + 0.7 ms guard = ~9.03 ms safe_start,
    // 16.67 - 1.8 ms = ~14.87 ms safe_end -> ~5.8 ms tear-free idle window.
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

    // Reject disabled, low-refresh-rate mode, VSync off, turbo speed, unsupported platform, bad period.
    auto disabled = base;
    disabled.enabled = false;
    CHECK_FALSE(policy.EvaluateEligibility(disabled).allow);

    auto low_rr = base;
    low_rr.is_low_refresh_rate = true;
    CHECK_FALSE(policy.EvaluateEligibility(low_rr).allow);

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

    // Secondary 120 Hz panel at 60 Hz with 320x240 bottom screen: accepted with TX_DONE-anchored
    // porch [SECONDARY_START_GUARD_NS .. idle_porch_ns - SECONDARY_END_MARGIN_NS].
    auto sec = base;
    sec.is_main_window = false;
    sec.src_width = 320;
    sec.src_height = 240;
    const auto ok_sec = policy.EvaluateEligibility(sec);
    REQUIRE(ok_sec.allow);
    CHECK(ok_sec.safe_start_ns == Policy::Thresholds::SECONDARY_START_GUARD_NS);
    CHECK(ok_sec.safe_end_ns == ok_sec.idle_porch_ns - Policy::Thresholds::SECONDARY_END_MARGIN_NS);
    CHECK(ok_sec.safe_end_ns - ok_sec.safe_start_ns >= Policy::Thresholds::MIN_IDLE_WINDOW_NS);

    // Secondary up to MAX_SECONDARY_CPU_COPY_PIXELS (1280x960) is accepted; larger external
    // secondary surfaces (e.g. 1920x1080) gracefully fall back to swapchain FIFO.
    auto sec_max = sec;
    sec_max.src_width = 1280;
    sec_max.src_height = 960;
    CHECK(policy.EvaluateEligibility(sec_max).allow);

    auto sec_oversized = sec;
    sec_oversized.src_width = 1920;
    sec_oversized.src_height = 1080;
    CHECK_FALSE(policy.EvaluateEligibility(sec_oversized).allow);

    // Secondary on a 60 Hz-max panel or active 120 Hz mode is rejected cleanly.
    auto sec_60max = sec;
    sec_60max.max_supported_refresh_hz = 60.0;
    CHECK_FALSE(policy.EvaluateEligibility(sec_60max).allow);

    auto sec_120act = sec;
    sec_120act.active_period_ns = PERIOD_120HZ;
    sec_120act.active_refresh_hz = 120.0;
    CHECK_FALSE(policy.EvaluateEligibility(sec_120act).allow);
}

TEST_CASE("FrontBufferPacingPolicy: phase scheduling, crystal-drift slot tracking, wrap fallback, and Reset",
          "[video_core][low_latency][front_buffer]") {
    using Policy = VideoCore::FrontBufferPacingPolicy;
    Policy policy;
    constexpr s64 MS = 1'000'000;
    constexpr s64 PERIOD = 16'666'667;
    constexpr s64 VSYNC0 = 100 * PERIOD;
    constexpr s64 SAFE_START = 9'033'333;
    constexpr s64 SAFE_END = 14'866'667;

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
    const auto fb = policy.RecordCopyComplete(done_ns, s_early.target_vsync_ns, sleep_ns);
    CHECK_FALSE(fb.wrapped);
    CHECK_FALSE(fb.should_fallback);
    CHECK(fb.margin_ns == (VSYNC0 + PERIOD) - done_ns);
    CHECK(fb.effective_pacer_margin_ns ==
          fb.margin_ns + sleep_ns - Policy::Thresholds::PACER_WINDOW_CUSHION_NS);

    // 5. Monotonic VSync slot guard: a second frame arriving in the same VSync slot defers to +1.
    const auto s_dup =
        policy.ComputeCopySchedule(VSYNC0 + 12 * MS, VSYNC0, PERIOD, SAFE_START, SAFE_END);
    CHECK(s_dup.deferred_for_monotonic_slot);
    CHECK(s_dup.target_vsync_ns == s_early.target_vsync_ns + PERIOD);
    CHECK(s_dup.sleep_until_ns == VSYNC0 + PERIOD + SAFE_START);

    // 6. Crystal-drift immunity: 3,000 consecutive real-crystal 16.656 ms refreshes evaluated
    //    against nominal 16.667 ms period must produce ZERO false monotonic-slot deferrals.
    policy.Reset();
    constexpr s64 REAL_CRYSTAL_PERIOD = 16'656'000;
    s64 hw_anchor = 1'000'000'000'000LL;
    u32 false_defers = 0;
    for (int f = 0; f < 3000; ++f) {
        const s64 now = hw_anchor + 11 * MS;
        const auto sched =
            policy.ComputeCopySchedule(now, hw_anchor, PERIOD, SAFE_START, SAFE_END);
        if (sched.deferred_for_monotonic_slot) {
            false_defers++;
        }
        const auto r = policy.RecordCopyComplete(now + 1 * MS, sched.target_vsync_ns, 0);
        REQUIRE_FALSE(r.wrapped);
        hw_anchor += REAL_CRYSTAL_PERIOD;
    }
    CHECK(false_defers == 0);

    // 7. Sustained wraps trigger automatic session fallback; clean frames decay wrap streak.
    policy.Reset();
    for (u32 i = 0; i < Policy::Thresholds::MAX_CONSECUTIVE_WRAPS - 1; ++i) {
        const auto w =
            policy.RecordCopyComplete(VSYNC0 + (i + 2) * PERIOD + 1 * MS, VSYNC0 + (i + 2) * PERIOD, 0);
        CHECK(w.wrapped);
        CHECK_FALSE(w.should_fallback);
    }
    // One clean frame decays the streak by 1.
    const auto clean =
        policy.RecordCopyComplete(VSYNC0 + 20 * PERIOD - 4 * MS, VSYNC0 + 20 * PERIOD, 0);
    CHECK_FALSE(clean.wrapped);
    CHECK_FALSE(clean.should_fallback);

    // Two more wraps reach MAX_CONSECUTIVE_WRAPS and disengage for the session.
    const auto w1 = policy.RecordCopyComplete(VSYNC0 + 21 * PERIOD + 1 * MS, VSYNC0 + 21 * PERIOD, 0);
    CHECK_FALSE(w1.should_fallback);
    const auto w2 = policy.RecordCopyComplete(VSYNC0 + 22 * PERIOD + 1 * MS, VSYNC0 + 22 * PERIOD, 0);
    CHECK(w2.should_fallback);
    CHECK(policy.IsDisengaged());

    // Disengaged policy rejects eligibility until Reset().
    const Policy::EligibilityInputs ok_in{
        .enabled = true,
        .is_main_window = true,
        .is_low_refresh_rate = false,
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

TEST_CASE("FrontBufferPacingPolicy: secondary CRTC release-fence clock lock, schedule, and timeout fallback",
          "[video_core][low_latency][front_buffer]") {
    using Policy = VideoCore::FrontBufferPacingPolicy;
    Policy policy;
    constexpr s64 MS = 1'000'000;
    constexpr s64 NOMINAL_60HZ = 16'666'667;
    constexpr s64 D3_TRUE_PERIOD = 16'602'000; // 60.23 Hz independent secondary oscillator

    // 1. Timeout fallback when a device's HWC never provides valid release-fence timestamps.
    bool saw_probe_10 = false;
    bool saw_probe_25 = false;
    bool saw_probe_40 = false;
    bool timed_out = false;
    for (u32 f = 1; f <= Policy::Thresholds::SECONDARY_CLOCK_LOCK_TIMEOUT_FRAMES; ++f) {
        const auto dec = policy.StepSecondaryFrame();
        if (f == 10) {
            saw_probe_10 = dec.send_probe;
        } else if (f == 25) {
            saw_probe_25 = dec.send_probe;
        } else if (f == 40) {
            saw_probe_40 = dec.send_probe;
        }
        if (f < Policy::Thresholds::SECONDARY_CLOCK_LOCK_TIMEOUT_FRAMES) {
            CHECK_FALSE(dec.timed_out_fallback);
        } else {
            timed_out = dec.timed_out_fallback;
        }
    }
    CHECK(saw_probe_10);
    CHECK(saw_probe_25);
    CHECK(saw_probe_40);
    CHECK(timed_out);
    CHECK(policy.IsDisengaged());

    // 2. Reset restores eligibility; valid release-fence probes lock onto true 16.602 ms period.
    policy.Reset();
    CHECK_FALSE(policy.IsDisengaged());
    CHECK_FALSE(policy.HasLockedSecondaryClock());

    const s64 t0 = 500'000'000'000LL;
    auto clk = policy.RecordSecondaryReleaseFence(t0, NOMINAL_60HZ);
    CHECK_FALSE(clk.locked); // First sample only anchors; needs a second sample to measure period.

    // Too-close gap (< MIN_SECONDARY_PROBE_REFRESHES) updates anchor but does not lock period.
    clk = policy.RecordSecondaryReleaseFence(t0 + 2 * D3_TRUE_PERIOD, NOMINAL_60HZ);
    CHECK_FALSE(clk.locked);

    // 15-frame probe locks immediately onto exact D3_TRUE_PERIOD.
    const s64 t1 = t0 + 17 * D3_TRUE_PERIOD;
    clk = policy.RecordSecondaryReleaseFence(t1, NOMINAL_60HZ);
    REQUIRE(clk.locked);
    CHECK(clk.anchor_ns == t1);
    CHECK(std::abs(clk.period_ns - D3_TRUE_PERIOD) <= 2'000);

    // Periodic 120-frame re-anchor stays locked and keeps running past timeout threshold.
    u32 periodic_probes = 0;
    for (u32 f = 1; f <= 250; ++f) {
        const auto dec = policy.StepSecondaryFrame();
        CHECK_FALSE(dec.timed_out_fallback);
        if (f >= Policy::Thresholds::SECONDARY_REANCHOR_INTERVAL_FRAMES && dec.send_probe) {
            periodic_probes++;
        }
    }
    CHECK(periodic_probes == 2); // Frames 120 and 240.

    // 3. Secondary copy schedule uses TX_DONE anchor and idle_porch_ns as cycle_end_offset_ns.
    const auto elig = policy.EvaluateEligibility({
        .enabled = true,
        .is_main_window = false,
        .is_low_refresh_rate = false,
        .is_vsync_enabled = true,
        .frame_limit_percent = 100.0,
        .active_period_ns = clk.period_ns,
        .active_refresh_hz = 1'000'000'000.0 / static_cast<double>(clk.period_ns),
        .max_supported_refresh_hz = 120.0,
        .platform_supported = true,
        .src_width = 320,
        .src_height = 240,
    });
    REQUIRE(elig.allow);

    // Arriving 0.4 ms after TX_DONE sleeps to SECONDARY_START_GUARD_NS (1.2 ms).
    const auto s_guard = policy.ComputeCopySchedule(
        t1 + 400'000, clk.anchor_ns, clk.period_ns, elig.safe_start_ns, elig.safe_end_ns,
        elig.idle_porch_ns);
    CHECK(s_guard.sleep_until_ns == t1 + Policy::Thresholds::SECONDARY_START_GUARD_NS);
    CHECK(s_guard.target_vsync_ns == t1 + elig.idle_porch_ns);

    // Finishing CPU memcpy 0.5 ms later lands cleanly before next TE (no wrap).
    const auto sec_fb = policy.RecordCopyComplete(
        s_guard.sleep_until_ns + 500'000, s_guard.target_vsync_ns,
        s_guard.sleep_until_ns - (t1 + 400'000));
    CHECK_FALSE(sec_fb.wrapped);
    CHECK_FALSE(sec_fb.should_fallback);
    CHECK(sec_fb.margin_ns > 5 * MS);

    // Arriving during active transfer (phase = 10 ms > safe_end ~7.3 ms) defers to next cycle's TX_DONE + 1.2 ms.
    const auto s_xfer = policy.ComputeCopySchedule(
        t1 + 10 * MS, clk.anchor_ns, clk.period_ns, elig.safe_start_ns, elig.safe_end_ns,
        elig.idle_porch_ns);
    CHECK(s_xfer.sleep_until_ns == t1 + clk.period_ns + Policy::Thresholds::SECONDARY_START_GUARD_NS);
    CHECK(s_xfer.target_vsync_ns == t1 + clk.period_ns + elig.idle_porch_ns);

    policy.Reset();
    CHECK_FALSE(policy.HasLockedSecondaryClock());
}

} // namespace
