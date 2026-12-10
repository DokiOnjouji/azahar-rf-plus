// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <catch2/catch_test_macros.hpp>
#include "core/file_sys/builtin_seeds.h"

namespace FileSys {

TEST_CASE("BuiltInSeeds", "[core][file_sys]") {
    // The seed database that is built into the emulator must contain the seeds of the eShop
    // titles that are encrypted with seed crypto.
    REQUIRE(GetBuiltInSeedCount() > 1000);

    // 000400000007A400 is one of the titles that has a seed.
    const auto seed = GetBuiltInSeed(0x000400000007A400ULL);
    REQUIRE(seed.has_value());
    REQUIRE(seed->at(0) == 0x12);
    REQUIRE(seed->at(15) == 0xae);

    // Unknown titles have no seed.
    REQUIRE(!GetBuiltInSeed(0x0004000000000000ULL).has_value());
}

} // namespace FileSys
