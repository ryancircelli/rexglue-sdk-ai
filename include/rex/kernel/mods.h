/**
 * @file        kernel/mods.h
 * @brief       Mod folders: <user data>/mods/<Mod>/ holds files that replace the game's own; the setting
 *              runtime.mod names the one that is on (one at a time, chosen on the Guide's Mods page).
 *
 * The core only finds and loads the files. Where a game reads them (a script lookup, an asset load) is the game
 * package's hook, which asks LoadFile for the replacement.
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>

#include <rex/platform.h>

namespace rex::mods {

// <user data>/mods (split-screen copies share the main folder).
REX_KERNEL_API std::filesystem::path Root();
// Mods shipped with the app (Resources/mods); a file in the player's folder of the same name wins.
REX_KERNEL_API std::filesystem::path BundledRoot();

// Guest address of the on mod's copy of `relative` ('/' or '\' separated, matched without case), loaded into guest
// memory once per mod, file and modification time; 0 when no mod is on or it has no such file. `base` is the guest
// memory base the hook was given; `size`, when given, receives the file's size. Logs "[mods] <mod>: <relative> (<n>
// bytes) at <addr>" when it loads one.
REX_KERNEL_API uint32_t LoadFile(std::string_view relative, uint8_t* base, uint32_t* size = nullptr);

}  // namespace rex::mods
