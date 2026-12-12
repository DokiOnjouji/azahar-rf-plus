// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include "common/font_profiles.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string_view>
#include "common/file_util.h"
#include "common/logging/log.h"

namespace FontProfiles {

namespace {

constexpr std::string_view kProfilesFolder = "fonts/";
constexpr std::string_view kSelectionFile = "current.txt";

// Files that are checked inside a profile folder before the folder is scanned for a font.
constexpr std::array<std::string_view, 4> kFontFileNames = {"sysdata/shared_font.bin",
                                                            "shared_font.bin", "font.bin",
                                                            "fonts/shared_font.bin"};
// Folders inside a profile that are searched when the profile does not have a font at its top.
constexpr std::array<std::string_view, 3> kFontFolders = {"sysdata/", "fonts/", ""};
// Extensions that count as a font.
constexpr std::array<std::string_view, 4> kFontFileExtensions = {".bcfnt", ".bcfnt.lz", ".cfnt",
                                                                 ".lz"};
// A font file is bigger than this; smaller files in a profile folder are not fonts.
constexpr u64 kSmallestFontFile = 0x4000;

/// The user directory with a trailing separator, so paths can be concatenated directly. On Android
/// the user directory is "/", because paths are resolved against the SAF folder the user picked.
std::string UserDirectory() {
    std::string path = FileUtil::GetUserPath(FileUtil::UserPath::UserDir);
    if (path.empty()) {
        return "/";
    }
    if (path.back() != '/' && path.back() != '\\') {
        path.push_back('/');
    }
    return path;
}

bool EndsWith(std::string_view value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

/// A font is the APT format (0x80 byte header followed by CFNT/CFNU), a bare BCFNT, or LZ11 data.
/// A file that is large enough and named like a font is accepted as well: the loader reports why a
/// file cannot be used, and being strict here would hide profiles that are actually fine.
bool LooksLikeFont(const std::string& path) {
    FileUtil::IOFile file(path, "rb");
    if (!file.IsOpen()) {
        return false;
    }
    const u64 size = file.GetSize();
    std::array<u8, 0x84> head{};
    const std::size_t read = file.ReadBytes(head.data(), head.size());
    if (read >= 4) {
        // "CFNT" is the BCFNT magic; fonts dumped from memory carry "CFNU" instead.
        if (std::memcmp(head.data(), "CFNT", 4) == 0 || std::memcmp(head.data(), "CFNU", 4) == 0) {
            return true;
        }
        if (read >= 0x84 && (std::memcmp(head.data() + 0x80, "CFNT", 4) == 0 ||
                             std::memcmp(head.data() + 0x80, "CFNU", 4) == 0)) {
            return true;
        }
        // LZ11 compressed font data
        if (head[0] == 0x11) {
            return true;
        }
    }
    if (size < kSmallestFontFile) {
        return false;
    }
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("font") != std::string::npos) {
        return true;
    }
    for (const auto extension : kFontFileExtensions) {
        if (EndsWith(lower, extension)) {
            return true;
        }
    }
    return false;
}

/// Font file of a folder (with a trailing separator), or an empty string.
std::string FindFontFileIn(const std::string& directory) {
    for (const auto name : kFontFileNames) {
        const std::string candidate = directory + std::string(name);
        if (FileUtil::Exists(candidate) && LooksLikeFont(candidate)) {
            return candidate;
        }
    }

    for (const auto folder : kFontFolders) {
        const std::string root = directory + std::string(folder);
        std::string found;
        u64 entries = 0;
        FileUtil::ForeachDirectoryEntry(
            &entries, root, [&found](u64*, const std::string& dir, const std::string& name) {
                if (!found.empty()) {
                    return false;
                }
                const std::string candidate = dir + name;
                if (!FileUtil::Exists(candidate) || FileUtil::IsDirectory(candidate)) {
                    return true;
                }
                if (LooksLikeFont(candidate)) {
                    found = candidate;
                    return false;
                }
                return true;
            });
        if (!found.empty()) {
            return found;
        }
        if (folder.empty()) {
            break;
        }
    }
    return {};
}

} // namespace

namespace {

/// Describes the folder layout to whoever opens the fonts directory with a file manager.
constexpr std::string_view kReadMe = R"(Font profiles
=============

Put a font pack in a folder of its own here, for example:

  fonts/MyFont/sysdata/shared_font.bin    0x80 byte header + CFNT/CFNU, as dumped from APT
  fonts/MyFont/shared_font.bin            the same, without the sysdata level
  fonts/MyFont/font.bin                   a bare BCFNT, or LZ11 compressed data
  fonts/MyFont/*.bcfnt                    a bare BCFNT
  fonts/MyFont/*.bcfnt.lz                 an LZ11 compressed BCFNT

Then pick the folder in Settings -> General -> Font profile. The list is rebuilt
every time the settings are opened, so a new folder shows up right away.

Font packs that were put directly in the user folder are still found, so packs
that were already set up that way keep working.
)";

/// Writes the explanation above into the fonts folder, once.
void WriteReadMe(const std::string& directory) {
    const std::string path = directory + "README.txt";
    if (FileUtil::Exists(path)) {
        return;
    }
    FileUtil::IOFile file(path, "wb");
    if (file.IsOpen()) {
        file.WriteBytes(kReadMe.data(), kReadMe.size());
    }
}

} // namespace

std::string GetProfilesDirectory() {
    const std::string path = UserDirectory() + std::string(kProfilesFolder);
    // The user directory itself exists by the time this is called, so the folder is created with a
    // single call: CreateFullPath asks for the creation of an empty name first when the path starts
    // with a separator, which the Android frontend does not expect.
    if (!FileUtil::IsDirectory(path)) {
        FileUtil::CreateDir(path);
    }
    WriteReadMe(path);
    return path;
}

std::string GetSelectionFile() {
    return GetProfilesDirectory() + std::string(kSelectionFile);
}

std::vector<std::string> ListProfiles() {
    std::vector<std::string> profiles;

    // Profiles are folders that hold a font, either in <user>/fonts/ or directly in the user
    // directory (which is how existing font packs are laid out).
    const auto scan = [&profiles](const std::string& root) {
        if (root.empty() || !FileUtil::IsDirectory(root)) {
            return;
        }
        u64 entries = 0;
        FileUtil::ForeachDirectoryEntry(
            &entries, root, [&profiles](u64*, const std::string& dir, const std::string& name) {
                const std::string candidate = dir + name;
                if (!FileUtil::IsDirectory(candidate)) {
                    return true;
                }
                const std::string font = FindFontFileIn(candidate + "/");
                if (!font.empty()) {
                    LOG_INFO(Common_Filesystem, "Font profile '{}': {}", name, font);
                    profiles.emplace_back(name);
                }
                return true;
            });
    };
    scan(GetProfilesDirectory());
    scan(UserDirectory());

    std::sort(profiles.begin(), profiles.end());
    profiles.erase(std::unique(profiles.begin(), profiles.end()), profiles.end());
    LOG_INFO(Common_Filesystem, "Found {} font profile(s) in '{}'", profiles.size(),
             UserDirectory());
    return profiles;
}

std::string GetProfileDirectory(const std::string& name) {
    if (name.empty()) {
        return {};
    }

    const std::string candidates[] = {GetProfilesDirectory() + name + "/",
                                      UserDirectory() + name + "/"};
    for (const auto& candidate : candidates) {
        if (!FileUtil::IsDirectory(candidate)) {
            continue;
        }
        if (!FindFontFileIn(candidate).empty()) {
            return candidate;
        }
    }
    return {};
}

std::optional<std::string> GetProfileFontFile(const std::string& name) {
    const std::string directory = GetProfileDirectory(name);
    if (directory.empty()) {
        return std::nullopt;
    }
    const std::string font = FindFontFileIn(directory);
    if (font.empty()) {
        return std::nullopt;
    }
    return font;
}

std::string GetSelectedProfile() {
    FileUtil::IOFile file(GetSelectionFile(), "rb");
    if (!file.IsOpen()) {
        return {};
    }

    std::string name;
    name.resize(static_cast<std::size_t>(file.GetSize()));
    const std::size_t read = file.ReadBytes(name.data(), name.size());
    name.resize(read);

    while (!name.empty() && (name.back() == '\n' || name.back() == '\r' || name.back() == ' ')) {
        name.pop_back();
    }
    while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) {
        name.erase(name.begin());
    }
    return name;
}

bool SetSelectedProfile(const std::string& name) {
    const std::string path = GetSelectionFile();
    if (name.empty()) {
        if (!FileUtil::Exists(path)) {
            return true;
        }
        return FileUtil::Delete(path);
    }

    FileUtil::IOFile file(path, "wb");
    if (!file.IsOpen()) {
        LOG_ERROR(Common_Filesystem, "Could not write the font profile selection to {}", path);
        return false;
    }
    LOG_INFO(Common_Filesystem, "Font profile set to '{}'", name);
    return file.WriteBytes(name.data(), name.size()) == name.size();
}

std::optional<std::string> GetSelectedFontFile() {
    const std::string selected = GetSelectedProfile();
    if (selected.empty()) {
        return std::nullopt;
    }
    auto font = GetProfileFontFile(selected);
    if (!font) {
        LOG_WARNING(Common_Filesystem, "The selected font profile '{}' has no usable font file",
                    selected);
    }
    return font;
}

namespace {

constexpr std::string_view kPerGameSection = "Core";
constexpr std::string_view kProfileKey = "font_profile";

/// The ini of one game, the same file the rest of the per-game settings live in.
std::string PerGameConfigPath(u64 title_id) {
    if (title_id == 0) {
        return {};
    }
    std::ostringstream name;
    name << std::uppercase << std::hex << std::setw(16) << std::setfill('0') << title_id;
    return FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir) + "custom/" + name.str() + ".ini";
}

std::vector<std::string> ReadLines(const std::string& path) {
    std::vector<std::string> lines;
    FileUtil::IOFile file(path, "rb");
    if (!file.IsOpen()) {
        return lines;
    }
    std::string content;
    content.resize(static_cast<std::size_t>(file.GetSize()));
    const std::size_t read = file.ReadBytes(content.data(), content.size());
    content.resize(read);
    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    return lines;
}

bool WriteLines(const std::string& path, const std::vector<std::string>& lines) {
    FileUtil::CreateFullPath(path);
    FileUtil::IOFile file(path, "wb");
    if (!file.IsOpen()) {
        LOG_ERROR(Common_Filesystem, "Could not write the per game font profile to {}", path);
        return false;
    }
    for (const auto& line : lines) {
        const std::string with_newline = line + "\n";
        if (file.WriteBytes(with_newline.data(), with_newline.size()) != with_newline.size()) {
            return false;
        }
    }
    return true;
}

std::string Trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t");
    return value.substr(first, last - first + 1);
}

} // namespace

std::string GetPerGameProfile(u64 title_id) {
    const std::string path = PerGameConfigPath(title_id);
    if (path.empty()) {
        return std::string(kGlobalSentinel);
    }

    bool in_section = false;
    for (const auto& line : ReadLines(path)) {
        if (!line.empty() && line.front() == '[') {
            in_section = line.compare(1, kPerGameSection.size(), kPerGameSection) == 0 &&
                         line.find(']') == kPerGameSection.size() + 1;
            continue;
        }
        if (!in_section) {
            continue;
        }
        const auto equals = line.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        if (Trim(line.substr(0, equals)) != kProfileKey) {
            continue;
        }
        return Trim(line.substr(equals + 1));
    }
    return std::string(kGlobalSentinel);
}

bool SetPerGameProfile(u64 title_id, const std::string& name) {
    const std::string path = PerGameConfigPath(title_id);
    if (path.empty()) {
        return false;
    }

    const bool remove = name == kGlobalSentinel;
    auto lines = ReadLines(path);
    if (lines.empty() && remove) {
        // Nothing to clear, and no ini to create just for that.
        return true;
    }
    // Drop the existing entry, then put the new one right after the section header (or at the end
    // of the file when the section header is not there yet).
    std::vector<std::string> output;
    output.reserve(lines.size() + 2);
    bool in_section = false;
    bool section_seen = false;
    for (const auto& line : lines) {
        if (!line.empty() && line.front() == '[') {
            in_section = line.compare(1, kPerGameSection.size(), kPerGameSection) == 0 &&
                         line.find(']') == kPerGameSection.size() + 1;
            output.push_back(line);
            if (in_section) {
                section_seen = true;
                if (!remove) {
                    output.push_back(std::string(kProfileKey) + "=" + name);
                }
            }
            continue;
        }
        if (in_section) {
            const auto equals = line.find('=');
            if (equals != std::string::npos && Trim(line.substr(0, equals)) == kProfileKey) {
                continue; // replaced above, or removed when clearing the override
            }
        }
        output.push_back(line);
    }
    if (!section_seen && !remove) {
        output.emplace_back("[" + std::string(kPerGameSection) + "]");
        output.emplace_back(std::string(kProfileKey) + "=" + name);
    }

    if (!WriteLines(path, output)) {
        return false;
    }
    LOG_INFO(Common_Filesystem, "Font profile of {:016X} set to '{}'", title_id,
             remove ? "the global setting" : name);
    return true;
}

} // namespace FontProfiles
