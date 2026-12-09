// SPDX-License-Identifier: 0BSD
#pragma once

#include <algorithm>
#include <vector>

#include <mach/mach.h>

#include <rex/logging/log_category.h>

namespace rex::kernel::savepoint {

// Owns one Mach suspension per thread until the restored title is ready to start.
class RestoredThreadSuspensions {
 public:
  explicit RestoredThreadSuspensions(size_t count) { threads_.reserve(count); }

  RestoredThreadSuspensions(const RestoredThreadSuspensions&) = delete;
  RestoredThreadSuspensions& operator=(const RestoredThreadSuspensions&) = delete;
  ~RestoredThreadSuspensions() { Release(false); }

  bool Suspend(mach_port_t port) {
    if (std::ranges::find(threads_, port, &SuspendedThread::port) != threads_.end()) return false;
    if (thread_suspend(port) != KERN_SUCCESS) return false;
    // The caller reserved one entry per saved thread, so tracking cannot allocate here.
    threads_.push_back({.port = port});
    return true;
  }

  bool Install(arm_thread_state64_t& gp, arm_neon_state64_t& neon) {
    auto& thread = threads_.back();
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(thread.port, ARM_THREAD_STATE64,
                         reinterpret_cast<thread_state_t>(&thread.park), &count) != KERN_SUCCESS ||
        thread_set_state(thread.port, ARM_NEON_STATE64, reinterpret_cast<thread_state_t>(&neon),
                         ARM_NEON_STATE64_COUNT) != KERN_SUCCESS) {
      return false;
    }
    // A later thread or timer can still fail. Put the original park registers back on abort.
    thread.installed =
        thread_set_state(thread.port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&gp),
                         ARM_THREAD_STATE64_COUNT) == KERN_SUCCESS;
    return thread.installed;
  }

  void Start() { Release(true); }

 private:
  struct SuspendedThread {
    mach_port_t port;
    arm_thread_state64_t park{};
    bool installed = false;
  };

  void Release(bool start) {
    for (auto& thread : threads_) {
      if (!start && thread.installed &&
          thread_set_state(thread.port, ARM_THREAD_STATE64,
                           reinterpret_cast<thread_state_t>(&thread.park),
                           ARM_THREAD_STATE64_COUNT) != KERN_SUCCESS) {
        REXSYS_ERROR("[savepoint] could not restore the original thread park registers");
      }
      if (thread_resume(thread.port) != KERN_SUCCESS) {
        REXSYS_ERROR("[savepoint] could not release a restored thread's Mach suspension");
      }
    }
    threads_.clear();
  }

  std::vector<SuspendedThread> threads_;
};

}  // namespace rex::kernel::savepoint
