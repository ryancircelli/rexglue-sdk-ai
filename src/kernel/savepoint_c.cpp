// SPDX-License-Identifier: BSD-3-Clause
/**
 * @file        kernel/savepoint_c.cpp
 * @brief       Plain C entry points for a host app to save the running title to a file
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/kernel/savepoint_c.h>

#include <atomic>
#include <cstring>
#include <string>

#include <rex/kernel/savepoint.h>
#include <rex/ui/ios_host_surface_c.h>

#include "kernel/title_state.h"

namespace {

std::atomic<bool> g_capturing{false};

void SetError(char* buf, size_t cap, const std::string& message) {
  if (!buf || cap == 0) return;
  const size_t n = message.size() < cap - 1 ? message.size() : cap - 1;
  std::memcpy(buf, message.data(), n);
  buf[n] = '\0';
}

}  // namespace

extern "C" int rex_savepoint_is_available(void) {
#if defined(__APPLE__)  // save points are Apple only (macOS and iOS)
  return rex::kernel::TitleState::GetActive() != nullptr ? 1 : 0;
#else
  return 0;
#endif
}

extern "C" int rex_savepoint_capture(const char* path_utf8, char* err_buf, size_t err_cap) {
  if (err_buf && err_cap > 0) err_buf[0] = '\0';
  if (!path_utf8 || !*path_utf8) {
    SetError(err_buf, err_cap, "invalid path");
    return -1;
  }
  if (!rex_savepoint_is_available()) {
    SetError(err_buf, err_cap, "no title is running");
    return -2;
  }
  // The capture commits Metal work, which waits for the foreground: refuse rather than block.
  if (rex_ios_is_backgrounded()) {
    SetError(err_buf, err_cap, "the app is in the background (save before rex_ios_set_backgrounded(true))");
    return -5;
  }
  if (g_capturing.exchange(true)) {
    SetError(err_buf, err_cap, "a capture is already running");
    return -3;
  }
  const std::string reply =
      rex::kernel::savepoint::Control(std::string("file ") + path_utf8);
  g_capturing.store(false);
  if (reply.rfind("ok", 0) == 0) return 0;
  SetError(err_buf, err_cap, reply);
  return -4;
}
