// Copyright Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <atomic>
#include <utility>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <cryptopp/sha.h>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "common/settings.h"
#include "core/file_sys/bundled_mods.h"
#include "core/file_sys/ncch_container.h"

namespace FileSys::BundledMods {

namespace {

std::mutex mutex;
std::string root;
std::string notice;
std::atomic<u32> refresh_multiplier{1};

/// Where in the extended header the .bss size is (left out of the header's check: the mod
/// raises it itself)
constexpr std::size_t BSS_SIZE_OFFSET = 0x3C;

/// A whole file of the app's own storage: read directly, not through FileUtil, which on Android
/// takes every path for one in the user's folder
bool ReadWholeFile(const std::string& path, std::string& out) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return false;
    }
    std::ostringstream contents;
    contents << file.rdbuf();
    out = contents.str();
    return true;
}

std::string Trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

/// The key = value lines of a mod.ini (comments after ';' or '#')
std::vector<std::pair<std::string, std::string>> ReadIni(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> values;
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        line = line.substr(0, line.find_first_of(";#"));
        const auto equals = line.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        values.emplace_back(Trim(line.substr(0, equals)), Trim(line.substr(equals + 1)));
    }
    return values;
}

std::string ExheaderHash(const ExHeader_Header& exheader) {
    std::array<u8, sizeof(ExHeader_Header)> bytes;
    std::memcpy(bytes.data(), &exheader, bytes.size());
    std::memset(bytes.data() + BSS_SIZE_OFFSET, 0, sizeof(u32));
    std::array<u8, CryptoPP::SHA256::DIGESTSIZE> digest;
    CryptoPP::SHA256().CalculateDigest(digest.data(), bytes.data(), bytes.size());
    std::string hex;
    for (const u8 b : digest) {
        hex += fmt::format("{:02x}", b);
    }
    return hex;
}

} // namespace

void SetRoot(std::string new_root) {
    std::scoped_lock lock{mutex};
    root = std::move(new_root);
    if (!root.empty() && root.back() != '/') {
        root += '/';
    }
}

Use Begin(u64 program_id, const ExHeader_Header& exheader) {
    std::scoped_lock lock{mutex};
    refresh_multiplier = 1;
    const std::string chosen = Settings::values.fps_mod.GetValue();
    if (chosen.empty() || root.empty()) {
        return {};
    }
    // (Updates are the game's title with 0xE in the high word: their header is another, so the
    // check below leaves the mod out for them)
    constexpr u64 UPDATE_MASK = 0x0000000e'00000000;
    const u64 title_id = (program_id & 0x000000ff'00000000) == UPDATE_MASK
                             ? program_id & ~UPDATE_MASK
                             : program_id;
    const std::string dir = fmt::format("{}{:016X}/{}/", root, title_id, chosen);
    std::string ini_text;
    if (!ReadWholeFile(dir + "mod.ini", ini_text)) {
        LOG_WARNING(Loader, "Built-in mod {} chosen for {:016X} is not there", chosen, title_id);
        return {};
    }
    std::string name = chosen;
    std::string expected;
    u32 bss = 0;
    u32 refresh = 1;
    for (const auto& [key, value] : ReadIni(ini_text)) {
        if (key == "name") {
            name = value;
        } else if (key == "exheader") {
            expected = value;
        } else if (key == "bss") {
            bss = static_cast<u32>(std::stoul(value, nullptr, 0));
        } else if (key == "refresh") {
            refresh = std::clamp<u32>(static_cast<u32>(std::stoul(value, nullptr, 0)), 1, 2);
        }
    }
    const std::string actual = ExheaderHash(exheader);
    if (expected.empty() || actual != expected) {
        LOG_WARNING(Loader,
                    "Built-in mod {} ({}) left out: made for another version of {:016X} "
                    "(header {}, the mod's {})",
                    chosen, name, title_id, actual, expected);
        notice = fmt::format("{} was not used: it is for another version of this game "
                             "(region, revision or update data).",
                             name);
        return {};
    }
    Use use;
    use.active = true;
    use.name = name;
    use.bss_size = bss;
    std::string ips;
    if (ReadWholeFile(dir + "code.ips", ips) && !ips.empty()) {
        use.ips.assign(ips.begin(), ips.end());
    }
    refresh_multiplier = refresh;
    LOG_INFO(Loader, "Built-in mod {} ({}) for {:016X}: code patch {} bytes, .bss 0x{:X}, {} Hz",
             chosen, name, title_id, use.ips.size(), bss, 60 * refresh);
    return use;
}

u32 RefreshMultiplier() {
    return refresh_multiplier.load(std::memory_order_relaxed);
}

std::string TakeNotice() {
    std::scoped_lock lock{mutex};
    return std::exchange(notice, {});
}

void AddNotice(std::string text) {
    std::scoped_lock lock{mutex};
    notice = std::move(text);
}

} // namespace FileSys::BundledMods
