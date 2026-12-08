// SPDX-License-Identifier: 0BSD
/**
 * @file        base/xam_restore.cpp
 * @brief       Save point restore functions for XAM objects, by tag.
 *
 * In rexbase because the XAM library (which registers) does not link the kernel (which looks up).
 */

#include <mutex>
#include <unordered_map>

#include <rex/kernel/object/xam_object.h>

namespace rex::kernel {

namespace {
std::mutex g_xam_restore_mutex;
std::unordered_map<u32, XAMRestoreFunction>& XAMRestores() {
  static std::unordered_map<u32, XAMRestoreFunction> restores;
  return restores;
}
}  // namespace

void RegisterXAMRestore(u32 tag, XAMRestoreFunction restore) {
  std::lock_guard lock(g_xam_restore_mutex);
  XAMRestores()[tag] = restore;
}

XAMRestoreFunction FindXAMRestore(u32 tag) {
  std::lock_guard lock(g_xam_restore_mutex);
  const auto it = XAMRestores().find(tag);
  return it == XAMRestores().end() ? nullptr : it->second;
}

}  // namespace rex::kernel
