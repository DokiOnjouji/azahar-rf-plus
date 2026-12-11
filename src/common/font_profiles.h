// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <optional>
#include <string>
#include <vector>

/**
 * Custom shared font ("font profile") support.
 *
 * A font profile is a folder that holds 3DS shared font data, so the system font can be switched
 * without replacing the files the emulator keeps in its own sysdata directory. Profiles are looked
 * for in <user directory>/fonts/<name>/ and directly in the user directory
 * (<user directory>/<name>/), which is how the existing Android font packs are laid out. The
 * following layouts are accepted, in this order:
 *
 *   <profile>/sysdata/shared_font.bin   header + BCFNT, as dumped from APT
 *   <profile>/shared_font.bin           the same, without the sysdata level
 *   <profile>/font.bin                  a bare BCFNT (or LZ11 compressed BCFNT)
 *   <profile>/*.bcfnt                   a bare BCFNT
 *   <profile>/*.bcfnt.lz                an LZ11 compressed BCFNT
 *
 * The selected profile is remembered in <user directory>/fonts/current.txt, so the choice survives
 * restarts and does not depend on the settings system.
 */
namespace FontProfiles {

/// Folder the profiles live in, created on demand: <user directory>/fonts/.
std::string GetProfilesDirectory();

/// File that remembers the selected profile.
std::string GetSelectionFile();

/// Name of every usable profile, sorted. A profile is usable when it contains a font file.
std::vector<std::string> ListProfiles();

/// Folder of the profile with this name, or an empty string when there is no such profile.
std::string GetProfileDirectory(const std::string& name);

/// Font file of the profile with this name, if it has one.
std::optional<std::string> GetProfileFontFile(const std::string& name);

/// Name of the selected profile, or an empty string when the built-in system font is used.
std::string GetSelectedProfile();

/// Select a profile; an empty name clears the selection. False when the file cannot be written.
bool SetSelectedProfile(const std::string& name);

/// Font file of the selected profile, if a usable one is selected.
std::optional<std::string> GetSelectedFontFile();

/// Sentinel returned by GetPerGameProfile when a game has no override of its own.
inline constexpr char kGlobalSentinel[] = "@global";

/// Sentinel that makes a game use the system font even when a global profile is selected.
inline constexpr char kSystemSentinel[] = "@system";

/// The profile a single game overrides the global setting with, read from that game's own ini
/// (<config>/custom/<TID>.ini). Returns kGlobalSentinel when the game has no entry, an empty
/// string when it explicitly asks for the system font, and the profile name otherwise.
std::string GetPerGameProfile(u64 title_id);

/// Set (or, with kGlobalSentinel or an empty name, remove) the per-game override. False when the
/// ini cannot be written.
bool SetPerGameProfile(u64 title_id, const std::string& name);

} // namespace FontProfiles
