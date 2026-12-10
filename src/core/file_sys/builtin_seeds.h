// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <cstddef>
#include <optional>
#include "common/common_types.h"
#include "core/file_sys/seed_db.h"

namespace FileSys {

/**
 * Looks up a title seed in the seed database that is built into the emulator.
 * @param title_id Title ID of the seed to look up.
 * @return The seed data, or std::nullopt if the built-in database has no seed for this title.
 */
std::optional<Seed::Data> GetBuiltInSeed(u64 title_id);

/// Number of seeds contained in the built-in seed database.
std::size_t GetBuiltInSeedCount();

} // namespace FileSys
