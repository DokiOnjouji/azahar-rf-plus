// Copyright Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <cryptopp/sha.h>
#include <fmt/format.h>
#include "common/settings.h"
#include "core/file_sys/bundled_mods.h"
#include "core/file_sys/ncch_container.h"

namespace {

constexpr u64 TITLE_ID = 0x0004000000125500;

std::string Sha256Hex(const u8* data, std::size_t size) {
    std::array<u8, CryptoPP::SHA256::DIGESTSIZE> digest;
    CryptoPP::SHA256().CalculateDigest(digest.data(), data, size);
    std::string hex;
    for (const u8 b : digest) {
        hex += fmt::format("{:02x}", b);
    }
    return hex;
}

std::string ExheaderHash(const ExHeader_Header& exheader) {
    std::array<u8, sizeof(ExHeader_Header)> bytes;
    std::memcpy(bytes.data(), &exheader, bytes.size());
    // The .bss size is left out: a mod raises it itself
    std::memset(bytes.data() + 0x3C, 0, sizeof(u32));
    return Sha256Hex(bytes.data(), bytes.size());
}

std::string CodeHash(const std::vector<u8>& code) {
    return Sha256Hex(code.data(), code.size());
}

/// A temporary folder with one mod ("fps60") of the given mod.ini text
class ModFixture {
public:
    explicit ModFixture(const std::string& ini) {
        const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        root = std::filesystem::temp_directory_path() / ("azahar_bundled_mods_" + unique);
        const auto folder = root / "0004000000125500" / "fps60";
        std::filesystem::create_directories(folder);
        std::ofstream file(folder / "mod.ini", std::ios::binary);
        file << ini;
        file.close();
        FileSys::BundledMods::SetRoot(root.string());
        Settings::values.fps_mod = std::string{"fps60"};
    }
    ~ModFixture() {
        Settings::values.fps_mod = std::string{};
        FileSys::BundledMods::SetForce(false);
        FileSys::BundledMods::SetRoot({});
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    ModFixture(const ModFixture&) = delete;
    ModFixture& operator=(const ModFixture&) = delete;

    std::filesystem::path root;
};

} // namespace

TEST_CASE("BundledMods matches a mod by its exheader or code hash", "[core]") {
    ExHeader_Header exheader{};
    const std::vector<u8> code{1, 2, 3, 4};
    const std::string header_hash = ExheaderHash(exheader);
    const std::string code_hash = CodeHash(code);

    SECTION("Exheader match") {
        ModFixture fixture{"[mod]\nname = 60 FPS\nrefresh = 2\nexheader = " + header_hash + "\n"};
        const auto mod = FileSys::BundledMods::Begin(TITLE_ID, exheader, code);
        CHECK(mod.active);
        CHECK(mod.name == "60 FPS");
        CHECK(FileSys::BundledMods::RefreshMultiplier() == 2);
        CHECK(FileSys::BundledMods::TakeNotice().empty());
    }

    SECTION("Code hash match") {
        ModFixture fixture{"[mod]\nname = 60 FPS\nrefresh = 1\ncode_hash = " + code_hash + "\n"};
        const auto mod = FileSys::BundledMods::Begin(TITLE_ID, exheader, code);
        CHECK(mod.active);
        CHECK(FileSys::BundledMods::RefreshMultiplier() == 1);
    }

    SECTION("A variant line matches too") {
        ModFixture fixture{"[mod]\nname = 60 FPS\nrefresh = 1\nvariant = " + header_hash +
                           " -\n"};
        const auto mod = FileSys::BundledMods::Begin(TITLE_ID, exheader, code);
        CHECK(mod.active);
    }
}

TEST_CASE("BundledMods leaves a mod for another version out, unless forced", "[core]") {
    ExHeader_Header exheader{};
    const std::vector<u8> code{1, 2, 3, 4};
    // A hash no game here has: as for a translated game whose code changed
    const std::string other = std::string(64, '0');
    const std::string ini =
        "[mod]\nname = 60 FPS\nrefresh = 2\nexheader = " + other + "\n";

    SECTION("Left out with a notice") {
        ModFixture fixture{ini};
        const auto mod = FileSys::BundledMods::Begin(TITLE_ID, exheader, code);
        CHECK_FALSE(mod.active);
        CHECK(FileSys::BundledMods::RefreshMultiplier() == 1);
        CHECK(FileSys::BundledMods::TakeNotice().find("was not used") != std::string::npos);
    }

    SECTION("Forced by the user") {
        ModFixture fixture{ini};
        FileSys::BundledMods::SetForce(true);
        const auto mod = FileSys::BundledMods::Begin(TITLE_ID, exheader, code);
        CHECK(mod.active);
        CHECK(mod.name == "60 FPS");
        CHECK(FileSys::BundledMods::RefreshMultiplier() == 2);
        CHECK(FileSys::BundledMods::TakeNotice().find("another version") != std::string::npos);
    }
}
