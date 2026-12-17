// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <algorithm>
#include "common/common_types.h"

namespace VideoCore {

/// Pure-C++ policy governing direct Android ASurfaceControl + AHARDWAREBUFFER_USAGE_FRONT_BUFFER
/// scanout. Decides whether the active display mode provides a wide enough idle blanking porch to
/// copy a finished offscreen frame into the live front buffer tear-free, computes the phase-locked
/// copy schedule relative to the hardware VSync TE pulse, derives the true work margin for
/// FramePacer (excluding voluntary phase-sleep), and auto-disengages on sustained VSync wraps.
class FrontBufferPacingPolicy {
public:
    struct Thresholds {
        /// Minimum active VSync period (14.0 ms, ~71.4 Hz) required to engage direct front-buffer
        /// scanout. Active 90/120/144 Hz modes leave <1 ms between consecutive panel transfers
        /// (e.g. 0.63 ms on a 120 Hz Command Mode panel with 7.70 ms TransferTime), which is
        /// shorter than a full-screen GPU copy (~1.2-1.5 ms) and inevitably tears.
        static constexpr s64 MIN_ACTIVE_PERIOD_NS = 14'000'000;

        /// Maximum active VSync period (25.0 ms, 40 Hz) accepted as a valid display clock;
        /// rejects corrupt or idle-throttled display timing before computing phase modulo.
        static constexpr s64 MAX_ACTIVE_PERIOD_NS = 25'000'000;

        /// Minimum ratio (1.8x) of the panel's maximum supported refresh rate to its active
        /// refresh rate (e.g. a >=120 Hz panel running in 60 Hz mode). On both Command Mode and
        /// VFP-stretched Video Mode panels, operating at <= half the native link clock completes
        /// active pixel transfer in <= half a frame (~7.6-8.3 ms), leaving >=8 ms of idle porch
        /// for a tear-free copy; a 60 Hz-max panel at 60 Hz only has ~0.5-1.0 ms of blanking.
        static constexpr double MIN_MAX_TO_ACTIVE_RATIO = 1.8;

        /// Guard time (0.70 ms) added past the estimated active scanout/DSI transfer duration
        /// (period / ratio, e.g. 8.33 ms on a 120 Hz panel at 60 Hz -> ~9.03 ms safe start) so
        /// the GPU copy begins strictly after the display controller finishes reading the front
        /// buffer.
        static constexpr s64 TRANSFER_GUARD_NS = 700'000;

        /// Safety margin (2.20 ms) reserved before the next hardware VSync TE pulse so a
        /// ~1.2-1.5 ms standalone front-buffer copy plus foreign-queue release barrier always
        /// finishes before the next scanout/transfer begins.
        static constexpr s64 END_MARGIN_NS = 2'200'000;

        /// Minimum usable idle window width (3.00 ms) between safe_start and safe_end required
        /// to engage direct front-buffer scanout cleanly with headroom for frame-time jitter.
        static constexpr s64 MIN_IDLE_WINDOW_NS = 3'000'000;

        /// Cushion (1.50 ms) subtracted from the effective pacer margin so FramePacer +
        /// AutoFrameDelay center offscreen render completion in the middle of the tear-free idle
        /// window (~11-13 ms), absorbing +/-2.5 ms of GPU jitter with zero sleep and zero wraps.
        static constexpr s64 PACER_WINDOW_CUSHION_NS = 1'500'000;

        /// Number of consecutive frames whose front-buffer copy wraps past the target VSync TE
        /// pulse before the policy automatically disengages direct front-buffer scanout for the
        /// session and falls back to timed-FIFO VkSwapchainKHR presentation.
        static constexpr u32 MAX_CONSECUTIVE_WRAPS = 8;

        /// Minimum number of clean, non-wrapping frames required to decrement the consecutive-wrap
        /// counter by one, preventing intermittent oscillation from hiding persistent tearing.
        static constexpr u32 WRAP_DECAY_CLEAN_FRAMES = 1;
    };

    struct EligibilityInputs {
        bool enabled = false;
        bool is_main_window = false;
        bool is_vsync_enabled = true;
        double frame_limit_percent = 100.0;
        s64 active_period_ns = 0;
        double active_refresh_hz = 0.0;
        double max_supported_refresh_hz = 0.0;
        bool platform_supported = false;
    };

    struct EligibilityDecision {
        bool allow = false;
        s64 safe_start_ns = 0;
        s64 safe_end_ns = 0;
    };

    struct CopySchedule {
        s64 sleep_until_ns = 0;
        s64 target_cycle_base_ns = 0;
        s64 target_vsync_ns = 0;
        u64 slot_index = 0;
        bool deferred_for_monotonic_slot = false;
    };

    struct CompletionFeedback {
        s64 margin_ns = 0;
        s64 effective_pacer_margin_ns = 0;
        bool wrapped = false;
        bool should_fallback = false;
    };

