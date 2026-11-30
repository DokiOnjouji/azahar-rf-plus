// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <string>
#include "common/common_types.h"

namespace Core {
class System;
}

/**
 * Profiling builds: what a game waits for and from where, for finding how it paces its frames.
 * For a number of VBlanks every wait, sleep, address arbitration, signal and service request of
 * the game's threads is written down with the thread, its priority, the VBlank and the time
 * into it, the game frame, and the return addresses on its stack that follow a call. The game's
 * code is written out once as well. Started from the frontend (debug.azahar.wait_trace on
 * Android); compiled out of other builds.
 */
namespace Kernel::WaitTrace {

#ifdef CITRA_ENABLE_TRACE_MARKERS

/// Starts a trace of `vblanks` VBlanks, written to `dir`/wait-trace.txt; the game's code to
/// `dir`/code-<title id>-<segment>-<address>.bin. Emulation thread, between stretches of
/// emulated time.
void Start(Core::System& system, u32 vblanks, const std::string& dir);

/// Whether a trace is under way
bool Active();

/// A VBlank: the trace ends after as many as it was started for. Emulation thread.
void NoteVBlank(Core::System& system);

/// One entry: `kind` and `details` of what the thread running now does (from a service call)
void Record(Core::System& system, const char* kind, const std::string& details);

#else

inline bool Active() {
    return false;
}
inline void NoteVBlank(Core::System&) {}
inline void Record(Core::System&, const char*, const std::string&) {}

#endif

} // namespace Kernel::WaitTrace
