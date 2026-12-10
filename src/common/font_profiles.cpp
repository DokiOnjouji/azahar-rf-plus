// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include "common/font_profiles.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>
#include "common/file_util.h"
#include "common/logging/log.h"

namespace FontProfiles {

namespace {

constexpr std::string_view kProfilesFolder = "fonts/";
constexpr std::string_view kSelectionFile = "current.txt";

// Files that are checked inside a profile folder before the folder is scanned for a font.
constexpr std::array<std::string_view, 3> kFontFileNames = {"sysdata/shared_font.bin",
                                                            "shared_font.bin", "font.bin"};
// Extensions that count as a font when a profile uses a different file name.
constexpr std::array<std::string_view, 2> kFontFileExtensions = {".bcfnt", ".bcfnt.lz"};

/// The user directory with a trailing separator, so paths can be concatenated directly.
std::string UserDirectory() {
    std::string path = FileUtil::GetUserPath(FileUtil::UserPath::UserDir);
    if (path.empty()) {
        return path;
    }
    if (path.back() != '/' && path.back() != '\\') {
        path.push_back('/');
    }
    return path;
}

/// A font file is the APT format (0x80 byte header followed by CFNT), a bare CFNT, or LZ11 data.
bool LooksLikeFont(const std::string& path) {
    FileUtil::IOFile file(path, "rb");
    if (!file.IsOpen()) {
        return false;
    }
    std::array<u8, 0x84> head{};
    const std::size_t read = file.ReadBytes(head.data(), head.size());
    if (read < 4) {
        return false;
    }
    if (std::memcmp(head.data(), "CFNT", 4) == 0) {
        return true;
    }
    if (read >= 0x84 && std::memcmp(head.data() + 0x80, "CFNT", 4) == 0) {
        return true;
    }
    // LZ11 compressed font data
    return head[0] == 0x11;
}

/// Font file of a profile folder (with a trailing separator), or an empty string.
std::string FindFontFileIn(const std::string& directory) {
    for (const auto name : kFontFileNames) {
        const std::string candidate = directory + std::string(name);
        if (FileUtil::Exists(candidate) && LooksLikeFont(candidate)) {
            return candidate;
        }
    }

    std::string found;
    u64 entries = 0;
    FileUtil::ForeachDirectoryEntry(
        &entries, directory, [&found](u64*, const std::string& dir, const std::string& name) {
            if (!found.empty()) {
                return false;
            }
            for (const auto extension : kFontFileExtensions) {
                if (name.size() <= extension.size() ||
                    name.compare(name.size() - extension.size(), extension.size(), extension) !=
                        0) {
                    continue;
                }
                const std::string candidate = dir + name;
                if (FileUtil::Exists(candidate) && LooksLikeFont(candidate)) {
                    found = candidate;
                    return false;
                }
            }
            return true;
        });
    return found;
}

/// Adds every folder directly inside root that holds a font to profiles.
void ScanForProfiles(const std::string& root, std::vector<std::string>& profiles) {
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
            if (!FindFontFileIn(candidate + "/").empty()) {
                profiles.emplace_back(name);
            }
            return true;
        });
}

} // namespace

std::string GetProfilesDirectory() {
    const std::string path = UserDirectory() + std::string(kProfilesFolder);
    FileUtil::CreateFullPath(path);
    return path;
}

std::string GetSelectionFile() {
    return GetProfilesDirectory() + std::string(kSelectionFile);
}

std::vector<std::string> ListProfiles() {
    std::vector<std::string> profiles;
    // <user directory>/fonts/<name>/ is the documented place, and the top level of the user
    // directory is scanned as well so that packs that were dropped next to the emulator's folders
    // keep working.
    ScanForProfiles(GetProfilesDirectory(), profiles);
    ScanForProfiles(UserDirectory(), profiles);

    std::sort(profiles.begin(), profiles.end());
    profiles.erase(std::unique(profiles.begin(), profiles.end()), profiles.end());
    return profiles;
}

std::string GetProfileDirectory(const std::string& name) {
    if (name.empty()) {
        return {};
    }

    const std::string candidates[] = {GetProfilesDirectory() + name + "/", UserDirectory() + name + "/"};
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
    return file.WriteBytes(name.data(), name.size()) == name.size();
}

std::optional<std::string> GetSelectedFontFile() {
    const std::string selected = GetSelectedProfile();
    if (selected.empty()) {
        return std::nullopt;
    }
    return GetProfileFontFile(selected);
}

} // namespace FontProfiles