    /// Pure eligibility and idle-window evaluation for the current display & emulator state.
    [[nodiscard]] EligibilityDecision EvaluateEligibility(const EligibilityInputs& in) const {
        if (disengaged_for_session || !in.enabled || !in.is_main_window || !in.is_vsync_enabled ||
            !in.platform_supported) {
            return {};
        }
        // Only engage at normal 100% speed; turbo/slowdown should use standard unpaced presentation.
        if (in.frame_limit_percent != 100.0) {
            return {};
        }
        if (in.active_period_ns < Thresholds::MIN_ACTIVE_PERIOD_NS ||
            in.active_period_ns > Thresholds::MAX_ACTIVE_PERIOD_NS) {
            return {};
        }
        if (in.active_refresh_hz <= 0.0 || in.max_supported_refresh_hz <= 0.0) {
            return {};
        }
        const double ratio = in.max_supported_refresh_hz / in.active_refresh_hz;
        if (ratio < Thresholds::MIN_MAX_TO_ACTIVE_RATIO) {
            return {};
        }

        // Active transfer takes ~period / ratio (e.g. 16.67 ms / 2.0 = 8.33 ms on a 120 Hz panel
        // running at 60 Hz; ~6.94 ms on a 144 Hz panel at 60 Hz). Cap ratio at 4.0 so exotic
        // panels still keep a conservative guard.
        const double bounded_ratio = std::min(ratio, 4.0);
        const s64 estimated_transfer_ns =
            static_cast<s64>(static_cast<double>(in.active_period_ns) / bounded_ratio);
        const s64 safe_start_ns = estimated_transfer_ns + Thresholds::TRANSFER_GUARD_NS;
        const s64 safe_end_ns = in.active_period_ns - Thresholds::END_MARGIN_NS;

        if (safe_end_ns - safe_start_ns < Thresholds::MIN_IDLE_WINDOW_NS) {
            return {};
        }

        return EligibilityDecision{
            .allow = true,
            .safe_start_ns = safe_start_ns,
            .safe_end_ns = safe_end_ns,
        };
    }

    /// Computes when to submit the standalone front-buffer copy so it lands strictly inside
    /// [safe_start_ns, safe_end_ns] of a monotonic hardware VSync cycle.
    [[nodiscard]] CopySchedule ComputeCopySchedule(s64 now_ns, s64 hw_vsync_ns, s64 period_ns,
                                                   s64 safe_start_ns, s64 safe_end_ns) const {
        CopySchedule out{};
        out.sleep_until_ns = now_ns;
        if (hw_vsync_ns <= 0 || period_ns <= 0) {
            return out;
        }

        const s64 diff = now_ns - hw_vsync_ns;
        const s64 k = diff >= 0 ? (diff / period_ns) : -((-diff + period_ns - 1) / period_ns);
        const s64 vsync_base = hw_vsync_ns + k * period_ns;
        const s64 phase_ns = now_ns - vsync_base;

        s64 target_cycle_base = vsync_base;
        s64 target_ns = now_ns;
        if (phase_ns < safe_start_ns) {
            target_ns = vsync_base + safe_start_ns;
        } else if (phase_ns > safe_end_ns) {
            target_cycle_base = vsync_base + period_ns;
            target_ns = target_cycle_base + safe_start_ns;
        }

        s64 target_vsync = target_cycle_base + period_ns;
        u64 slot_index = static_cast<u64>(target_vsync / period_ns);
        if (has_last_slot && slot_index <= last_slot_index) {
            const u64 advance = (last_slot_index + 1) - slot_index;
            target_cycle_base += static_cast<s64>(advance) * period_ns;
            target_vsync += static_cast<s64>(advance) * period_ns;
            target_ns = target_cycle_base + safe_start_ns;
            slot_index = last_slot_index + 1;
            out.deferred_for_monotonic_slot = true;
        }

        out.sleep_until_ns = std::max(now_ns, target_ns);
        out.target_cycle_base_ns = target_cycle_base;
        out.target_vsync_ns = target_vsync;
        out.slot_index = slot_index;
        return out;
    }

    /// Records copy completion against target_vsync_ns, computes the true work margin for
    /// FramePacer (adding back voluntary phase-sleep minus center-of-window cushion), and tracks
    /// sustained VSync wraps to trigger automatic fallback if needed.
    [[nodiscard]] CompletionFeedback RecordCopyComplete(s64 done_ns, s64 target_vsync_ns,
                                                        s64 sleep_ns, u64 slot_index) {
        CompletionFeedback fb{};
        if (target_vsync_ns <= 0) {
            return fb;
        }

        has_last_slot = true;
        last_slot_index = slot_index;

        const s64 raw_margin_ns = target_vsync_ns - done_ns;
        fb.margin_ns = std::max<s64>(0, raw_margin_ns);
        fb.wrapped = raw_margin_ns < 0;

        // Add back voluntary sleep spent waiting for the active transfer window so FramePacer
        // measures real CPU+GPU work rather than phase-wait time, and subtract the center-of-window
        // cushion so copies land mid-porch (~11-13 ms) with +/-2.5 ms jitter headroom.
        const s64 clamped_sleep_ns = std::max<s64>(0, sleep_ns);
        fb.effective_pacer_margin_ns =
            std::max<s64>(0, raw_margin_ns + clamped_sleep_ns - Thresholds::PACER_WINDOW_CUSHION_NS);

        if (fb.wrapped) {
            clean_streak = 0;
            if (++consecutive_wraps >= Thresholds::MAX_CONSECUTIVE_WRAPS) {
                disengaged_for_session = true;
            }
        } else {
            if (consecutive_wraps > 0 && ++clean_streak >= Thresholds::WRAP_DECAY_CLEAN_FRAMES) {
                consecutive_wraps--;
                clean_streak = 0;
            }
        }
        fb.should_fallback = disengaged_for_session;
        return fb;
    }

    [[nodiscard]] bool IsDisengaged() const noexcept {
        return disengaged_for_session;
    }

    /// Clears all session state (slot history, wrap counters, and fallback latch) on surface
    /// recreation, mode switch, reset, or save-state load.
    void Reset() {
        has_last_slot = false;
        last_slot_index = 0;
        consecutive_wraps = 0;
        clean_streak = 0;
        disengaged_for_session = false;
    }

private:
    bool has_last_slot = false;
    u64 last_slot_index = 0;
    u32 consecutive_wraps = 0;
    u32 clean_streak = 0;
    bool disengaged_for_session = false;
};

} // namespace VideoCore
