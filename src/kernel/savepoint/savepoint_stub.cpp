// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/savepoint_stub.cpp
 * @brief       Save points where they are not supported: every request is refused
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <filesystem>
#include <rex/kernel/savepoint.h>

namespace rex::kernel::savepoint {

bool RecoverInterruptedCacheRestore(const std::filesystem::path&) {
  return false;
}

void SetGraphicsHook(void*, GraphicsHook) {}

void AtSafePoint(u32) {}

void VdSwapSafePoint(X_HANDLE) {}

void NoteGuestThreadStart(u32) {}

VmThreadMark& CurrentVmThreadMark() {
  thread_local VmThreadMark mark;
  return mark;
}

void VmParkPoint(VmThreadMark&) {}

void SetVmResume(VmResumeFn) {}

bool LoadAtLaunch(const std::string&) {
  return false;
}

std::string Check(const std::string&) {
  return "save points are not in this engine build (Apple only)";
}

std::string Control(std::string_view, u32) {
  return "error savepoint is not in this engine build (Apple only)";
}

}  // namespace rex::kernel::savepoint

extern "C" rex::u64 rex_sp_park(void*) {
  return 0;
}

extern "C" REX_KERNEL_API void rex_savepoint_call(const char* operation, const char*, unsigned,
                                                    std::string* out) {
  if (out) {
    *out = operation && std::string_view(operation) == "check"
               ? "save points are not in this engine build"
               : "error savepoint is not in this engine build (Apple only)";
  }
}
