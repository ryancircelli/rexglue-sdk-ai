/**
 * @file        rex/kernel/game_patches.h
 * @brief       Xenia-canary style game patch files (cheats, FOV, HUD ...) for every game
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * Reads `<TITLEID> - <name>.patch.toml` files in the xenia-canary format unchanged (title_id, module hash,
 * [[patch]] entries with be8/be16/be32/be64/f32/f64/string/u16string/array writes at guest addresses). Written
 * from the format's behaviour, not from canary's code. A file applies to a loaded module when its title id and one
 * of its hashes match; the hash is the one canary computes (XXH3-64 over the module's code pages), so the hashes
 * in community files match our modules.
 *
 * A recompiled game runs host code generated at build time, so a write into the game's CODE pages changes nothing
 * at run time. Each patch is classified:
 *  - data: every write is outside the code pages. Applied and reverted live.
 *  - code: some write is inside the code pages. Works only when the app was built with the patch (codegen emits
 *    the patched and the original instruction behind a switch and registers it with RegisterBuiltIn); otherwise it
 *    is listed as unavailable with the reason.
 * Every patch of every file for the running title is listed (Guide page "Patches / Cheats"); unavailable ones
 * carry a one-line reason. Enabled state is saved per title and module hash.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <rex/game_info.h>
#include <rex/module.h>
#include <rex/platform.h>
#include <rex/result.h>

namespace rex::kernel {
class GuestAddressSpace;
class XEXModule;
}  // namespace rex::kernel

namespace rex::patches {

struct Write {
  uint32_t address = 0;
  std::vector<uint8_t> bytes;  // guest byte order, exactly what is stored
};

struct Patch {
  std::string name;
  std::string desc;
  std::string author;
  bool default_on = false;  // is_enabled in the file
  std::vector<Write> writes;
  std::string parse_error;  // a malformed write: the ones before it are kept (canary does the same)
};

struct File {
  std::string path;
  std::string title_name;
  uint32_t title_id = 0;
  std::vector<uint64_t> hashes;
  std::vector<Patch> patches;
};

// Canary file name rule: 8 hex digits first, ".patch.toml" last.
REX_KERNEL_API bool IsPatchFileName(std::string_view filename);
// Parses one patch file. nullopt (and *error) when canary would skip the whole file.
REX_KERNEL_API std::optional<File> ParseFile(std::string_view toml_text, std::string* error = nullptr);

// XXH3-64, the hash canary uses for modules (over the range described in game_patches.cpp).
REX_KERNEL_API uint64_t HashCode(const uint8_t* bytes, size_t size);

enum class Kind { kData, kCode };

struct Entry {
  size_t id = 0;  // pass to SetEnabled
  std::string title;  // patch name
  std::string desc;
  std::string author;
  std::string file;   // file name only
  Kind kind = Kind::kData;
  bool available = false;
  bool built_in = false;  // code patch compiled into this app
  bool on = false;
  std::string reason;  // why it is not available (empty when available)
};

// Folders searched for patch files (non-existing ones are fine) and the folder the enabled state is kept in.
// Nothing is loaded until this is called, so tools that load modules without it (codegen) are untouched.
/// apply = false (build tools): classify only, never write guest memory.
REX_KERNEL_API void Configure(std::vector<std::filesystem::path> dirs, std::filesystem::path state_dir, bool apply = true);
REX_KERNEL_API bool Configured();

// Called by the loader once a module's image is in memory (title update applied), before the game runs.
// Computes the hash, matches files, applies the enabled data patches.
REX_KERNEL_API void OnModuleLoaded(kernel::GuestAddressSpace* memory, const kernel::XEXModule& xex, uint32_t title_id);

// Everything to show: one entry per patch of every file whose title id matches a loaded module.
REX_KERNEL_API std::vector<Entry> List();
// Turns a patch on or off now and saves the choice. False (and *why) when it cannot be applied.
REX_KERNEL_API bool SetEnabled(size_t id, bool on, std::string* why = nullptr);
// Once per frame: an enabled data patch whose bytes the game has since overwritten (a value in writable memory,
// such as a setting the game re-applies) is written again; its saved bytes take the game's value, so off restores that.
REX_KERNEL_API void HoldEnabled();
// Guest values a package exposes as settings (manifest [[guest.variables]]): registers one string setting
// guest.<name> per entry (saved like any setting). While a setting holds a value, HoldEnabled keeps it in guest
// memory; empty or "default" leaves the game's value, and going back to it restores the value the game had.
REX_KERNEL_API Result<void> ConfigureGuestVariables(const std::vector<GuestVariableInfo>& vars);
// Unregisters and clears all manifest guest variables (called on App::Shutdown between in-process runs).
REX_KERNEL_API void ClearGuestVariables();

// Guest bytes shadowed by a live preference. Save files carry these alongside guest memory,
// so a newly launched process can still put the game's own value back.
struct GuestVariableBackup {
  std::string name;
  uint32_t address;
  std::vector<uint8_t> game_value;
  std::vector<uint8_t> applied;
};
std::vector<GuestVariableBackup> CaptureGuestVariableBackups();
void RestoreGuestVariableBackups(const std::vector<GuestVariableBackup>& backups);
bool GuestStateIdle();
void OnTitleUnloaded();
// Guest memory at a mapped address (empty when not mapped), for logs and test tools.
REX_KERNEL_API std::vector<uint8_t> Peek(uint32_t address, size_t size);

// "<module> <TITLEID> <HASH>" lines for the loaded modules (Guide info, logs).
REX_KERNEL_API std::vector<std::string> ModuleSummary();

// Code patches compiled into the app (codegen-generated table). `flag` is read by the generated code.
/// For the recompiler: every matched patch that changes code, as whole new instruction words (address -> word,
/// big-endian value) built over the loaded image. Call after the executable module loaded.
struct BuildPatch {
  std::string name;
  uint32_t title_id = 0;
  uint64_t module_hash = 0;
  std::map<uint32_t, uint32_t> words;
};
REX_KERNEL_API std::vector<BuildPatch> CodePatchesForBuild();

REX_KERNEL_API void RegisterBuiltIn(uint32_t title_id, uint64_t module_hash, std::string_view patch_name,
                     std::atomic<bool>* flag);

// The Guide's "Patches / Cheats" page reaches the list through this interface (the UI module does not link the
// kernel); the kernel module serves it.
REX_DECLARE_INTERFACE(IGamePatches, 1)
  virtual std::vector<Entry> ListPatches() = 0;
  virtual bool SetPatchEnabled(size_t id, bool on, std::string* why) = 0;
  virtual std::vector<std::string> LoadedModules() = 0;
  // The folder players drop patch files into.
  virtual std::filesystem::path UserFolder() = 0;
};

REX_KERNEL_API IGamePatches& GamePatchesInterface();

}  // namespace rex::patches
