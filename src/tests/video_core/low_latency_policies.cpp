// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <cmath>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "core/heuristics/auto_frame_delay_policy.h"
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

} // namespace
