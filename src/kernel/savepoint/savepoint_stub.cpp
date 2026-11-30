/**
 * @file        kernel/savepoint/savepoint_stub.cpp
 * @brief       Save points where they are not supported: every request is refused
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/kernel/savepoint.h>

namespace rex::kernel::savepoint {

void SetGraphicsHook(void*, GraphicsHook) {}

void AtSafePoint(u32) {}

void NoteGuestThreadStart(X_HANDLE) {}

std::string Check(const std::string&) {
  return "save points are not in this engine build (macOS only)";
}

bool LoadAtLaunch(const std::string&) {
  return false;
}

std::string Control(std::string_view, u32) {
  return "error savepoint is not in this engine build (macOS only)";
}

}  // namespace rex::kernel::savepoint
