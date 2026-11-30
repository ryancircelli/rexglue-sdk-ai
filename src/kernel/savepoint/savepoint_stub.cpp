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

// For the Guide (rexui may not link the kernel): it finds this by name at run time.
// op "check" runs Check(arg), anything else runs Control(arg).
extern "C" REX_KERNEL_API void rex_savepoint_call(const char* op, const char* arg, unsigned timeout_ms,
                                                  std::string* out) {
  *out = std::string_view(op) == "check" ? rex::kernel::savepoint::Check(arg)
                                         : rex::kernel::savepoint::Control(arg, timeout_ms);
}
