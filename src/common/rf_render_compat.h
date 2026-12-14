// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Draw compatibility switches, ported from Azahar-RF-GP (BaruaBee), commit 30fa88001.
//
// RF skips some repeated draws as an optimisation. A few games depend on those draws being carried
// out: their characters flicker or ghost when the draws are dropped, and models or textures can
// disappear for a moment. Turning the optimisations off costs performance, so both switches are
// off by default and are read once, before the GPU is created.

#pragma once

namespace RFCompat {
// Written only at game startup, before launching the GPU threads.
inline bool keep_twin_draws{};
inline bool keep_all_draws{};

/// The repeated eye and repeated run rules are off when this is set.
inline bool KeepDraws() {
    return keep_all_draws;
}

/// The twin pass rule is off when this (or KeepDraws) is set.
inline bool KeepTwin() {
    return keep_twin_draws || keep_all_draws;
}
} // namespace RFCompat
