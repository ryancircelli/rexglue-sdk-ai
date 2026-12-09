/**
 * @file        kernel/savepoint/module_state.h
 * @brief       Module registry snapshot and native function identities used by save points
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/xam/content_manager.h>

#include "kernel/module_registry.h"
#include "kernel/savepoint/state_stream.h"

namespace rex::kernel::savepoint {

struct SavedModules {
  X_HANDLE executable = 0;
  std::vector<X_HANDLE> kernel;
  std::vector<X_HANDLE> user;
  std::vector<std::string> user_paths;

  bool Capture(ModuleRegistry& registry, ObjectTable& table);
  void Write(Writer& out) const;
  bool Read(Reader& in);
  std::string Prepare(ModuleRegistry& registry, ObjectTable& table,
                      rex::xam::IContentManager& content,
                      const std::vector<rex::xam::OpenPackageRecord>& packages) const;
  bool Rebind(ModuleRegistry& registry, ObjectTable& table);
};

/** Decodes a consecutive ADRP/ADD pair that materializes an address in the same register. */
inline std::optional<u64> ResolveArm64PageAddress(u64 pc, u32 adrp, u32 add) {
  if ((adrp & 0x9F000000u) != 0x90000000u || (add & 0xFFC00000u) != 0x91000000u) {
    return std::nullopt;
  }
  const u32 reg = adrp & 31;
  if (reg == 31 || (add & 31) != reg || ((add >> 5) & 31) != reg) {
    return std::nullopt;
  }
  const u32 pages = ((adrp >> 29) & 3) | (((adrp >> 5) & 0x7FFFF) << 2);
  const i64 delta = (pages & (1u << 20)) ? i64(pages) - (1ll << 21) : pages;
  return (pc & ~u64{0xFFF}) + delta * 4096 + ((add >> 10) & 0xFFF);
}

bool FuncToFile(const void* function, std::string& image, u64& offset);
const void* FuncFromFile(const std::string& image, u64 offset);

}  // namespace rex::kernel::savepoint
