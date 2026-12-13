// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/kernel/savepoint_frames_test.cpp
 * @brief       Save point frame walk: which frames of a parked guest thread are recompiled code
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>
#include <string_view>

#include "kernel/savepoint/frame_symbols.h"

using rex::kernel::savepoint::IsRecompiledFrameSymbol;

REX_TEST_CASE("Save point frame symbols: C linkage and patchable-all bodies are game code",
              "[kernel][savepoint]") {
  // Generated code and C-linkage hooks.
  CHECK(IsRecompiledFrameSymbol("sub_827DBA70"));
  CHECK(IsRecompiledFrameSymbol("__imp__sub_827DBA70"));
  CHECK(IsRecompiledFrameSymbol("xstart"));
  // REXGLUE_PATCHABLE_ALL bodies: static void rex_body_<name>(PPCContext&, uint8_t*).
  CHECK(IsRecompiledFrameSymbol("_ZL21rex_body_sub_827DBA70R10PPCContextPh"));
  CHECK(IsRecompiledFrameSymbol("_ZL15rex_body_xstartR10PPCContextPh"));
  CHECK(IsRecompiledFrameSymbol("_ZL21rex_body_sub_827DBA70R10PPCContextPh.llvm.1234567890"));
  static_assert(IsRecompiledFrameSymbol("_ZL21rex_body_sub_827DBA70R10PPCContextPh"));

  // Native C++ in the executable and engine code stay host code.
  CHECK_FALSE(IsRecompiledFrameSymbol("_Z14rex_guest_pollv"));
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZN3rex6kernel12KernelThread7ExecuteEv"));
  CHECK_FALSE(IsRecompiledFrameSymbol("_Z12NativeFilterR10PPCContextPh"));
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZL12NativeFilterR10PPCContextPh"));
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZN3bo28rex_body_sub_1R10PPCContextPh"));
  // Malformed or differently typed rex_body names.
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZL9rex_body_R10PPCContextPh"));    // no name after the prefix
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZL20rex_body_sub_827DBA70R10PPCContextPh"));  // short length
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZL22rex_body_sub_827DBA70R10PPCContextPh"));  // long length
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZL021rex_body_sub_827DBA70R10PPCContextPh"));
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZL21rex_body_sub_827DBA70v"));
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZL21rex_body_sub_827DBA70R10PPCContextPhi"));
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZL99999999999999999999999rex_body_x"));
  CHECK_FALSE(IsRecompiledFrameSymbol("_ZL"));
  CHECK_FALSE(IsRecompiledFrameSymbol("_Z"));
}

#if defined(__APPLE__) && defined(__aarch64__)

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <optional>
#include <mutex>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <libunwind.h>
#include <mach/mach.h>
#include <pthread.h>

#include <rex/kernel/patchable_all.h>

namespace {

std::mutex g_mutex;
std::condition_variable g_cv;
bool g_entered = false;
bool g_release = false;

// Host code the guest calls that blocks the way a kernel wait does (pthread_cond_wait).
__attribute__((noinline)) void BlockInHostWait() {
  std::unique_lock lock(g_mutex);
  g_entered = true;
  g_cv.notify_all();
  g_cv.wait(lock, [] { return g_release; });
}

}  // namespace

// A recompiled function as a REXGLUE_PATCHABLE_ALL build defines it: its body is the C++
// function rex_body_sub_7E5A0000 behind a slot.
DEFINE_REX_FUNC(sub_7E5A0000) {
  BlockInHostWait();
  ctx.r3.u64 = 1;  // keeps the call above from being a tail call
}

namespace {

struct WalkedFrame {
  uint64_t pc;
  std::string symbol;
  bool in_image;  // in this test executable: what the capture calls a recompiled image
};

// The capture's walk of another thread's registers (savepoint_file_mac.cpp, AnalyzeThread): from
// pc, and from lr when a syscall stub without unwind info stops it at once.
std::vector<WalkedFrame> WalkParked(const arm_thread_state64_t& gp) {
  Dl_info self{};
  REQUIRE(dladdr(reinterpret_cast<const void*>(&BlockInHostWait), &self));
  std::vector<WalkedFrame> frames;
  auto walk = [&](uint64_t start_ip) {
    frames.clear();
    unw_context_t uc;
    unw_cursor_t c;
    REQUIRE(unw_getcontext(&uc) == 0);
    REQUIRE(unw_init_local(&c, &uc) == 0);
    for (int r = 0; r < 29; ++r) {
      unw_set_reg(&c, unw_regnum_t(UNW_ARM64_X0 + r), gp.__x[r]);
    }
    unw_set_reg(&c, UNW_ARM64_FP, arm_thread_state64_get_fp(gp));
    unw_set_reg(&c, UNW_ARM64_LR, arm_thread_state64_get_lr(gp));
    unw_set_reg(&c, UNW_REG_SP, arm_thread_state64_get_sp(gp));
    unw_set_reg(&c, UNW_REG_IP, start_ip);
    do {
      unw_word_t pc = 0;
      unw_get_reg(&c, UNW_REG_IP, &pc);
      Dl_info info{};
      const bool named = dladdr(reinterpret_cast<const void*>(pc), &info) != 0;
      frames.push_back({uint64_t(pc), named && info.dli_sname ? info.dli_sname : "?",
                        named && info.dli_fbase == self.dli_fbase});
    } while (frames.size() < 256 && unw_step(&c) > 0);
  };
  walk(arm_thread_state64_get_pc(gp));
  if (frames.size() <= 1) {
    walk(arm_thread_state64_get_lr(gp));
  }
  return frames;
}

}  // namespace

