// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <string>

namespace Core::NCE {

/**
 * Whether native code execution is to be tried in the session about to start: asked for (the
 * setting, with the JIT on), possible here (Android on arm64 whose processor runs 32-bit ARM
 * code, as `ro.product.cpu.abilist32` says), and the runner is in the app. Whether it then runs
 * is up to the runner's start (Session::Start).
 */
bool NativeExecutionWanted();

/// Where the runner is: beside this library, or empty where there is none
std::string RunnerPath();

/// The host's processors that can run 32-bit ARM code, a bit each: on some hosts only some can
/// (Snapdragon 8 Gen 1 and 2: not the Cortex-X2/X3 and A715), as the kernel's
/// /sys/devices/system/cpu/aarch32_el0 lists them; all of them where it has no such list
unsigned Aarch32CoreMask();

/// For the runner's thread: of the host processors that can run 32-bit code (Aarch32CoreMask),
/// those faster than the slowest of them, a bit each. Where that leaves fewer than two, all
/// that can; 0 (no need to hold the thread anywhere) where those are all of them.
///
/// Not the fastest cluster alone, where that is one processor: a Qualcomm kernel's core control
/// takes an idle prime core out of use, and the kernel then drops for good the affinity of a
/// thread held to it alone ("no longer affine to cpu7"), at the runner's start or after it slept.
unsigned RunnerCoreMask();

/// A number of native code execution's that a profiling build lets a test set without a new
/// build: `adb shell setprop debug.azahar.nce_NAME N` (0x for hexadecimal), read when asked for
/// (once a session where the caller keeps it). `fallback` everywhere else, and where the
/// property is not set.
long Tunable(const char* name, long fallback);

} // namespace Core::NCE
