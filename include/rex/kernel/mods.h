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

// Loads a fresh mutable copy of the active mod's file for a guest asset. The game may link or
// modify it in place. The copy belongs to the title's guest heap and survives save-state rewind.
REX_KERNEL_API uint32_t LoadFile(std::string_view relative, uint8_t* base, uint32_t asset,
                                uint32_t* size = nullptr);

// Checks the guest allocation's marker. No host-side cache survives a rewind or asset reload.
REX_KERNEL_API bool IsLoadedFile(uint32_t address, uint32_t size, uint32_t asset);

// Byte offsets inside a big-endian guest asset header struct { name_ptr, size, data_ptr }.
struct GuestAssetLayout {
  uint32_t name_offset = 0;
  uint32_t size_offset = 4;
  uint32_t data_offset = 8;
};

struct GuestAssetInfo {
  const char* relative = nullptr;
  uint32_t data_addr = 0;
  uint32_t size = 0;
  bool replaced = false;
};

// Generic asset-lookup mod replacement helper. Reads the guest asset header at `header`,
// optionally dumps stock assets when REX_MOD_ASSET_DUMP (or `legacy_dump_env`) is set, and
// replaces size/data in place when the active mod provides the asset file.
REX_KERNEL_API GuestAssetInfo TryReplaceGuestAsset(uint8_t* base, uint32_t header,
                                                   const GuestAssetLayout& layout = {},
                                                   const char* legacy_dump_env = nullptr);

}  // namespace rex::mods
