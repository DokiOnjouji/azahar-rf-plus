// Copyright Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include <vector>
#include "common/common_types.h"

struct ExHeader_Header;

namespace FileSys::BundledMods {

/**
 * The app's built-in mods: frame-rate patches that come with the app instead of files in the
 * user's load/mods folder. The frontend unpacks them to a folder of its own, one folder a title
 * (16 hex digits) and one a mod in it, each with a mod.ini and, for most, a code.ips:
 *
 *   [mod]
 *   name = 120 FPS
 *   refresh = 2            ; the emulated display at 2 x 60 Hz while the mod is in use
 *   bss = 0x80684          ; the .bss the patch's own state needs (optional)
 *   exheader = <sha256>    ; the game's extended header, its .bss size taken as 0
 *
 * A game uses the one chosen for it on the Mods screen (Settings::values.fps_mod), and only if
 * its extended header is the one the mod was made for: an update, another region or revision
 * leaves it out (with a notice), as a patch for other code would break the game.
 */

/// Where the frontend has the mods. Empty: none.
void SetRoot(std::string root);

/// What LoadExec of a game does with the chosen mod.
struct Use {
    /// The .bss the mod needs (0: the game's own)
    u32 bss_size = 0;
    /// The code patch to apply in place of the user's patch files (empty: none)
    std::vector<u8> ips;
    /// Whether a mod is in use at all
    bool active = false;
    /// Its name, as the Mods screen shows it
    std::string name;
};

/**
 * Picks the mod chosen for the game being started, checks it against the game's extended
 * header, and makes its refresh rate the emulated display's. Called on every boot: with no mod
 * chosen, or one that does not fit, the display is at 60 Hz.
 */
Use Begin(u64 program_id, const ExHeader_Header& exheader);

/// The emulated display's multiplier the mod in use wants (1: none)
u32 RefreshMultiplier();

/// A notice for the user from the last boot or save state load (a chosen mod left out, and
/// why), once; empty if none
std::string TakeNotice();

/// Leaves a notice for the user, in place of one not taken yet
void AddNotice(std::string text);

} // namespace FileSys::BundledMods
