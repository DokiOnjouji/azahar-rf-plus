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
#include "core/file_sys/patch.h"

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

namespace FileSys::BundledMods {

namespace {

std::vector<u8> MakeIps(const std::vector<std::pair<u32, std::vector<u8>>>& records) {
    std::vector<u8> ips{'P', 'A', 'T', 'C', 'H'};
    for (const auto& [offset, bytes] : records) {
        ips.push_back(static_cast<u8>((offset >> 16) & 0xFF));
        ips.push_back(static_cast<u8>((offset >> 8) & 0xFF));
        ips.push_back(static_cast<u8>(offset & 0xFF));
        ips.push_back(static_cast<u8>((bytes.size() >> 8) & 0xFF));
        ips.push_back(static_cast<u8>(bytes.size() & 0xFF));
        ips.insert(ips.end(), bytes.begin(), bytes.end());
    }
    ips.push_back('E');
    ips.push_back('O');
    ips.push_back('F');
    return ips;
}

void WriteFile(const std::filesystem::path& path, const std::string& data) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out{path, std::ios::binary};
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

void WriteFile(const std::filesystem::path& path, const std::vector<u8>& data) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out{path, std::ios::binary};
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

struct TempModsDir {
    std::filesystem::path root;
    std::string saved_fps_mod;

    explicit TempModsDir(const char* tag)
        : root(std::filesystem::temp_directory_path() / tag),
          saved_fps_mod(Settings::values.fps_mod.GetValue()) {
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        SetRoot(root.string());
    }

    ~TempModsDir() {
        Settings::values.fps_mod.SetValue(saved_fps_mod);
        SetRoot({});
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

} // namespace

TEST_CASE("BundledMods::StateValueChanges handles overlapping IPS records", "[core][file_sys]") {
    TempModsDir env{"azahar_bundled_mods_overlap_test"};
    constexpr u64 TITLE_ID = 0x0004000000053F00ULL;

    // SHA-256 of 64 zero bytes
    constexpr const char* ZERO64_SHA256 =
        "f5a5fd42d16a20302798ef6ed309979b43003d2320d9f0e8ea9831a92759fb4b";
    std::vector<u8> base_code(64, 0);

    // Build an IPS patch where a later record overwrites bytes written by an earlier record
    // (mirroring SM3DL's sm3dl120.s layered over eur-port.ips).
    const auto ips = MakeIps({
        {0x04, {0x11, 0x22, 0x33, 0x44, 0x55, 0x66}},
        {0x06, {0xAA, 0xBB}},
    });

    const auto mod_dir = env.root / "0004000000053F00" / "fps60";
    WriteFile(mod_dir / "code.ips", ips);
    WriteFile(mod_dir / "mod.ini",
              std::string("[mod]\nname = 60 FPS\nfps = 60\nrefresh = 1\ncode_hash = ") +
                  ZERO64_SHA256 + "\nstate = [003E23E8]+5C 1 1 2\n");

    ExHeader_Header exheader{};

    // Apply the IPS patch just like NCCH loading does to obtain the modded state's codeset memory.
    std::vector<u8> modded_code = base_code;
    REQUIRE(Patch::ApplyIpsPatch(ips, modded_code) == Loader::ResultStatus::Success);
    REQUIRE(modded_code[0x04] == 0x11);
    REQUIRE(modded_code[0x06] == 0xAA);
    REQUIRE(modded_code[0x07] == 0xBB);
    REQUIRE(modded_code[0x08] == 0x55);

    // Boot WITHOUT the mod and load a save state created WITH the mod:
    // StateValueChanges must recognize the overlapping IPS patch in modded_code and restore 1 -> 2.
    Settings::values.fps_mod.SetValue("");
    const auto use_off = Begin(TITLE_ID, exheader, base_code);
    REQUIRE_FALSE(use_off.active);

    const auto changes_off = StateValueChanges(modded_code);
    REQUIRE(changes_off.size() == 1);
    CHECK(changes_off[0].place == Place{0x003E23E8, true, 0x5C, 1});
    CHECK_FALSE(changes_off[0].absolute);
    CHECK_FALSE(changes_off[0].put_in);
    CHECK(changes_off[0].from == std::vector<u32>{1});
    CHECK(changes_off[0].to == 2);

    // Boot WITH the mod and load the same modded save state: no change needed.
    Settings::values.fps_mod.SetValue("fps60");
    const auto use_on = Begin(TITLE_ID, exheader, base_code);
    REQUIRE(use_on.active);
    CHECK(StateValueChanges(modded_code).empty());

    // Boot WITH the mod and load an unmodded save state: change 2 -> 1.
    const auto changes_on = StateValueChanges(base_code);
    REQUIRE(changes_on.size() == 1);
    CHECK(changes_on[0].place == Place{0x003E23E8, true, 0x5C, 1});
    CHECK(changes_on[0].put_in);
    CHECK(changes_on[0].from == std::vector<u32>{2});
    CHECK(changes_on[0].to == 1);
}

TEST_CASE("BundledMods::StateValueChanges conditional rule works across mod revisions",
          "[core][file_sys]") {
    TempModsDir env{"azahar_bundled_mods_cond_test"};
    constexpr u64 TITLE_ID = 0x0004000000053F00ULL;
    constexpr const char* ZERO64_SHA256 =
        "f5a5fd42d16a20302798ef6ed309979b43003d2320d9f0e8ea9831a92759fb4b";
    std::vector<u8> base_code(64, 0);

    const auto ips = MakeIps({{0x08, {0xDE, 0xAD, 0xBE, 0xEF}}});
    const auto mod_dir = env.root / "0004000000053F00" / "fps60";
    WriteFile(mod_dir / "code.ips", ips);
    WriteFile(mod_dir / "mod.ini",
              std::string("[mod]\nname = 60 FPS\nfps = 60\nrefresh = 1\ncode_hash = ") +
                  ZERO64_SHA256 +
                  "\nstate = [003E23E8]+5C 1 1 2 when [003E23E8]+5C 1 !0\n");

    ExHeader_Header exheader{};

    // Simulate a save state created by an older/different revision of the 60 FPS mod
    // whose code bytes do NOT match the current code.ips.
    std::vector<u8> older_mod_code = base_code;
    older_mod_code[0x08] = 0x42;

    // Disabling the mod must still restore [003E23E8]+5C to 2 whenever non-zero.
    Settings::values.fps_mod.SetValue("");
    Begin(TITLE_ID, exheader, base_code);
    const auto changes_off = StateValueChanges(older_mod_code);
    REQUIRE(changes_off.size() == 1);
    CHECK(changes_off[0].absolute);
    CHECK_FALSE(changes_off[0].put_in);
    CHECK(changes_off[0].place == Place{0x003E23E8, true, 0x5C, 1});
    CHECK(changes_off[0].to == 2);
    REQUIRE(changes_off[0].when.size() == 1);
    CHECK(changes_off[0].when[0].place == Place{0x003E23E8, true, 0x5C, 1});
    CHECK(changes_off[0].when[0].value == 0);
    CHECK_FALSE(changes_off[0].when[0].equal);

    // Enabling the mod must set [003E23E8]+5C to 1 whenever non-zero.
    Settings::values.fps_mod.SetValue("fps60");
    Begin(TITLE_ID, exheader, base_code);
    const auto changes_on = StateValueChanges(base_code);
    REQUIRE(changes_on.size() == 1);
    CHECK(changes_on[0].absolute);
    CHECK(changes_on[0].put_in);
    CHECK(changes_on[0].to == 1);
}

} // namespace FileSys::BundledMods
