/**
 * @file        kernel/savepoint/module_state.h
 * @brief       Module registry snapshot and native function identities used by save points
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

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
  std::string Prepare(ModuleRegistry& registry, ObjectTable& table) const;
  bool Rebind(ModuleRegistry& registry, ObjectTable& table);
};

bool FuncToFile(const void* function, std::string& image, u64& offset);
const void* FuncFromFile(const std::string& image, u64 offset);

}  // namespace rex::kernel::savepoint