REX_TEST_CASE("Save point walk finds patchable-all guest frames under a host condition wait",
              "[kernel][savepoint]") {
  {
    std::lock_guard lock(g_mutex);
    g_entered = false;
    g_release = false;
  }
  auto ctx = std::make_unique<PPCContext>();
  std::thread guest([&] { sub_7E5A0000(*ctx, nullptr); });
  bool suspended = false;
  // Lets the guest finish (and joins it) on every exit, a failed REQUIRE included.
  struct Release {
    Release(std::thread& thread, mach_port_t thread_port, bool& is_suspended)
        : guest(thread), port(thread_port), suspended(is_suspended) {}
    std::thread& guest;
    mach_port_t port;
    bool& suspended;
    ~Release() {
      if (suspended) {
        thread_resume(port);
      }
      {
        std::lock_guard lock(g_mutex);
        g_release = true;
      }
      g_cv.notify_all();
      if (guest.joinable()) {
        guest.join();
      }
    }
  };
  const mach_port_t port = pthread_mach_thread_np(guest.native_handle());
  std::optional<Release> release(std::in_place, guest, port, suspended);
  {
    std::unique_lock lock(g_mutex);
    REQUIRE(g_cv.wait_for(lock, std::chrono::seconds(5), [] { return g_entered; }));
  }
  // Parked in pthread_cond_wait, as the BO2 Server thread was in NtWaitForSingleObjectEx.
  auto parked_in_wait = [](const std::vector<WalkedFrame>& walked) {
    return !walked.empty() && !walked.front().in_image &&
           std::ranges::any_of(walked, [](const WalkedFrame& frame) {
             return frame.symbol.find("BlockInHostWait") != std::string::npos;
           });
  };
  std::vector<WalkedFrame> frames;
  for (int attempt = 0; attempt < 200 && !parked_in_wait(frames); ++attempt) {
    if (attempt > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(thread_suspend(port) == KERN_SUCCESS);
    suspended = true;
    arm_thread_state64_t gp{};
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    REQUIRE(thread_get_state(port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&gp),
                             &count) == KERN_SUCCESS);
    frames = WalkParked(gp);
    REQUIRE(thread_resume(port) == KERN_SUCCESS);
    suspended = false;
  }

  std::string chain;
  for (const auto& frame : frames) {
    chain += frame.symbol + (frame.in_image ? " [image]\n" : "\n");
  }
  INFO(chain);
  REQUIRE(parked_in_wait(frames));

  // The old rule (C linkage only) finds no game frame: the capture's "no game frames" error.
  int old_rule = -1;
  int new_rule = -1;
  for (size_t i = 1; i < frames.size(); ++i) {
    if (!frames[i].in_image) {
      continue;
    }
    if (old_rule < 0 && !std::string_view(frames[i].symbol).starts_with("_Z")) {
      old_rule = int(i);
    }
    if (new_rule < 0 && IsRecompiledFrameSymbol(frames[i].symbol)) {
      new_rule = int(i);
    }
  }
  CHECK(old_rule < 0);
  REQUIRE(new_rule > 0);
  // The innermost game frame is the recompiled body, and the host helper it called stays host code.
  CHECK(frames[size_t(new_rule)].symbol.find("rex_body_sub_7E5A0000") != std::string::npos);
  CHECK(frames[size_t(new_rule) - 1].symbol.find("BlockInHostWait") != std::string::npos);
  CHECK_FALSE(IsRecompiledFrameSymbol(frames[size_t(new_rule) - 1].symbol));

  release.reset();
  CHECK(ctx->r3.u64 == 1);
}

REX_TEST_CASE("Patchable-all bodies and entry points sit in the recompiled code section",
              "[kernel][savepoint]") {
  // Guest suspends and stop redirects act only inside registered recompiled code
  // (rex::ppc::IsRecompiledCode); a body outside the section would defer every NtSuspendThread.
  const auto code = REX_RECOMPILED_CODE();
  REQUIRE(rex::ppc::AddRecompiledCode(code));
  const auto address = [](auto* function) { return reinterpret_cast<uint64_t>(function); };
  CHECK(rex::ppc::IsRecompiledCode(address(&rex_body_sub_7E5A0000)));
  CHECK(rex::ppc::IsRecompiledCode(address(&__imp__sub_7E5A0000)));
  CHECK(rex::ppc::IsRecompiledCode(address(&sub_7E5A0000)));
  CHECK_FALSE(rex::ppc::IsRecompiledCode(address(&BlockInHostWait)));
  rex::ppc::RemoveRecompiledCode(code);
}

#endif
