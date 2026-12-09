// SPDX-License-Identifier: 0BSD
/**
 * @file        rex/platform/code_scope.h
 * @brief       Game code and host code marks that decide where a suspended thread parks
 */

#pragma once

#include <rex/platform.h>
#include <rex/types.h>

namespace rex::platform {

/**
 * Marks host code that game code called into (a kernel export or hook) for its lifetime. A suspend
 * that lands inside it is held back and parks the thread when it returns to game code, so a thread
 * never parks holding a host lock (a kernel critical region, the allocator) its suspender may need.
 */
class REX_API HostCodeScope {
 public:
  HostCodeScope();
  ~HostCodeScope();
  HostCodeScope(const HostCodeScope&) = delete;
  HostCodeScope& operator=(const HostCodeScope&) = delete;
};

/**
 * Marks game code that host code called (thread entry, a callback) for its lifetime: a suspend parks
 * the thread at once inside it, and one held back by an enclosing host scope parks on entry.
 */
class REX_API GameCodeScope {
 public:
  GameCodeScope();
  ~GameCodeScope();
  GameCodeScope(const GameCodeScope&) = delete;
  GameCodeScope& operator=(const GameCodeScope&) = delete;

 private:
  u32 host_depth_;
};

}  // namespace rex::platform
